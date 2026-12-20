/**
 * @file        graphics/gles/render_target_cache.cpp
 * @brief       EDRAM emulation with GLES framebuffer objects
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <rex/assert.h>
#include <rex/graphics/gles/constants.h>
#include <rex/graphics/gles/frame_stats.h>
#include <rex/graphics/gles/render_target_cache.h>
#include <rex/graphics/gles/settings.h>
#include <rex/graphics/gles/shader.h>
#include <rex/graphics/gles/shared_memory.h>
#include <rex/graphics/gles/texture_cache.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/util/draw.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/graphics/util/draw.h>
#include <rex/logging.h>

namespace rex::graphics::gles {

double g_resolve_readback_seconds = 0.0;
uint64_t g_resolve_readback_calls = 0;
uint64_t g_resolve_readback_bytes = 0;

namespace {

// Converts the guest color render target format to a GLES internal format that
// can be rendered to, or 0 if unsupported.
GLenum ColorFormatToGL(xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return GL_RGBA8;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      return GL_RGB10_A2;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return GL_RG16F;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return GL_RGBA16F;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return GL_RG32F;
    default:
      return 0;
  }
}

GLenum DepthFormatToGL(xenos::DepthRenderTargetFormat format) {
  switch (format) {
    case xenos::DepthRenderTargetFormat::kD24S8:
    case xenos::DepthRenderTargetFormat::kD24FS8:
      // Float24 depth is rendered through the unorm24 path for now; the exact
      // encoding is only relevant for floats outside 0...1.
      return GL_DEPTH24_STENCIL8;
    default:
      return 0;
  }
}

inline uint32_t ScaleDownFloor(uint32_t value, uint32_t downscale) {
  return value / downscale;
}

inline uint32_t ScaleDownCeil(uint32_t value, uint32_t downscale) {
  return (value + downscale - 1) / downscale;
}

}  // namespace

GlesRenderTargetCache::GlesRenderTargetCache(const RegisterFile& register_file,
                                             const memory::Memory& memory,
                                             uint32_t draw_resolution_scale_x,
                                             uint32_t draw_resolution_scale_y)
    : RenderTargetCache(register_file, memory, draw_resolution_scale_x, draw_resolution_scale_y),
      memory_(memory) {}

GlesRenderTargetCache::~GlesRenderTargetCache() { Shutdown(); }

bool GlesRenderTargetCache::Initialize() {
  GLint max_texture_size = 0;
  GetFunctions().GetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture_size);
  max_width_ = max_height_ = uint32_t(std::max(max_texture_size, 0));
  if (!max_width_) {
    REXGPU_ERROR("GLES render target cache: GL_MAX_TEXTURE_SIZE is zero");
    return false;
  }
  GetFunctions().GenFramebuffers(1, &draw_framebuffer_);
  if (!draw_framebuffer_) {
    REXGPU_ERROR("GLES render target cache: glGenFramebuffers failed");
    return false;
  }
  {
    const int requested = GetGlesSettings().render_downscale;
    if (requested >= 4) {
      render_downscale_ = 4;
    } else if (requested >= 2) {
      render_downscale_ = 2;
    } else {
      render_downscale_ = 1;
    }
  }
  if (render_downscale_ > 1) {
    REXGPU_INFO("GLES render target cache: internal render resolution downscale {}x", render_downscale_);
  }
  InitializeCommon();
  REXGPU_INFO("GLES render target cache: max render target {}x{}", max_width_, max_height_);
  return true;
}

void GlesRenderTargetCache::Shutdown() {
  DestroyAllRenderTargets(true);
  if (gpu_resolve_framebuffer_) {
    GetFunctions().DeleteFramebuffers(1, &gpu_resolve_framebuffer_);
    gpu_resolve_framebuffer_ = 0;
  }
  if (gpu_resolve_texture_) {
    GetFunctions().DeleteTextures(1, &gpu_resolve_texture_);
    gpu_resolve_texture_ = 0;
  }
  if (gpu_resolve_sampler_) {
    GetFunctions().DeleteSamplers(1, &gpu_resolve_sampler_);
    gpu_resolve_sampler_ = 0;
  }
  if (gpu_resolve_vao_) {
    GetFunctions().DeleteVertexArrays(1, &gpu_resolve_vao_);
    gpu_resolve_vao_ = 0;
  }
  if (gpu_resolve_program_) {
    GetFunctions().DeleteProgram(gpu_resolve_program_);
    gpu_resolve_program_ = 0;
  }
  gpu_resolve_texture_width_ = 0;
  gpu_resolve_texture_height_ = 0;
  gpu_resolved_valid_ = false;
  bound_color_texture_ = 0;
  bound_depth_texture_ = 0;
  draw_framebuffer_valid_ = false;
  if (draw_framebuffer_) {
    GetFunctions().DeleteFramebuffers(1, &draw_framebuffer_);
    draw_framebuffer_ = 0;
  }
  ShutdownCommon();
}

void GlesRenderTargetCache::ClearCache() {
  RenderTargetCache::ClearCache();
  last_update_color_texture_ = 0;
  last_update_depth_texture_ = 0;
  draw_width_ = draw_height_ = 0;
  draw_pixel_width_ = draw_pixel_height_ = 0;
  gpu_resolved_valid_ = false;
  bound_color_texture_ = 0;
  bound_depth_texture_ = 0;
  draw_framebuffer_valid_ = false;
}

void GlesRenderTargetCache::DestroyRenderTarget(GlesRenderTarget* render_target) {
  if (!render_target) {
    return;
  }
  if (render_target->texture && (render_target->texture == bound_color_texture_ ||
                                 render_target->texture == bound_depth_texture_)) {
    bound_color_texture_ = 0;
    bound_depth_texture_ = 0;
    draw_framebuffer_valid_ = false;
  }
  if (render_target->framebuffer) {
    GetFunctions().DeleteFramebuffers(1, &render_target->framebuffer);
  }
  if (render_target->texture) {
    GetFunctions().DeleteTextures(1, &render_target->texture);
  }
  delete render_target;
}

RenderTargetCache::RenderTarget* GlesRenderTargetCache::CreateRenderTarget(RenderTargetKey key) {
  const uint32_t width = key.GetWidth();
  const uint32_t height = GetRenderTargetHeight(key.pitch_tiles_at_32bpp, key.msaa_samples);
  const uint32_t pixel_width = std::max(1u, ScaleDownCeil(width, render_downscale_));
  const uint32_t pixel_height = std::max(1u, ScaleDownCeil(height, render_downscale_));
  if (!width || !height || width > max_width_ || height > max_height_ ||
      pixel_width > max_width_ || pixel_height > max_height_) {
    return nullptr;
  }

  GLenum internal_format;
  GLenum attachment;
  if (key.is_depth) {
    internal_format = DepthFormatToGL(key.GetDepthFormat());
    attachment = GL_DEPTH_STENCIL_ATTACHMENT;
  } else {
    internal_format = ColorFormatToGL(key.GetColorFormat());
    attachment = GL_COLOR_ATTACHMENT0;
  }
  if (!internal_format) {
    static uint32_t logged_format_mask = 0;
    const uint32_t format_bit = 1u << (key.resource_format & 31);
    if (!(logged_format_mask & format_bit)) {
      logged_format_mask |= format_bit;
      REXGPU_WARN("GLES render target cache: unsupported {} format {}",
                  key.is_depth ? "depth" : "color", key.GetFormatName());
    }
    return nullptr;
  }
  if (GetGlesSettings().log_render_targets) {
    static uint64_t logged_targets = 0;
    const uint64_t target_bit = uint64_t(1) << (key.resource_format & 63);
    if (!(logged_targets & target_bit)) {
      logged_targets |= target_bit;
      REXGPU_INFO("GLES render target: {} ({}x{}, pixel {}x{}, internal 0x{:X}, {}x MSAA)",
                  key.GetDebugName(), width, height, pixel_width, pixel_height,
                  uint32_t(internal_format), uint32_t(key.msaa_samples) + 1);
    }
  }

  GlesRenderTarget* render_target = new GlesRenderTarget(
      key, width, height, pixel_width, pixel_height, key.is_depth, internal_format, attachment);
  GetFunctions().GenTextures(1, &render_target->texture);
  if (!render_target->texture) {
    delete render_target;
    return nullptr;
  }
  GetFunctions().ActiveTexture(GLenum(GL_TEXTURE0 + kScratchTextureUnit));
  GetFunctions().BindTexture(GL_TEXTURE_2D, render_target->texture);
  GLenum format = GL_RGBA;
  GLenum type = GL_UNSIGNED_BYTE;
  if (key.is_depth) {
    format = GL_DEPTH_STENCIL;
    type = GL_UNSIGNED_INT_24_8;
  } else if (internal_format == GL_RG16F) {
    format = GL_RG;
    type = GL_FLOAT;
  } else if (internal_format == GL_RG32F) {
    format = GL_RG;
    type = GL_FLOAT;
  } else if (internal_format == GL_RGBA16F) {
    format = GL_RGBA;
    type = GL_FLOAT;
  }
  GetFunctions().TexImage2D(GL_TEXTURE_2D, 0, GLint(internal_format), GLsizei(pixel_width),
                            GLsizei(pixel_height), 0, format, type, nullptr);
  {
    const GLenum texture_error = GetFunctions().GetError();
    if (texture_error != GL_NO_ERROR) {
      REXGPU_ERROR(
          "GLES render target cache: texture allocation failed (0x{:X}) for {}x{} (pixel {}x{}) {} "
          "(internal 0x{:X}, format 0x{:X}, type 0x{:X})",
          uint32_t(texture_error), width, height, pixel_width, pixel_height,
          key.GetDebugName(), uint32_t(internal_format), uint32_t(format), uint32_t(type));
    }
  }
  GetFunctions().TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  GetFunctions().TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  GetFunctions().TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  GetFunctions().TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  GetFunctions().TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);

  GetFunctions().GenFramebuffers(1, &render_target->framebuffer);
  GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, render_target->framebuffer);
  GetFunctions().FramebufferTexture2D(GL_FRAMEBUFFER, attachment, GL_TEXTURE_2D, render_target->texture, 0);
  const GLenum status = GetFunctions().CheckFramebufferStatus(GL_FRAMEBUFFER);
  GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, 0);
  framebuffer_binding_valid_ = false;
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    REXGPU_ERROR("GLES render target cache: framebuffer incomplete (0x{:X}) for {}", uint32_t(status),
                 key.GetDebugName());
    DestroyRenderTarget(render_target);
    return nullptr;
  }

  REXGPU_DEBUG("GLES render target cache: created {}x{} (pixel {}x{}) {} render target ({})",
               width, height, pixel_width, pixel_height,
               key.is_depth ? "depth" : "color", key.GetDebugName());
  return render_target;
}

bool GlesRenderTargetCache::PerformTransfers() {
  RenderTarget* const* accumulated = last_update_accumulated_render_targets();
  const std::vector<Transfer>* transfers = last_update_transfers();
  if (!accumulated || !transfers) {
    return true;
  }
  bool all_performed = true;
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    if (accumulated[i] == nullptr || transfers[i].empty()) {
      continue;
    }
    auto* dest = static_cast<GlesRenderTarget*>(accumulated[i]);
    for (const Transfer& transfer : transfers[i]) {
      auto* source = static_cast<GlesRenderTarget*>(transfer.source);
      if (!source) {
        continue;
      }
      if (source->internal_format != dest->internal_format ||
          source->width != dest->width || source->height != dest->height) {
        static bool logged = false;
        if (!logged) {
          logged = true;
          REXGPU_WARN(
              "GLES render target cache: unsupported ownership transfer between "
              "{} and {}",
              source->key().GetDebugName(), dest->key().GetDebugName());
        }
        all_performed = false;
        continue;
      }
      Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithCutout];
      const uint32_t rectangle_count =
          transfer.GetRectangles(dest->key().base_tiles, dest->key().GetPitchTiles(),
                                 dest->key().msaa_samples, dest->key().Is64bpp(), rectangles);
      GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, source->framebuffer);
      GetFunctions().BindFramebuffer(GL_DRAW_FRAMEBUFFER, dest->framebuffer);
      const GLbitfield blit_mask =
          dest->is_depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT;
      for (uint32_t r = 0; r < rectangle_count; ++r) {
        const Transfer::Rectangle& rectangle = rectangles[r];
        if (!rectangle.width_pixels || !rectangle.height_pixels) {
          continue;
        }
        // Transfers copy EDRAM tiles between host render targets. Both are
        // stored in the same Y-mirrored convention, so the same rectangle works
        // for the source and the destination. Convert guest pixels to the
        // scaled render target resolution.
        const uint32_t ds = render_downscale_;
        const uint32_t x0 = std::min(ScaleDownFloor(rectangle.x_pixels, ds), dest->pixel_width);
        const uint32_t y0 = std::min(ScaleDownFloor(rectangle.y_pixels, ds), dest->pixel_height);
        const uint32_t x1 = std::min(ScaleDownCeil(rectangle.x_pixels + rectangle.width_pixels, ds),
                                     dest->pixel_width);
        const uint32_t y1 = std::min(ScaleDownCeil(rectangle.y_pixels + rectangle.height_pixels, ds),
                                     dest->pixel_height);
        if (x1 <= x0 || y1 <= y0) {
          continue;
        }
        GetFunctions().BlitFramebuffer(GLint(x0), GLint(y0), GLint(x1), GLint(y1),
                                       GLint(x0), GLint(y0), GLint(x1), GLint(y1), blit_mask,
                                       GL_NEAREST);
      }
      GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
      GetFunctions().BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
      GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, 0);
      framebuffer_binding_valid_ = false;
    }
  }
  return all_performed;
}

void GlesRenderTargetCache::BindDrawFramebuffer(RenderTarget* const* render_targets) {
  GLuint color_texture = 0;
  GLuint depth_texture = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t pixel_width = 0;
  uint32_t pixel_height = 0;
  if (render_targets) {
    auto* depth = static_cast<GlesRenderTarget*>(render_targets[0]);
    auto* color = static_cast<GlesRenderTarget*>(render_targets[1]);
    if (color) {
      color_texture = color->texture;
      width = color->width;
      height = color->height;
      pixel_width = color->pixel_width;
      pixel_height = color->pixel_height;
    }
    if (depth) {
      depth_texture = depth->texture;
      if (!width) {
        width = depth->width;
        height = depth->height;
        pixel_width = depth->pixel_width;
        pixel_height = depth->pixel_height;
      }
    }
  }

  draw_width_ = width;
  draw_height_ = height;
  draw_pixel_width_ = pixel_width;
  draw_pixel_height_ = pixel_height;
  last_update_color_texture_ = color_texture;
  last_update_color_width_ = width;
  last_update_color_height_ = height;
  last_update_depth_texture_ = depth_texture;

  if (!draw_framebuffer_ || (!color_texture && !depth_texture)) {
    if (!framebuffer_binding_valid_ || framebuffer_binding_ != 0) {
      GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, 0);
      framebuffer_binding_ = 0;
      framebuffer_binding_valid_ = true;
    }
    return;
  }

  if (!framebuffer_binding_valid_ || framebuffer_binding_ != draw_framebuffer_) {
    GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, draw_framebuffer_);
    framebuffer_binding_ = draw_framebuffer_;
    framebuffer_binding_valid_ = true;
  }
  if (!draw_framebuffer_valid_ || bound_color_texture_ != color_texture ||
      bound_depth_texture_ != depth_texture) {
    GetFunctions().FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                        color_texture, 0);
    GetFunctions().FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
                                        depth_texture, 0);
    if (color_texture) {
      const GLenum draw_buffer = GL_COLOR_ATTACHMENT0;
      GetFunctions().DrawBuffers(1, &draw_buffer);
    } else {
      GetFunctions().DrawBuffers(1, &GL_NONE);
    }
    if (color_texture && GetGlesSettings().green_rt) {
      GetFunctions().Disable(GL_SCISSOR_TEST);
      GetFunctions().ClearColor(0.0f, 1.0f, 0.0f, 1.0f);
      GetFunctions().Clear(GL_COLOR_BUFFER_BIT);
    }
    const GLenum status = GetFunctions().CheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        REXGPU_ERROR("GLES render target cache: draw framebuffer incomplete (0x{:X})",
                     uint32_t(status));
      }
    }
    bound_color_texture_ = color_texture;
    bound_depth_texture_ = depth_texture;
    draw_framebuffer_valid_ = true;
  }
}

bool GlesRenderTargetCache::Update(bool is_rasterization_done,
                                   reg::RB_DEPTHCONTROL normalized_depth_control,
                                   uint32_t normalized_color_mask, const Shader& vertex_shader) {
  if (!RenderTargetCache::Update(is_rasterization_done, normalized_depth_control,
                                 normalized_color_mask, vertex_shader)) {
    return false;
  }
  if (!PerformTransfers()) {
    return false;
  }
  BindDrawFramebuffer(last_update_accumulated_render_targets());
  return true;
}

void GlesRenderTargetCache::ReadRenderTargetPixels(GlesRenderTarget& render_target, uint32_t guest_x,
                                                   uint32_t guest_y, uint32_t width,
                                                   uint32_t height, uint8_t* dest,
                                                   uint32_t dest_stride) {
  // Guest row 0 is stored at GL row (pixel_height - ...), so read the mirrored
  // block and flip it while copying into the destination. One ReadPixels for the
  // whole block: a per-row readback is a synchronous round trip each, which
  // costs more than the entire rest of the frame on ANGLE/Metal.
  framebuffer_binding_valid_ = false;
  GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, render_target.framebuffer);
  GetFunctions().PixelStorei(GL_PACK_ALIGNMENT, 1);
  const auto readback_start = std::chrono::steady_clock::now();
  ++g_resolve_readback_calls;
  g_resolve_readback_bytes += size_t(width) * height * 4;
  if (render_downscale_ == 1) {
    const uint32_t gl_y_base = render_target.pixel_height - (guest_y + height);
    resolve_row_.resize(size_t(width) * height * 4);
    GetFunctions().ReadPixels(GLint(guest_x), GLint(gl_y_base), GLsizei(width), GLsizei(height),
                              GL_RGBA, GL_UNSIGNED_BYTE, resolve_row_.data());
    g_resolve_readback_seconds += std::chrono::duration<double>(
        std::chrono::steady_clock::now() - readback_start).count();
    for (uint32_t row = 0; row < height; ++row) {
      // The guest k_8_8_8_8 format is D3D A8R8G8B8, stored as B, G, R, A bytes.
      const uint8_t* source_row = resolve_row_.data() + size_t(height - 1 - row) * width * 4;
      uint8_t* dest_row = dest + size_t(row) * dest_stride;
      for (uint32_t x = 0; x < width; ++x) {
        const uint8_t* source = source_row + size_t(x) * 4;
        uint8_t* out = dest_row + size_t(x) * 4;
        out[0] = source[2];
        out[1] = source[1];
        out[2] = source[0];
        out[3] = source[3];
      }
    }
    GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    return;
  }

  // Downscaled render target: read the smaller pixel block and nearest-upsample
  // it into the guest-sized resolve dump.
  const uint32_t ds = render_downscale_;
  const uint32_t sx0 = std::min(guest_x / ds, render_target.pixel_width);
  const uint32_t sy0 = std::min(guest_y / ds, render_target.pixel_height);
  const uint32_t sx1 =
      std::min(ScaleDownCeil(guest_x + width, ds), render_target.pixel_width);
  const uint32_t sy1 =
      std::min(ScaleDownCeil(guest_y + height, ds), render_target.pixel_height);
  if (!width || !height || sx1 <= sx0 || sy1 <= sy0) {
    g_resolve_readback_seconds += std::chrono::duration<double>(
        std::chrono::steady_clock::now() - readback_start).count();
    GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    return;
  }
  const uint32_t scaled_width = sx1 - sx0;
  const uint32_t scaled_height = sy1 - sy0;
  resolve_row_.resize(size_t(scaled_width) * scaled_height * 4);
  const uint32_t gl_y_base = render_target.pixel_height - sy1;
  GetFunctions().ReadPixels(GLint(sx0), GLint(gl_y_base), GLsizei(scaled_width),
                            GLsizei(scaled_height), GL_RGBA, GL_UNSIGNED_BYTE,
                            resolve_row_.data());
  g_resolve_readback_seconds += std::chrono::duration<double>(
      std::chrono::steady_clock::now() - readback_start).count();
  for (uint32_t row = 0; row < height; ++row) {
    const uint32_t guest_y_abs = guest_y + row;
    const uint32_t sy = guest_y_abs / ds;
    const uint32_t source_row_index =
        sy < sy1 ? (sy1 - 1 - sy) : 0;
    const uint8_t* source_row =
        resolve_row_.data() + size_t(source_row_index) * scaled_width * 4;
    uint8_t* dest_row = dest + size_t(row) * dest_stride;
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t sx = (guest_x + x) / ds;
      const uint32_t source_x =
          sx >= sx0 && sx < sx1 ? (sx - sx0) : (sx < sx0 ? 0 : scaled_width - 1);
      const uint8_t* source = source_row + size_t(source_x) * 4;
      uint8_t* out = dest_row + size_t(x) * 4;
      out[0] = source[2];
      out[1] = source[1];
      out[2] = source[0];
      out[3] = source[3];
    }
  }
  GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}

bool GlesRenderTargetCache::EnsureGpuResolveResources(uint32_t width, uint32_t height) {
  if (!gpu_resolve_available_) {
    return false;
  }
  auto& gl = GetFunctions();
  if (!gpu_resolve_program_) {
    static constexpr char kVertexShader[] = R"(#version 300 es
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static constexpr char kFragmentShader[] = R"(#version 300 es
precision highp float;
uniform sampler2D u_src;
uniform vec2 u_src_size;
uniform int u_swap_rb;
out vec4 o;
void main() {
  vec2 uv = vec2(gl_FragCoord.x / u_src_size.x,
                 (u_src_size.y - gl_FragCoord.y) / u_src_size.y);
  vec4 c = texture(u_src, uv);
  if (u_swap_rb != 0) {
    c = vec4(c.b, c.g, c.r, c.a);
  }
  o = c;
}
)";
    GLuint vs = 0, fs = 0;
    if (!CompileGlslEsShader(GL_VERTEX_SHADER, kVertexShader, vs) ||
        !CompileGlslEsShader(GL_FRAGMENT_SHADER, kFragmentShader, fs)) {
      if (vs) {
        gl.DeleteShader(vs);
      }
      if (fs) {
        gl.DeleteShader(fs);
      }
      gpu_resolve_available_ = false;
      REXGPU_WARN("GLES render target cache: GPU resolve shader failed to compile; using CPU resolve");
      return false;
    }
    gpu_resolve_program_ = gl.CreateProgram();
    if (gpu_resolve_program_) {
      gl.AttachShader(gpu_resolve_program_, vs);
      gl.AttachShader(gpu_resolve_program_, fs);
      gl.LinkProgram(gpu_resolve_program_);
    }
    if (!gpu_resolve_sampler_) {
      gl.GenSamplers(1, &gpu_resolve_sampler_);
      if (gpu_resolve_sampler_) {
        gl.SamplerParameteri(gpu_resolve_sampler_, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.SamplerParameteri(gpu_resolve_sampler_, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.SamplerParameteri(gpu_resolve_sampler_, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.SamplerParameteri(gpu_resolve_sampler_, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      }
    }
    gl.DeleteShader(vs);
    gl.DeleteShader(fs);
    GLint linked = 0;
    if (gpu_resolve_program_) {
      gl.GetProgramiv(gpu_resolve_program_, GL_LINK_STATUS, &linked);
    }
    if (!linked) {
      if (gpu_resolve_program_) {
        gl.DeleteProgram(gpu_resolve_program_);
        gpu_resolve_program_ = 0;
      }
      gpu_resolve_available_ = false;
      REXGPU_WARN("GLES render target cache: GPU resolve shader failed to link; using CPU resolve");
      return false;
    }
    gpu_resolve_u_src_ = gl.GetUniformLocation(gpu_resolve_program_, "u_src");
    gpu_resolve_u_src_size_ = gl.GetUniformLocation(gpu_resolve_program_, "u_src_size");
    gpu_resolve_u_swap_rb_ = gl.GetUniformLocation(gpu_resolve_program_, "u_swap_rb");
    gl.GenVertexArrays(1, &gpu_resolve_vao_);
    if (!gpu_resolve_vao_) {
      gl.DeleteProgram(gpu_resolve_program_);
      gpu_resolve_program_ = 0;
      gpu_resolve_available_ = false;
      REXGPU_WARN("GLES render target cache: failed to create the GPU resolve VAO; using CPU resolve");
      return false;
    }
  }

  if (!gpu_resolve_texture_ || gpu_resolve_texture_width_ != width ||
      gpu_resolve_texture_height_ != height) {
    if (gpu_resolve_framebuffer_) {
      gl.DeleteFramebuffers(1, &gpu_resolve_framebuffer_);
      gpu_resolve_framebuffer_ = 0;
    }
    if (gpu_resolve_texture_) {
      gl.DeleteTextures(1, &gpu_resolve_texture_);
      gpu_resolve_texture_ = 0;
    }
    gl.GenTextures(1, &gpu_resolve_texture_);
    if (!gpu_resolve_texture_) {
      gpu_resolve_available_ = false;
      return false;
    }
    gl.ActiveTexture(GLenum(GL_TEXTURE0 + kScratchTextureUnit));
    gl.BindTexture(GL_TEXTURE_2D, gpu_resolve_texture_);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GLsizei(width), GLsizei(height), 0, GL_RGBA,
                  GL_UNSIGNED_BYTE, nullptr);
    if (gl.GetError() != GL_NO_ERROR) {
      gl.DeleteTextures(1, &gpu_resolve_texture_);
      gpu_resolve_texture_ = 0;
      gpu_resolve_available_ = false;
      REXGPU_WARN("GLES render target cache: failed to allocate the GPU resolve texture; using CPU resolve");
      return false;
    }
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl.GenFramebuffers(1, &gpu_resolve_framebuffer_);
    if (!gpu_resolve_framebuffer_) {
      gl.DeleteTextures(1, &gpu_resolve_texture_);
      gpu_resolve_texture_ = 0;
      gpu_resolve_available_ = false;
      return false;
    }
    gl.BindFramebuffer(GL_FRAMEBUFFER, gpu_resolve_framebuffer_);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            gpu_resolve_texture_, 0);
    const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    framebuffer_binding_valid_ = false;
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      gl.DeleteFramebuffers(1, &gpu_resolve_framebuffer_);
      gpu_resolve_framebuffer_ = 0;
      gl.DeleteTextures(1, &gpu_resolve_texture_);
      gpu_resolve_texture_ = 0;
      gpu_resolve_available_ = false;
      REXGPU_WARN("GLES render target cache: GPU resolve framebuffer incomplete (0x{:X}); using CPU resolve",
                  uint32_t(status));
      return false;
    }
    gpu_resolve_texture_width_ = width;
    gpu_resolve_texture_height_ = height;
  }
  return true;
}

bool GlesRenderTargetCache::RenderGpuResolveCopy(GLuint source_texture, uint32_t source_width,
                                                 uint32_t source_height, uint32_t width,
                                                 uint32_t height, bool swap_rb) {
  if (!source_texture || !source_width || !source_height || !width || !height) {
    return false;
  }
  constexpr GLint kQueryCurrentProgram = 0x8B8D;
  constexpr GLint kQueryVertexArrayBinding = 0x85B5;
  auto& gl = GetFunctions();
  GLint prev_active_tex = GL_TEXTURE0;
  GLint prev_program = 0;
  GLint prev_vao = 0;
  GLint prev_tex = 0;
  GLint prev_sampler = 0;
  gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_active_tex);
  gl.GetIntegerv(kQueryCurrentProgram, &prev_program);
  gl.GetIntegerv(kQueryVertexArrayBinding, &prev_vao);
  gl.ActiveTexture(GLenum(GL_TEXTURE0 + kScratchTextureUnit));
  gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  gl.GetIntegerv(GL_SAMPLER_BINDING, &prev_sampler);

  const bool ok = EnsureGpuResolveResources(width, height);
  if (ok) {
    gl.BindFramebuffer(GL_FRAMEBUFFER, gpu_resolve_framebuffer_);
    gl.Viewport(0, 0, GLsizei(width), GLsizei(height));
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disable(GL_DEPTH_TEST);
    gl.Disable(GL_STENCIL_TEST);
    gl.Disable(GL_CULL_FACE);
    gl.Disable(GL_BLEND);
    gl.Disable(GL_DITHER);
    gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl.UseProgram(gpu_resolve_program_);
    gl.ActiveTexture(GLenum(GL_TEXTURE0 + kScratchTextureUnit));
    gl.BindTexture(GL_TEXTURE_2D, source_texture);
    gl.BindSampler(kScratchTextureUnit,
                   render_downscale_ > 1 ? gpu_resolve_sampler_ : GLuint(0));
    if (gpu_resolve_u_src_ >= 0) {
      gl.Uniform1i(gpu_resolve_u_src_, GLint(kScratchTextureUnit));
    }
    if (gpu_resolve_u_src_size_ >= 0) {
      gl.Uniform2f(gpu_resolve_u_src_size_, float(source_width), float(source_height));
    }
    if (gpu_resolve_u_swap_rb_ >= 0) {
      gl.Uniform1i(gpu_resolve_u_swap_rb_, swap_rb ? 1 : 0);
    }
    gl.BindVertexArray(gpu_resolve_vao_);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
  }

  gl.BindVertexArray(GLuint(prev_vao));
  gl.UseProgram(GLuint(prev_program));
  gl.BindTexture(GL_TEXTURE_2D, GLuint(prev_tex));
  gl.BindSampler(kScratchTextureUnit, GLuint(prev_sampler));
  gl.ActiveTexture(GLenum(prev_active_tex));
  gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
  gl.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  framebuffer_binding_valid_ = false;
  return ok;
}

bool GlesRenderTargetCache::ResolveCopy(const memory::Memory& memory,
                                        const draw_util::ResolveInfo& resolve_info,
                                        uint32_t& written_address_out,
                                        uint32_t& written_length_out, bool& gpu_resolved_out) {
  gpu_resolved_out = false;
  const uint32_t dest_bpe_log2 =
      rex::log2_floor(FormatInfo::Get(xenos::TextureFormat(resolve_info.copy_dest_info.copy_dest_format))
                          ->bits_per_pixel >> 3);
  if (dest_bpe_log2 != 2) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXGPU_WARN("GLES render target cache: resolve to a {}-byte-per-pixel format is unsupported",
                  uint32_t(1) << dest_bpe_log2);
    }
    return false;
  }

  uint32_t dump_base, dump_row_length, dump_rows, dump_pitch;
  resolve_info.GetCopyEdramTileSpan(dump_base, dump_row_length, dump_rows, dump_pitch);
  if (!dump_row_length || !dump_rows) {
    return true;
  }

  // 1x 32bpp EDRAM tiles are 80x16 pixels.
  constexpr uint32_t kTileWidth = xenos::kEdramTileWidthSamples;
  constexpr uint32_t kTileHeight = xenos::kEdramTileHeightSamples;
  const uint32_t dump_width = dump_row_length * kTileWidth;
  const uint32_t dump_height = dump_rows * kTileHeight;

  const auto& regs = register_file();
  const uint32_t copy_dest_base = regs[XE_GPU_REG_RB_COPY_DEST_BASE];
  const auto rb_copy_dest_pitch = regs.Get<reg::RB_COPY_DEST_PITCH>();
  const auto rb_copy_dest_info = regs.Get<reg::RB_COPY_DEST_INFO>();
  const uint32_t dest_pitch = rb_copy_dest_pitch.copy_dest_pitch;
  const uint32_t copy_width = resolve_info.coordinate_info.width_div_8 * 8;
  const uint32_t copy_height = resolve_info.height_div_8 * 8;
  const uint32_t dest_origin_x = resolve_info.copy_dest_coordinate_info.offset_x_div_8 * 8;
  const uint32_t dest_origin_y = resolve_info.copy_dest_coordinate_info.offset_y_div_8 * 8;
  const uint32_t source_origin_x = resolve_info.coordinate_info.edram_offset_x_div_8 * 8;
  const uint32_t source_origin_y = resolve_info.coordinate_info.edram_offset_y_div_8 * 8;
  if (source_origin_x + copy_width > dump_width || source_origin_y + copy_height > dump_height) {
    REXGPU_ERROR("GLES render target cache: resolve copy outside the EDRAM dump");
    return false;
  }
  const uint32_t copy_end = resolve_info.copy_dest_extent_start +
                            resolve_info.copy_dest_extent_length;
  if (copy_end > SharedMemory::kBufferSize) {
    return false;
  }

  GetResolveCopyRectanglesToDump(dump_base, dump_row_length, dump_rows, dump_pitch,
                                 resolve_rectangles_);

  // Fast path: a full-frame 32-bit color resolve to the current swap texture
  // can stay entirely on the GPU. The frame is copied from the render target
  // into a linear RGBA texture (matching the CPU-decoded swap texture layout
  // and channel order), avoiding glReadPixels and the per-frame decode/upload.
  const bool gpu_resolve_eligible =
      !GetGlesSettings().no_gpu_resolve && !resolve_info.IsCopyingDepth() &&
      resolve_info.copy_dest_info.copy_dest_format == xenos::ColorFormat::k_8_8_8_8 &&
      resolve_info.copy_dest_info.copy_dest_endian == xenos::Endian128::kNone &&
      draw_resolution_scale_x() == 1 && draw_resolution_scale_y() == 1 &&
      dest_origin_x == 0 && dest_origin_y == 0 && source_origin_x == 0 && source_origin_y == 0 &&
      dest_pitch == copy_width && resolve_info.copy_dest_base == resolve_info.copy_dest_extent_start &&
      dump_row_length * kTileWidth == copy_width && dump_rows * kTileHeight == copy_height &&
      dump_width == copy_width && dump_height == copy_height &&
      resolve_rectangles_.size() == 1;
  if (!gpu_resolve_eligible && GetGlesSettings().log_resolves) {
    static uint32_t fallback_shape_logs = 0;
    if (fallback_shape_logs < 24) {
      ++fallback_shape_logs;
      REXGPU_INFO(
          "GLES resolve copy uses CPU path: depth={} fmt={} endian={} swap={} scale={}x{} "
          "dump={}x{} ({}x{} tiles) copy={}x{} src_origin={},{} dest_origin={},{} "
          "dest_pitch={} base=0x{:08X} extent=0x{:08X}+0x{:X} rects={}",
          int(resolve_info.IsCopyingDepth()), int(resolve_info.copy_dest_info.copy_dest_format),
          int(resolve_info.copy_dest_info.copy_dest_endian),
          int(resolve_info.copy_dest_info.copy_dest_swap), draw_resolution_scale_x(),
          draw_resolution_scale_y(), dump_width, dump_height, dump_row_length, dump_rows,
          copy_width, copy_height, source_origin_x, source_origin_y, dest_origin_x,
          dest_origin_y, dest_pitch, resolve_info.copy_dest_base,
          resolve_info.copy_dest_extent_start, resolve_info.copy_dest_extent_length,
          uint32_t(resolve_rectangles_.size()));
    }
  }
  if (gpu_resolve_eligible) {
    const ResolveCopyDumpRectangle& rectangle = resolve_rectangles_[0];
    auto* render_target = static_cast<GlesRenderTarget*>(rectangle.render_target);
    if (render_target && !render_target->is_depth &&
        render_target->internal_format == GL_RGBA8 &&
        render_target->key().GetColorFormat() == xenos::ColorRenderTargetFormat::k_8_8_8_8 &&
        render_target->key().msaa_samples == xenos::MsaaSamples::k1X &&
        render_target->width == copy_width && render_target->height >= copy_height &&
        rectangle.row_first == 0 && rectangle.rows * kTileHeight == copy_height &&
        rectangle.row_first_start == 0 && rectangle.row_last_end * kTileWidth == copy_width) {
      if (RenderGpuResolveCopy(render_target->texture, render_target->width,
                               render_target->height, copy_width, copy_height,
                               resolve_info.copy_dest_info.copy_dest_swap != 0)) {
        gpu_resolved_valid_ = true;
        gpu_resolved_address_ = resolve_info.copy_dest_base;
        gpu_resolved_width_ = copy_width;
        gpu_resolved_height_ = copy_height;
        gpu_resolved_format_ = xenos::TextureFormat::k_8_8_8_8;
        gpu_resolved_out = true;
        written_address_out = 0;
        written_length_out = 0;
        if (!gpu_resolve_logged_) {
          gpu_resolve_logged_ = true;
          REXGPU_INFO("GLES: GPU-side resolve path active ({}x{} k_8_8_8_8, swap_rb={})",
                      copy_width, copy_height,
                      int(resolve_info.copy_dest_info.copy_dest_swap != 0));
        }
        return true;
      }
    }
  }

  resolve_dump_.assign(size_t(dump_width) * dump_height * 4, 0);
  for (const ResolveCopyDumpRectangle& rectangle : resolve_rectangles_) {
    auto* render_target = static_cast<GlesRenderTarget*>(rectangle.render_target);
    if (!render_target) {
      continue;
    }
    ResolveCopyDumpRectangle::Dispatch dispatches[ResolveCopyDumpRectangle::kMaxDispatches];
    const uint32_t dispatch_count =
        rectangle.GetDispatches(dump_pitch, dump_row_length, dispatches);
    const uint32_t source_pitch_tiles = render_target->key().GetPitchTiles();
    for (uint32_t d = 0; d < dispatch_count; ++d) {
      const ResolveCopyDumpRectangle::Dispatch& dispatch = dispatches[d];
      // Fast path: the whole block of tiles is contiguous in the source render
      // target with the same pitch, so it can be read with a single
      // ReadPixels. Each call otherwise flushes the GPU pipeline; a full-frame
      // resolve used to issue 45 of them (~97 ms on the R36S).
      const uint32_t first_tile = dump_base + dispatch.offset;
      const uint32_t source_local_first =
          (first_tile - render_target->key().base_tiles) & (xenos::kEdramTileCount - 1);
      const uint32_t source_x = (source_local_first % source_pitch_tiles) * kTileWidth;
      const uint32_t source_y = (source_local_first / source_pitch_tiles) * kTileHeight;
      const uint32_t block_width = dispatch.width_tiles * kTileWidth;
      const uint32_t block_height = dispatch.height_tiles * kTileHeight;
      const bool block_contiguous =
          source_pitch_tiles == dump_pitch &&
          source_local_first + (dispatch.height_tiles - 1) * dump_pitch + dispatch.width_tiles <=
              xenos::kEdramTileCount &&
          (source_local_first % source_pitch_tiles) + dispatch.width_tiles <= source_pitch_tiles &&
          source_y + block_height <= render_target->height;
      if (block_contiguous) {
        const uint32_t dump_row_first = dispatch.offset / dump_pitch;
        const uint32_t first_column = dispatch.offset % dump_pitch;
        ReadRenderTargetPixels(*render_target, source_x, source_y, block_width, block_height,
                               resolve_dump_.data() +
                                   (size_t(dump_row_first) * kTileHeight * dump_width +
                                    size_t(first_column) * kTileWidth) * 4,
                               dump_width * 4);
        continue;
      }
      for (uint32_t row = 0; row < dispatch.height_tiles; ++row) {
        const uint32_t dump_row = dispatch.offset / dump_pitch + row;
        const uint32_t first_column = dispatch.offset % dump_pitch;
        // Fast path: the whole run of tiles is contiguous in the source render
        // target with the same pitch, so it can be read in a single call.
        const uint32_t first_tile =
            dump_base + dispatch.offset + row * dump_pitch;
        const uint32_t source_local_first =
            (first_tile - render_target->key().base_tiles) & (xenos::kEdramTileCount - 1);
        const uint32_t source_local_last =
            (first_tile + dispatch.width_tiles - 1 - render_target->key().base_tiles) &
            (xenos::kEdramTileCount - 1);
        const bool contiguous =
            render_target->key().GetPitchTiles() == dump_pitch &&
            source_local_last >= source_local_first &&
            source_local_last - source_local_first + 1 == dispatch.width_tiles;
        if (contiguous) {
          const uint32_t source_pitch_tiles = render_target->key().GetPitchTiles();
          const uint32_t source_x = (source_local_first % source_pitch_tiles) * kTileWidth;
          const uint32_t source_y = (source_local_first / source_pitch_tiles) * kTileHeight;
          const uint32_t copy_width = dispatch.width_tiles * kTileWidth;
          ReadRenderTargetPixels(*render_target, source_x, source_y, copy_width, kTileHeight,
                                 resolve_dump_.data() +
                                     (size_t(dump_row) * kTileHeight * dump_width +
                                      size_t(first_column) * kTileWidth) * 4,
                                 dump_width * 4);
        } else {
          // General case: read each tile separately.
          for (uint32_t column = 0; column < dispatch.width_tiles; ++column) {
            const uint32_t global_tile = first_tile + column;
            const uint32_t local_tile =
                (global_tile - render_target->key().base_tiles) & (xenos::kEdramTileCount - 1);
            const uint32_t source_pitch_tiles = render_target->key().GetPitchTiles();
            const uint32_t source_x = (local_tile % source_pitch_tiles) * kTileWidth;
            const uint32_t source_y = (local_tile / source_pitch_tiles) * kTileHeight;
            ReadRenderTargetPixels(*render_target, source_x, source_y, kTileWidth, kTileHeight,
                                   resolve_dump_.data() +
                                       (size_t(dump_row) * kTileHeight * dump_width +
                                        size_t(first_column + column) * kTileWidth) * 4,
                                   dump_width * 4);
          }
        }
      }
    }
  }


  // Copy the dumped EDRAM pixels to the guest destination texture.
  uint8_t* destination = memory.TranslatePhysical(copy_dest_base);
  for (uint32_t y = 0; y < copy_height; ++y) {
    const uint8_t* source_row =
        resolve_dump_.data() +
        (size_t(source_origin_y + y) * dump_width + source_origin_x) * 4;
    for (uint32_t x = 0; x < copy_width; ++x) {
      uint32_t value;
      std::memcpy(&value, source_row + size_t(x) * 4, 4);
      xenos::Endian endian = xenos::Endian::kNone;
      switch (rb_copy_dest_info.copy_dest_endian) {
        case xenos::Endian128::k8in16:
          endian = xenos::Endian::k8in16;
          break;
        case xenos::Endian128::k8in32:
          endian = xenos::Endian::k8in32;
          break;
        case xenos::Endian128::k16in32:
          endian = xenos::Endian::k16in32;
          break;
        default:
          break;
      }
      value = xenos::GpuSwap(value, endian);
      if (rb_copy_dest_info.copy_dest_swap) {
        value = (value & 0xFF00FF00) | ((value & 0x00FF0000) >> 16) | ((value & 0x000000FF) << 16);
      }
      const uint32_t offset = uint32_t(texture_util::GetTiledOffset2D(
          int32_t(dest_origin_x + x), int32_t(dest_origin_y + y), dest_pitch, dest_bpe_log2));
      std::memcpy(destination + offset, &value, 4);
    }
  }

  written_address_out = resolve_info.copy_dest_extent_start;
  written_length_out = resolve_info.copy_dest_extent_length;
  return true;
}

bool GlesRenderTargetCache::ResolveClear(const draw_util::ResolveInfo& resolve_info) {
  const bool clear_depth = resolve_info.IsClearingDepth();
  const bool clear_color = resolve_info.IsClearingColor();
  if (!clear_depth && !clear_color) {
    return true;
  }

  Transfer::Rectangle clear_rectangle;
  framebuffer_binding_valid_ = false;
  RenderTarget* clear_render_targets[2] = {nullptr, nullptr};
  if (!PrepareHostRenderTargetsResolveClear(resolve_info, clear_rectangle,
                                            clear_render_targets[0], clear_transfers_[0],
                                            clear_render_targets[1], clear_transfers_[1])) {
    return true;
  }
  // Perform the ownership transfers needed before clearing.
  for (uint32_t i = 0; i < 2; ++i) {
    auto* dest = static_cast<GlesRenderTarget*>(clear_render_targets[i]);
    if (!dest) {
      continue;
    }
    for (const Transfer& transfer : clear_transfers_[i]) {
      auto* source = static_cast<GlesRenderTarget*>(transfer.source);
      if (!source) {
        continue;
      }
      if (source->internal_format != dest->internal_format || source->width != dest->width ||
          source->height != dest->height) {
        continue;
      }
      Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithCutout];
      const uint32_t rectangle_count =
          transfer.GetRectangles(dest->key().base_tiles, dest->key().GetPitchTiles(),
                                 dest->key().msaa_samples, dest->key().Is64bpp(), rectangles);
      GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, source->framebuffer);
      GetFunctions().BindFramebuffer(GL_DRAW_FRAMEBUFFER, dest->framebuffer);
      for (uint32_t r = 0; r < rectangle_count; ++r) {
        const Transfer::Rectangle& rectangle = rectangles[r];
        const uint32_t ds = render_downscale_;
        const uint32_t x0 = std::min(ScaleDownFloor(rectangle.x_pixels, ds), dest->pixel_width);
        const uint32_t y0 = std::min(ScaleDownFloor(rectangle.y_pixels, ds), dest->pixel_height);
        const uint32_t x1 = std::min(ScaleDownCeil(rectangle.x_pixels + rectangle.width_pixels, ds),
                                     dest->pixel_width);
        const uint32_t y1 = std::min(ScaleDownCeil(rectangle.y_pixels + rectangle.height_pixels, ds),
                                     dest->pixel_height);
        if (x1 <= x0 || y1 <= y0) {
          continue;
        }
        GetFunctions().BlitFramebuffer(GLint(x0), GLint(y0), GLint(x1), GLint(y1),
                                       GLint(x0), GLint(y0), GLint(x1), GLint(y1),
                                       dest->is_depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT,
                                       GL_NEAREST);
      }
      GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
      GetFunctions().BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    }
  }

  auto* color_target = static_cast<GlesRenderTarget*>(clear_render_targets[1]);
  auto* depth_target = static_cast<GlesRenderTarget*>(clear_render_targets[0]);
  const uint32_t ds = render_downscale_;
  const uint32_t clear_x0 = ScaleDownFloor(clear_rectangle.x_pixels, ds);
  const uint32_t clear_y0 = ScaleDownFloor(clear_rectangle.y_pixels, ds);
  const uint32_t clear_x1 =
      ScaleDownCeil(clear_rectangle.x_pixels + clear_rectangle.width_pixels, ds);
  const uint32_t clear_y1 =
      ScaleDownCeil(clear_rectangle.y_pixels + clear_rectangle.height_pixels, ds);
  const uint32_t clear_pixel_width = std::max(1u, clear_x1 > clear_x0 ? clear_x1 - clear_x0 : 1u);
  if (clear_color && color_target) {
    const uint32_t clear_value = uint32_t(resolve_info.rb_color_clear);
    const uint32_t sy0 = std::min(clear_y0, color_target->pixel_height);
    const uint32_t sy1 = std::min(clear_y1, color_target->pixel_height);
    GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, color_target->framebuffer);
    GetFunctions().Enable(GL_SCISSOR_TEST);
    GetFunctions().Scissor(GLint(std::min(clear_x0, color_target->pixel_width)),
                  GLint(color_target->pixel_height - sy1),
                  GLsizei(clear_pixel_width),
                  GLsizei(std::max(1u, sy1 > sy0 ? sy1 - sy0 : 1u)));
    GetFunctions().ClearColor(float(clear_value & 0xFF) / 255.0f, float((clear_value >> 8) & 0xFF) / 255.0f,
                     float((clear_value >> 16) & 0xFF) / 255.0f,
                     float((clear_value >> 24) & 0xFF) / 255.0f);
    GetFunctions().Clear(GL_COLOR_BUFFER_BIT);
    GetFunctions().Disable(GL_SCISSOR_TEST);
    GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  if (clear_depth && depth_target) {
    // Depth clears in resolve are rare for the titles this backend targets; the
    // guest normally clears depth with a draw. Do the color-equivalent clear for
    // the unorm24 representation anyway.
    const uint32_t depth_clear = resolve_info.rb_depth_clear;
    const uint32_t sy0 = std::min(clear_y0, depth_target->pixel_height);
    const uint32_t sy1 = std::min(clear_y1, depth_target->pixel_height);
    GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, depth_target->framebuffer);
    GetFunctions().Enable(GL_SCISSOR_TEST);
    GetFunctions().Scissor(GLint(std::min(clear_x0, depth_target->pixel_width)),
                  GLint(depth_target->pixel_height - sy1),
                  GLsizei(clear_pixel_width),
                  GLsizei(std::max(1u, sy1 > sy0 ? sy1 - sy0 : 1u)));
    GetFunctions().ClearDepthf(float(depth_clear & 0xFFFFFF) / 16777215.0f);
    GetFunctions().ClearStencil(GLint((depth_clear >> 24) & 0xFF));
    GetFunctions().Clear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    GetFunctions().Disable(GL_SCISSOR_TEST);
    GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  framebuffer_binding_valid_ = false;
  return true;
}

bool GlesRenderTargetCache::Resolve(const memory::Memory& memory, GlesSharedMemory& shared_memory,
                                    GlesTextureCache& texture_cache,
                                    uint32_t& written_address_out, uint32_t& written_length_out) {
  written_address_out = 0;
  written_length_out = 0;

  draw_util::ResolveInfo resolve_info;
  if (!draw_util::GetResolveInfo(register_file(), memory, draw_resolution_scale_x(),
                                 draw_resolution_scale_y(), false, false, resolve_info)) {
    return false;
  }
  if (!resolve_info.coordinate_info.width_div_8 || !resolve_info.height_div_8) {
    return true;
  }

  gpu_resolved_valid_ = false;
  bool copied = true;
  bool gpu_resolved = false;
  if (resolve_info.copy_dest_extent_length) {
    copied = ResolveCopy(memory, resolve_info, written_address_out, written_length_out,
                         gpu_resolved);
    if (copied && written_length_out && !gpu_resolved) {
      // Keep the shared-memory (SSBO) mirror in sync and let the texture cache
      // know the data came from the GPU.
      shared_memory.WriteRangeFromGuestMemory(written_address_out, written_length_out);
      texture_cache.MarkRangeAsResolved(written_address_out, written_length_out);
      shared_memory.RangeWrittenByGpu(written_address_out, written_length_out);
    }
  }
  const bool cleared = ResolveClear(resolve_info);
  return copied && cleared;
}

}  // namespace rex::graphics::gles
