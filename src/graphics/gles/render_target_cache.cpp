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

inline uint16_t FloatToHalf(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  const uint16_t sign = uint16_t((bits >> 16) & 0x8000u);
  const uint32_t abs_bits = bits & 0x7FFFFFFFu;
  const uint32_t exponent = abs_bits >> 23;
  uint32_t mantissa = abs_bits & 0x7FFFFFu;
  if (exponent == 0xFF) {
    return uint16_t(sign | 0x7C00u | (mantissa ? 0x0200u : 0u));
  }
  int32_t half_exponent = int32_t(exponent) - 112;  // 127 - 15
  if (half_exponent >= 31) {
    return uint16_t(sign | 0x7C00u);
  }
  if (half_exponent <= 0) {
    if (half_exponent < -10) {
      return sign;
    }
    mantissa |= 0x800000u;
    const uint32_t shift = uint32_t(14 - half_exponent);
    uint32_t half_mantissa = mantissa >> shift;
    const uint32_t remainder = mantissa & ((1u << shift) - 1u);
    const uint32_t halfway = 1u << (shift - 1u);
    if (remainder > halfway || (remainder == halfway && (half_mantissa & 1u))) {
      ++half_mantissa;
    }
    return uint16_t(sign | half_mantissa);
  }
  uint32_t half_mantissa = mantissa >> 13;
  const uint32_t remainder = mantissa & 0x1FFFu;
  if (remainder > 0x1000u || (remainder == 0x1000u && (half_mantissa & 1u))) {
    ++half_mantissa;
    if (half_mantissa == 0x400u) {
      half_mantissa = 0;
      ++half_exponent;
      if (half_exponent >= 31) {
        return uint16_t(sign | 0x7C00u);
      }
    }
  }
  return uint16_t(sign | (uint32_t(half_exponent) << 10) | half_mantissa);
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
    render_downscale_ = 1;
    while (render_downscale_ < 16 && requested >= int(render_downscale_ * 2)) {
      render_downscale_ *= 2;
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
  for (GpuResolvedImage& image : gpu_resolved_images_) {
    if (image.framebuffer) {
      GetFunctions().DeleteFramebuffers(1, &image.framebuffer);
    }
    if (image.texture) {
      GetFunctions().DeleteTextures(1, &image.texture);
    }
  }
  gpu_resolved_images_.clear();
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
  if (status == GL_FRAMEBUFFER_COMPLETE) {
    // TexImage2D with nullptr leaves the contents undefined. Some drivers
    // return uninitialized memory (including NaNs for 16F targets) to shader
    // sampling, which turns into persistent artefacts if the game resolves a
    // target before fully covering it. Start render targets cleared like an
    // idle EDRAM surface.
    auto& gl = GetFunctions();
    gl.Disable(GL_SCISSOR_TEST);
    if (!key.is_depth) {
      gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      gl.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
      gl.Clear(GL_COLOR_BUFFER_BIT);
    } else {
      gl.DepthMask(GL_TRUE);
      gl.ClearDepthf(1.0f);
      gl.ClearStencil(0);
      gl.Clear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
  }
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
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    if (accumulated[i] == nullptr || transfers[i].empty()) {
      continue;
    }
    auto* dest = static_cast<GlesRenderTarget*>(accumulated[i]);
    for (const Transfer& transfer : transfers[i]) {
      auto* source = static_cast<GlesRenderTarget*>(transfer.source);
      PerformTransfer(source, dest, transfer);
    }
  }
  return true;
}

void GlesRenderTargetCache::PerformTransfer(GlesRenderTarget* source, GlesRenderTarget* dest,
                                            const Transfer& transfer) {
  if (!source || !dest) {
    return;
  }
  if (source->internal_format != dest->internal_format || source->is_depth != dest->is_depth) {
    // Mismatched formats cannot be blitted directly between host textures.
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXGPU_WARN(
          "GLES render target cache: skipping unsupported ownership transfer between "
          "{} and {}",
          source->key().GetDebugName(), dest->key().GetDebugName());
    }
    return;
  }

  // The same EDRAM tile range maps to different pixel rectangles in the source
  // and destination surfaces when their MSAA sample counts (or bpp) differ.
  // FF2 alternates 4xMSAA and 1xMSAA targets at the same EDRAM base; the 4xMSAA
  // target is stored at half size in both axes relative to the 1xMSAA one.
  Transfer::Rectangle src_rects[Transfer::kMaxRectanglesWithCutout];
  Transfer::Rectangle dst_rects[Transfer::kMaxRectanglesWithCutout];
  const uint32_t src_count =
      transfer.GetRectangles(source->key().base_tiles, source->key().GetPitchTiles(),
                             source->key().msaa_samples, source->key().Is64bpp(), src_rects);
  const uint32_t dst_count =
      transfer.GetRectangles(dest->key().base_tiles, dest->key().GetPitchTiles(),
                             dest->key().msaa_samples, dest->key().Is64bpp(), dst_rects);
  if (src_count != dst_count) {
    static bool logged_mismatch = false;
    if (!logged_mismatch) {
      logged_mismatch = true;
      REXGPU_WARN(
          "GLES render target cache: skipping ownership transfer between {} and {} "
          "(incompatible tile layouts)",
          source->key().GetDebugName(), dest->key().GetDebugName());
    }
    return;
  }

  // Blits obey the scissor test and colour write mask; the GL state cache may
  // still have the scissor box from the previous draw, which would clip the
  // transfer (e.g. a 640-wide scissor clipping the right half of a 1280-wide
  // 4x-to-1x transfer).
  const GLboolean saved_scissor_enabled =
      GetFunctions().IsEnabled(GL_SCISSOR_TEST) ? GL_TRUE : GL_FALSE;
  GLint saved_scissor_box[4] = {0, 0, 0, 0};
  if (saved_scissor_enabled) {
    GetFunctions().GetIntegerv(0x0C10, saved_scissor_box);  // GL_SCISSOR_BOX
    GetFunctions().Disable(GL_SCISSOR_TEST);
  }
  GLint saved_color_mask[4] = {1, 1, 1, 1};
  GetFunctions().GetIntegerv(0x0C23, saved_color_mask);  // GL_COLOR_WRITEMASK
  const bool color_mask_all = saved_color_mask[0] && saved_color_mask[1] &&
                              saved_color_mask[2] && saved_color_mask[3];
  if (!color_mask_all) {
    GetFunctions().ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  }

  const uint32_t ds = render_downscale_;
  const GLbitfield blit_mask = dest->is_depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT;
  GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, source->framebuffer);
  GetFunctions().BindFramebuffer(GL_DRAW_FRAMEBUFFER, dest->framebuffer);
  for (uint32_t r = 0; r < dst_count; ++r) {
    const Transfer::Rectangle& sr = src_rects[r];
    const Transfer::Rectangle& dr = dst_rects[r];
    if (!sr.width_pixels || !sr.height_pixels || !dr.width_pixels || !dr.height_pixels) {
      continue;
    }
    const uint32_t sx0 = std::min(ScaleDownFloor(sr.x_pixels, ds), source->pixel_width);
    const uint32_t sx1 = std::min(ScaleDownCeil(sr.x_pixels + sr.width_pixels, ds),
                                  source->pixel_width);
    const uint32_t sy0 = std::min(ScaleDownFloor(sr.y_pixels, ds), source->pixel_height);
    const uint32_t sy1 = std::min(ScaleDownCeil(sr.y_pixels + sr.height_pixels, ds),
                                  source->pixel_height);
    const uint32_t dx0 = std::min(ScaleDownFloor(dr.x_pixels, ds), dest->pixel_width);
    const uint32_t dx1 = std::min(ScaleDownCeil(dr.x_pixels + dr.width_pixels, ds),
                                  dest->pixel_width);
    const uint32_t dy0 = std::min(ScaleDownFloor(dr.y_pixels, ds), dest->pixel_height);
    const uint32_t dy1 = std::min(ScaleDownCeil(dr.y_pixels + dr.height_pixels, ds),
                                  dest->pixel_height);
    if (sx1 <= sx0 || sy1 <= sy0 || dx1 <= dx0 || dy1 <= dy0) {
      continue;
    }
    if (source->is_depth && ((sx1 - sx0) != (dx1 - dx0) || (sy1 - sy0) != (dy1 - dy0))) {
      // OpenGL ES 3.0 does not allow scaled depth/stencil blits.
      continue;
    }
    // Guest row 0 is stored at the top GL row of render targets (the draw
    // viewport mirrors Y), so mirror the rectangle when blitting.
    const GLint src_gl_y0 = GLint(source->pixel_height - sy1);
    const GLint src_gl_y1 = GLint(source->pixel_height - sy0);
    const GLint dst_gl_y0 = GLint(dest->pixel_height - dy1);
    const GLint dst_gl_y1 = GLint(dest->pixel_height - dy0);
    GetFunctions().BlitFramebuffer(GLint(sx0), src_gl_y0, GLint(sx1), src_gl_y1,
                                   GLint(dx0), dst_gl_y0, GLint(dx1), dst_gl_y1, blit_mask,
                                   GL_NEAREST);
  }

  if (!color_mask_all) {
    GetFunctions().ColorMask(GLboolean(saved_color_mask[0]), GLboolean(saved_color_mask[1]),
                             GLboolean(saved_color_mask[2]), GLboolean(saved_color_mask[3]));
  }
  if (saved_scissor_enabled) {
    GetFunctions().Scissor(saved_scissor_box[0], saved_scissor_box[1], saved_scissor_box[2],
                           saved_scissor_box[3]);
    GetFunctions().Enable(GL_SCISSOR_TEST);
  }
  GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  GetFunctions().BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  GetFunctions().BindFramebuffer(GL_FRAMEBUFFER, 0);
  framebuffer_binding_valid_ = false;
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

void GlesRenderTargetCache::ReadRenderTargetPixels(GlesRenderTarget& render_target,
                                                   uint32_t guest_x, uint32_t guest_y,
                                                   uint32_t width, uint32_t height,
                                                   uint8_t* dest, uint32_t dest_stride) {
  if (guest_x + width > render_target.width ||
      guest_y + height > render_target.height) {
    while (GetFunctions().GetError() != GL_NO_ERROR) {
    }
    static bool logged_bounds = false;
    if (!logged_bounds) {
      logged_bounds = true;
      REXGPU_WARN(
          "GLES resolve: ReadPixels out of bounds ({}x{} at {},{} > rt {}x{}, key {})",
          width, height, guest_x, guest_y, render_target.width, render_target.height,
          render_target.key().GetDebugName());
    }
    return;
  }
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
    return;
  }
  // Downscaled render targets: read the GL rows corresponding to the guest
  // block and nearest-sample down into the destination grid.
  const uint32_t ds = render_downscale_;
  const uint32_t sx0 = std::min(guest_x / ds, render_target.pixel_width);
  const uint32_t sy0 = std::min(guest_y / ds, render_target.pixel_height);
  const uint32_t sx1 =
      std::min(ScaleDownCeil(guest_x + width, ds), render_target.pixel_width);
  const uint32_t sy1 =
      std::min(ScaleDownCeil(guest_y + height, ds), render_target.pixel_height);
  const uint32_t scaled_width = sx1 > sx0 ? sx1 - sx0 : 1u;
  const uint32_t scaled_height = sy1 > sy0 ? sy1 - sy0 : 1u;
  resolve_row_.resize(size_t(scaled_width) * scaled_height * 4);
  const uint32_t gl_y_base = render_target.pixel_height - sy1;
  GetFunctions().ReadPixels(GLint(sx0), GLint(gl_y_base), GLsizei(scaled_width),
                            GLsizei(scaled_height), GL_RGBA, GL_UNSIGNED_BYTE,
                            resolve_row_.data());
  g_resolve_readback_seconds += std::chrono::duration<double>(
      std::chrono::steady_clock::now() - readback_start).count();
  for (uint32_t y = 0; y < height; ++y) {
    const uint32_t gy = guest_y + y;
    const uint32_t sy = std::min(gy / ds, scaled_height - 1);
    const uint8_t* source_row =
        resolve_row_.data() + size_t(scaled_height - 1 - sy) * scaled_width * 4;
    uint8_t* dest_row = dest + size_t(y) * dest_stride;
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t gx = guest_x + x;
      const uint32_t sx = std::min(gx / ds, scaled_width - 1);
      const uint8_t* source = source_row + size_t(sx) * 4;
      uint8_t* out = dest_row + size_t(x) * 4;
      out[0] = source[2];
      out[1] = source[1];
      out[2] = source[0];
      out[3] = source[3];
    }
  }
  GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}

void GlesRenderTargetCache::ReadRenderTargetPixelsRG16F(GlesRenderTarget& render_target,
                                                        uint32_t guest_x, uint32_t guest_y,
                                                        uint32_t width, uint32_t height,
                                                        float* dest) {
  const size_t element_count = size_t(width) * height * 2;
  if (guest_x + width > render_target.width || guest_y + height > render_target.height) {
    std::memset(dest, 0, element_count * sizeof(float));
    while (GetFunctions().GetError() != GL_NO_ERROR) {
    }
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXGPU_WARN(
          "GLES resolve: RG16F ReadPixels out of bounds ({}x{} at {},{} rt {}x{})",
          width, height, guest_x, guest_y, render_target.width, render_target.height);
    }
    return;
  }
  framebuffer_binding_valid_ = false;
  GetFunctions().BindFramebuffer(GL_READ_FRAMEBUFFER, render_target.framebuffer);
  GetFunctions().PixelStorei(GL_PACK_ALIGNMENT, 1);
  const auto readback_start = std::chrono::steady_clock::now();
  ++g_resolve_readback_calls;
  g_resolve_readback_bytes += size_t(width) * height * 4;
  // ES 3.0 readback of a half-float framebuffer is most widely supported with
  // RGBA + FLOAT (the RG/FLOAT pair is rejected by some drivers with
  // GL_INVALID_OPERATION). Read RGBA and keep the R, G channels.
  uint32_t read_width = width;
  uint32_t read_height = height;
  uint32_t read_x = guest_x;
  uint32_t read_y = guest_y;
  if (render_downscale_ > 1) {
    const uint32_t ds = render_downscale_;
    const uint32_t sx0 = std::min(guest_x / ds, render_target.pixel_width);
    const uint32_t sy0 = std::min(guest_y / ds, render_target.pixel_height);
    const uint32_t sx1 = std::min(ScaleDownCeil(guest_x + width, ds), render_target.pixel_width);
    const uint32_t sy1 = std::min(ScaleDownCeil(guest_y + height, ds), render_target.pixel_height);
    read_x = sx0;
    read_y = sy0;
    read_width = sx1 > sx0 ? sx1 - sx0 : 1u;
    read_height = sy1 > sy0 ? sy1 - sy0 : 1u;
  }
  const uint32_t gl_y_base = render_target.pixel_height - (read_y + read_height);
  resolve_row_float_.resize(size_t(read_width) * read_height * 4);
  while (GetFunctions().GetError() != GL_NO_ERROR) {
  }
  GetFunctions().ReadPixels(GLint(read_x), GLint(gl_y_base), GLsizei(read_width),
                            GLsizei(read_height), GL_RGBA, GL_FLOAT, resolve_row_float_.data());
  const GLenum error = GetFunctions().GetError();
  if (error != GL_NO_ERROR) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXGPU_WARN("GLES resolve: RG16F ReadPixels failed (0x{:X}) for {}x{} rt {}x{}",
                  uint32_t(error), width, height, render_target.width, render_target.height);
    }
    std::memset(dest, 0, element_count * sizeof(float));
    return;
  }
  g_resolve_readback_seconds += std::chrono::duration<double>(
      std::chrono::steady_clock::now() - readback_start).count();
  const uint32_t ds = std::max(1u, render_downscale_);
  for (uint32_t row = 0; row < height; ++row) {
    const uint32_t gy = (guest_y + row) / ds;
    const uint32_t sy = std::min(gy - std::min(guest_y / ds, render_target.pixel_height),
                                 read_height - 1);
    const float* source_row =
        resolve_row_float_.data() + size_t(read_height - 1 - sy) * read_width * 4;
    float* dest_row = dest + size_t(row) * width * 2;
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t gx = (guest_x + x) / ds;
      const uint32_t sx = std::min(gx - read_x, read_width - 1);
      dest_row[x * 2 + 0] = source_row[sx * 4 + 0];
      dest_row[x * 2 + 1] = source_row[sx * 4 + 1];
    }
  }
}

bool GlesRenderTargetCache::EnsureGpuResolveResources() {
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
uniform vec2 u_src_origin;
uniform vec2 u_src_scale;
uniform int u_swap_rb;
out vec4 o;
void main() {
  vec2 guest = u_src_origin + gl_FragCoord.xy * u_src_scale;
  vec2 uv = vec2(guest.x / u_src_size.x, (u_src_size.y - guest.y) / u_src_size.y);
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
    gpu_resolve_u_src_origin_ = gl.GetUniformLocation(gpu_resolve_program_, "u_src_origin");
    gpu_resolve_u_src_scale_ = gl.GetUniformLocation(gpu_resolve_program_, "u_src_scale");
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
  return true;
}

GlesRenderTargetCache::GpuResolvedImage* GlesRenderTargetCache::FindGpuResolvedImage(
    uint32_t address, uint32_t width, uint32_t height, xenos::TextureFormat format) {
  for (GpuResolvedImage& image : gpu_resolved_images_) {
    if (image.address == address && image.width == width && image.height == height &&
        image.format == format) {
      return &image;
    }
  }
  return nullptr;
}

GlesRenderTargetCache::GpuResolvedImage* GlesRenderTargetCache::EnsureGpuResolvedImage(
    uint32_t address, uint32_t width, uint32_t height, xenos::TextureFormat format,
    GLenum internal_format) {
  if (!width || !height || width > max_width_ || height > max_height_) {
    return nullptr;
  }
  // Keep RG16F/HDR resolved textures at the logical resolution: downscaling
  // them corrupts the FF2 title background on Panfrost (the water postprocess
  // chain samples them with multi-tap offsets) and only saves ~1 ms/frame.
  const bool downscale_enabled =
      GetGlesSettings().downscale_resolves && internal_format != GL_RG16F;
  const uint32_t downscale = downscale_enabled ? std::max(render_downscale_, 1u) : 1u;
  const uint32_t texture_width = std::max(1u, (width + downscale - 1) / downscale);
  const uint32_t texture_height = std::max(1u, (height + downscale - 1) / downscale);
  if (texture_width > max_width_ || texture_height > max_height_) {
    return nullptr;
  }
  if (!EnsureGpuResolveResources()) {
    return nullptr;
  }
  auto& gl = GetFunctions();
  GpuResolvedImage* slot = FindGpuResolvedImage(address, width, height, format);
  if (slot) {
    if (slot->internal_format == internal_format &&
        slot->texture_width == texture_width && slot->texture_height == texture_height) {
      return slot;
    }
    if (slot->framebuffer) {
      gl.DeleteFramebuffers(1, &slot->framebuffer);
    }
    if (slot->texture) {
      gl.DeleteTextures(1, &slot->texture);
    }
    *slot = GpuResolvedImage{};
  } else {
    gpu_resolved_images_.emplace_back();
    slot = &gpu_resolved_images_.back();
  }
  GpuResolvedImage& image = *slot;
  image.address = address;
  image.width = width;
  image.height = height;
  image.texture_width = texture_width;
  image.texture_height = texture_height;
  image.format = format;
  image.internal_format = internal_format;
  gl.GenTextures(1, &image.texture);
  if (!image.texture) {
    return nullptr;
  }
  gl.ActiveTexture(GLenum(GL_TEXTURE0 + kScratchTextureUnit));
  gl.BindTexture(GL_TEXTURE_2D_ARRAY, image.texture);
  if (internal_format == GL_RG16F) {
    gl.TexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RG16F, GLsizei(texture_width),
                  GLsizei(texture_height), 1, 0, GL_RG, GL_HALF_FLOAT, nullptr);
  } else {
    gl.TexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, GLsizei(texture_width),
                  GLsizei(texture_height), 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  }
  if (gl.GetError() != GL_NO_ERROR) {
    static bool logged_alloc = false;
    if (!logged_alloc) {
      logged_alloc = true;
      REXGPU_WARN("GLES render target cache: failed to allocate a GPU resolve texture ({}x{}, internal 0x{:X})",
                  texture_width, texture_height, uint32_t(internal_format));
    }
    gl.DeleteTextures(1, &image.texture);
    return nullptr;
  }
  gl.TexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  gl.TexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  gl.TexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  gl.TexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  gl.TexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
  gl.TexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
  gl.GenFramebuffers(1, &image.framebuffer);
  if (!image.framebuffer) {
    gl.DeleteTextures(1, &image.texture);
    return nullptr;
  }
  gl.BindFramebuffer(GL_FRAMEBUFFER, image.framebuffer);
  gl.FramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, image.texture, 0, 0);
  const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
  if (status == GL_FRAMEBUFFER_COMPLETE) {
    // TexImage3D(nullptr) leaves undefined content, which the host driver can
    // return as NaN in RG16F targets; clear on creation like the regular
    // render targets.
    gl.Disable(GL_SCISSOR_TEST);
    gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl.Viewport(0, 0, GLsizei(texture_width), GLsizei(texture_height));
    gl.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    gl.Clear(GL_COLOR_BUFFER_BIT);
  }
  gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
  framebuffer_binding_valid_ = false;
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    static bool logged_incomplete = false;
    if (!logged_incomplete) {
      logged_incomplete = true;
      REXGPU_WARN("GLES render target cache: GPU resolve framebuffer incomplete (0x{:X}) for {}x{} internal 0x{:X}",
                  uint32_t(status), texture_width, texture_height,
                  uint32_t(internal_format));
    }
    gl.DeleteFramebuffers(1, &image.framebuffer);
    gl.DeleteTextures(1, &image.texture);
    return nullptr;
  }
  return &image;
}

bool GlesRenderTargetCache::RenderGpuResolveCopy(GpuResolvedImage& image,
                                                 GLuint source_texture, uint32_t source_width,
                                                 uint32_t source_height, float source_origin_x,
                                                 float source_origin_y, float source_scale_x,
                                                 float source_scale_y, bool swap_rb) {
  const uint32_t width = image.texture_width;
  const uint32_t height = image.texture_height;
  if (!source_texture || !source_width || !source_height || !width || !height ||
      !image.framebuffer) {
    return false;
  }
  auto& gl = GetFunctions();
  const bool ok = EnsureGpuResolveResources();
  if (ok) {
    gl.BindFramebuffer(GL_FRAMEBUFFER, image.framebuffer);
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
    if (gpu_resolve_u_src_origin_ >= 0) {
      gl.Uniform2f(gpu_resolve_u_src_origin_, source_origin_x, source_origin_y);
    }
    if (gpu_resolve_u_src_scale_ >= 0) {
      // source_scale_x/y map a logical destination pixel to logical source
      // pixels. When the destination image is downscaled, each GL pixel spans
      // width / texture_width logical destination pixels.
      const float dest_scale_x =
          float(image.width) / float(std::max(image.texture_width, 1u));
      const float dest_scale_y =
          float(image.height) / float(std::max(image.texture_height, 1u));
      gl.Uniform2f(gpu_resolve_u_src_scale_, source_scale_x * dest_scale_x,
                   source_scale_y * dest_scale_y);
    }
    if (gpu_resolve_u_swap_rb_ >= 0) {
      gl.Uniform1i(gpu_resolve_u_swap_rb_, swap_rb ? 1 : 0);
    }
    gl.BindVertexArray(gpu_resolve_vao_);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  // The command processor invalidates its draw-state cache after a resolve and
  // restores its own VAO, so there is no need to query and restore GL state
  // here (those queries/state switches were pure overhead on every resolve).
  framebuffer_binding_valid_ = false;
  return ok;
}

bool GlesRenderTargetCache::ResolveCopy(const memory::Memory& memory,
                                        const draw_util::ResolveInfo& resolve_info,
                                        uint32_t& written_address_out,
                                        uint32_t& written_length_out, bool& gpu_resolved_out) {
  gpu_resolved_out = false;
  const xenos::ColorFormat dest_color_format = resolve_info.copy_dest_info.copy_dest_format;
  const FormatInfo& dest_format_info =
      *FormatInfo::Get(xenos::TextureFormat(dest_color_format));
  const uint32_t dest_bpe_log2 = rex::log2_floor(dest_format_info.bits_per_pixel >> 3);
  const bool dest_is_8_8_8_8 = dest_color_format == xenos::ColorFormat::k_8_8_8_8;
  const bool dest_is_16_16_float = dest_color_format == xenos::ColorFormat::k_16_16_FLOAT;
  if (dest_bpe_log2 != 2 || (!dest_is_8_8_8_8 && !dest_is_16_16_float)) {
    static uint32_t logged_formats = 0;
    const uint32_t format_bit = 1u << (uint32_t(dest_color_format) & 31);
    if (!(logged_formats & format_bit)) {
      logged_formats |= format_bit;
      REXGPU_WARN("GLES render target cache: resolve to format {} ({} bpp) is unsupported",
                  dest_format_info.name, dest_format_info.bits_per_pixel);
    }
    return false;
  }

  uint32_t dump_base, dump_row_length, dump_rows, dump_pitch;
  resolve_info.GetCopyEdramTileSpan(dump_base, dump_row_length, dump_rows, dump_pitch);
  if (!dump_row_length || !dump_rows) {
    return true;
  }

  // EDRAM tiles are 80x16 samples; 4x MSAA packs 2 samples horizontally per
  // pixel and 2x/4x MSAA pack 2 vertically, so host render targets store the
  // logical pixel grid at half size in those dimensions.
  const xenos::MsaaSamples resolve_msaa_samples =
      resolve_info.IsCopyingDepth() ? resolve_info.depth_edram_info.msaa_samples
                                    : resolve_info.color_edram_info.msaa_samples;
  const uint32_t resolve_tile_width =
      xenos::kEdramTileWidthSamples >> uint32_t(resolve_msaa_samples >= xenos::MsaaSamples::k4X);
  const uint32_t resolve_tile_height =
      xenos::kEdramTileHeightSamples >> uint32_t(resolve_msaa_samples >= xenos::MsaaSamples::k2X);
  const uint32_t dump_width = dump_row_length * resolve_tile_width;
  const uint32_t dump_height = dump_rows * resolve_tile_height;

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

  // Fast path: full-frame 32-bit color resolves stay on the GPU. The source
  // render target is copied into a linear GL texture in the same orientation
  // and format as the CPU-decoded texture cache layout. Intermediate textures
  // (and k_16_16_FLOAT HDR targets) use the same path; the texture cache
  // materialises cached entries from these images via a GPU blit instead of
  // reading back and re-decoding guest memory every frame.
  const bool gpu_resolve_candidate =
      !GetGlesSettings().no_gpu_resolve && !resolve_info.IsCopyingDepth() &&
      (dest_is_8_8_8_8 || dest_is_16_16_float) && draw_resolution_scale_x() == 1 &&
      draw_resolution_scale_y() == 1 && dest_origin_x == 0 && dest_origin_y == 0 &&
      source_origin_x == 0 && source_origin_y == 0 && dest_pitch == copy_width &&
      resolve_info.copy_dest_base == resolve_info.copy_dest_extent_start &&
      resolve_rectangles_.size() == 1;
  const bool gpu_resolve_eligible = gpu_resolve_candidate;
  if (!gpu_resolve_eligible && GetGlesSettings().log_resolves) {
    static uint32_t fallback_shape_logs = 0;
    if (fallback_shape_logs < 30) {
      ++fallback_shape_logs;
      std::string rt_debug = "none";
      if (!resolve_rectangles_.empty() && resolve_rectangles_[0].render_target) {
        auto* rt = static_cast<GlesRenderTarget*>(resolve_rectangles_[0].render_target);
        rt_debug = fmt::format("{} w={} h={}", rt->key().GetDebugName(), rt->width, rt->height);
      }
      REXGPU_INFO(
          "GLES resolve copy uses CPU path: depth={} fmt={} endian={} swap={} scale={}x{} "
          "dump={}x{} ({}x{} tiles) copy={}x{} src_origin={},{} dest_origin={},{} "
          "dest_pitch={} base=0x{:08X} extent=0x{:08X}+0x{:X} rects={} src_msaa={} tile={}x{} "
          "rt={}",
          int(resolve_info.IsCopyingDepth()), int(resolve_info.copy_dest_info.copy_dest_format),
          int(resolve_info.copy_dest_info.copy_dest_endian),
          int(resolve_info.copy_dest_info.copy_dest_swap), draw_resolution_scale_x(),
          draw_resolution_scale_y(), dump_width, dump_height, dump_row_length, dump_rows,
          copy_width, copy_height, source_origin_x, source_origin_y, dest_origin_x,
          dest_origin_y, dest_pitch, resolve_info.copy_dest_base,
          resolve_info.copy_dest_extent_start, resolve_info.copy_dest_extent_length,
          uint32_t(resolve_rectangles_.size()), uint32_t(resolve_msaa_samples),
          resolve_tile_width, resolve_tile_height, rt_debug);
    }
  }
  if (gpu_resolve_candidate) {
    const ResolveCopyDumpRectangle& rectangle = resolve_rectangles_[0];
    auto* render_target = static_cast<GlesRenderTarget*>(rectangle.render_target);
    const bool target_is_8_8_8_8 =
        render_target && !render_target->is_depth &&
        render_target->internal_format == GL_RGBA8 &&
        render_target->key().GetColorFormat() == xenos::ColorRenderTargetFormat::k_8_8_8_8;
    const bool target_is_16_16_float =
        render_target && !render_target->is_depth &&
        render_target->internal_format == GL_RG16F &&
        render_target->key().GetColorFormat() == xenos::ColorRenderTargetFormat::k_16_16_FLOAT;
    if (((dest_is_8_8_8_8 && target_is_8_8_8_8) ||
         (dest_is_16_16_float && target_is_16_16_float)) &&
        rectangle.row_first == 0 && rectangle.row_first_start == 0 &&
        rectangle.rows * resolve_tile_height >= copy_height &&
        rectangle.row_last_end * resolve_tile_width >= copy_width) {
      const xenos::MsaaSamples target_msaa = render_target->key().msaa_samples;
      const int resolve_x_log2 = int(resolve_msaa_samples >= xenos::MsaaSamples::k4X);
      const int resolve_y_log2 = int(resolve_msaa_samples >= xenos::MsaaSamples::k2X);
      const int target_x_log2 = int(target_msaa >= xenos::MsaaSamples::k4X);
      const int target_y_log2 = int(target_msaa >= xenos::MsaaSamples::k2X);
      const float source_scale_x = std::ldexp(1.0f, resolve_x_log2 - target_x_log2);
      const float source_scale_y = std::ldexp(1.0f, resolve_y_log2 - target_y_log2);
      const bool target_fits =
          copy_width * source_scale_x <= float(render_target->width) + 0.001f &&
          copy_height * source_scale_y <= float(render_target->height) + 0.001f;
      if (target_fits) {
        const GLenum internal_format = dest_is_16_16_float ? GL_RG16F : GL_RGBA8;
        const xenos::TextureFormat resolved_format =
            xenos::TextureFormat(dest_color_format);
        GpuResolvedImage* image = EnsureGpuResolvedImage(
            resolve_info.copy_dest_base, copy_width, copy_height, resolved_format,
            internal_format);
        if (image) {
          image->endianness = uint32_t(resolve_info.copy_dest_info.copy_dest_endian);
          const bool swap_rb =
              dest_is_8_8_8_8 && resolve_info.copy_dest_info.copy_dest_swap != 0;
          if (RenderGpuResolveCopy(*image, render_target->texture, render_target->width,
                                   render_target->height, 0.0f, 0.0f, source_scale_x,
                                   source_scale_y, swap_rb)) {
            gpu_resolved_out = true;
            written_address_out = resolve_info.copy_dest_extent_start;
            written_length_out = resolve_info.copy_dest_extent_length;
            if (!gpu_resolve_logged_) {
              gpu_resolve_logged_ = true;
              REXGPU_INFO(
                  "GLES: GPU-side resolve path active ({}x{} -> {}x{} {}, swap_rb={}, "
                  "scale={}x{}, downscale={})",
                  copy_width, copy_height, image->texture_width, image->texture_height,
                  dest_format_info.name, int(swap_rb), source_scale_x, source_scale_y,
                  render_downscale_);
            }
            return true;
          }
        }
      }
    }
  }

  // CPU resolve: dump the owning render target tiles into a logical-resolution
  // intermediate image, resampling when the owner's MSAA layout stores the
  // surface at a smaller logical resolution than the guest resolve expects
  // (FF2 resolves a 4xMSAA target with 1x resolve parameters, which reinterprets
  // the 4x sample grid as a 2x upscaled 1x image), then tile it into guest
  // memory with the requested endianness and channel swap.
  const bool float_resolve = dest_is_16_16_float;
  if (float_resolve) {
    resolve_dump_float_.assign(size_t(dump_width) * dump_height, 0);
  } else {
    resolve_dump_.assign(size_t(dump_width) * dump_height * 4, 0);
  }
  for (const ResolveCopyDumpRectangle& rectangle : resolve_rectangles_) {
    auto* render_target = static_cast<GlesRenderTarget*>(rectangle.render_target);
    if (!render_target) {
      continue;
    }
    const bool target_is_float = !render_target->is_depth &&
                                 render_target->internal_format == GL_RG16F;
    if (target_is_float != float_resolve) {
      static bool logged_mismatch = false;
      if (!logged_mismatch) {
        logged_mismatch = true;
        REXGPU_WARN(
            "GLES render target cache: unsupported resolve between {} target and {} destination",
            render_target->key().GetDebugName(), dest_format_info.name);
      }
      return false;
    }
    const xenos::MsaaSamples target_msaa = render_target->key().msaa_samples;
    const uint32_t target_tile_width =
        xenos::kEdramTileWidthSamples >> uint32_t(target_msaa >= xenos::MsaaSamples::k4X);
    const uint32_t target_tile_height =
        xenos::kEdramTileHeightSamples >> uint32_t(target_msaa >= xenos::MsaaSamples::k2X);
    const uint32_t target_pitch_tiles = render_target->key().GetPitchTiles();
    ResolveCopyDumpRectangle::Dispatch dispatches[ResolveCopyDumpRectangle::kMaxDispatches];
    const uint32_t dispatch_count =
        rectangle.GetDispatches(dump_pitch, dump_row_length, dispatches);
    auto place_block = [&](uint32_t src_x, uint32_t src_y, uint32_t src_block_w,
                           uint32_t src_block_h, uint32_t dst_x, uint32_t dst_y,
                           uint32_t dst_block_w, uint32_t dst_block_h) {
      if (!src_block_w || !src_block_h || !dst_block_w || !dst_block_h) {
        return;
      }
      if (src_x + src_block_w > render_target->width ||
          src_y + src_block_h > render_target->height) {
        static bool logged_bounds = false;
        if (!logged_bounds) {
          logged_bounds = true;
          REXGPU_WARN(
              "GLES resolve: target read out of bounds ({}x{} at {},{} on {} {}x{})",
              src_block_w, src_block_h, src_x, src_y, render_target->key().GetDebugName(),
              render_target->width, render_target->height);
        }
        return;
      }
      if (float_resolve) {
        resolve_block_float_.resize(size_t(src_block_w) * src_block_h * 2);
        ReadRenderTargetPixelsRG16F(*render_target, src_x, src_y, src_block_w, src_block_h,
                                    resolve_block_float_.data());
        const bool unscaled = src_block_w == dst_block_w && src_block_h == dst_block_h;
        for (uint32_t y = 0; y < dst_block_h; ++y) {
          const uint32_t sy = unscaled ? y
                                       : uint32_t(uint64_t(y) * src_block_h / dst_block_h);
          for (uint32_t x = 0; x < dst_block_w; ++x) {
            const uint32_t sx = unscaled ? x
                                         : uint32_t(uint64_t(x) * src_block_w / dst_block_w);
            const float* source = &resolve_block_float_[(size_t(sy) * src_block_w + sx) * 2];
            resolve_dump_float_[size_t(dst_y + y) * dump_width + (dst_x + x)] =
                uint32_t(FloatToHalf(source[0])) | (uint32_t(FloatToHalf(source[1])) << 16);
          }
        }
      } else {
        resolve_block_.resize(size_t(src_block_w) * src_block_h * 4);
        ReadRenderTargetPixels(*render_target, src_x, src_y, src_block_w, src_block_h,
                               resolve_block_.data(), src_block_w * 4);
        if (src_block_w == dst_block_w && src_block_h == dst_block_h) {
          for (uint32_t y = 0; y < dst_block_h; ++y) {
            std::memcpy(resolve_dump_.data() +
                            (size_t(dst_y + y) * dump_width + dst_x) * 4,
                        resolve_block_.data() + size_t(y) * src_block_w * 4,
                        size_t(dst_block_w) * 4);
          }
        } else {
          for (uint32_t y = 0; y < dst_block_h; ++y) {
            const uint32_t sy = uint32_t(uint64_t(y) * src_block_h / dst_block_h);
            for (uint32_t x = 0; x < dst_block_w; ++x) {
              const uint32_t sx = uint32_t(uint64_t(x) * src_block_w / dst_block_w);
              std::memcpy(resolve_dump_.data() +
                              (size_t(dst_y + y) * dump_width + (dst_x + x)) * 4,
                          resolve_block_.data() + (size_t(sy) * src_block_w + sx) * 4, 4);
            }
          }
        }
      }
    };
    for (uint32_t d = 0; d < dispatch_count; ++d) {
      const ResolveCopyDumpRectangle::Dispatch& dispatch = dispatches[d];
      const uint32_t first_tile = dump_base + dispatch.offset;
      const uint32_t source_local_first =
          (first_tile - render_target->key().base_tiles) & (xenos::kEdramTileCount - 1);
      const uint32_t source_x =
          (source_local_first % target_pitch_tiles) * target_tile_width;
      const uint32_t source_y =
          (source_local_first / target_pitch_tiles) * target_tile_height;
      const uint32_t src_block_width = dispatch.width_tiles * target_tile_width;
      const uint32_t src_block_height = dispatch.height_tiles * target_tile_height;
      const uint32_t dump_row_first = dispatch.offset / dump_pitch;
      const uint32_t first_column = dispatch.offset % dump_pitch;
      const uint32_t dst_block_width = dispatch.width_tiles * resolve_tile_width;
      const uint32_t dst_block_height = dispatch.height_tiles * resolve_tile_height;
      const bool block_contiguous =
          target_pitch_tiles == dump_pitch &&
          source_local_first + (dispatch.height_tiles - 1) * dump_pitch +
                  dispatch.width_tiles <=
              xenos::kEdramTileCount &&
          (source_local_first % target_pitch_tiles) + dispatch.width_tiles <=
              target_pitch_tiles;
      if (block_contiguous) {
        place_block(source_x, source_y, src_block_width, src_block_height,
                    first_column * resolve_tile_width, dump_row_first * resolve_tile_height,
                    dst_block_width, dst_block_height);
        continue;
      }
      for (uint32_t row = 0; row < dispatch.height_tiles; ++row) {
        const uint32_t dump_row = dump_row_first + row;
        const uint32_t row_first_tile = dump_base + dispatch.offset + row * dump_pitch;
        const uint32_t row_local_first =
            (row_first_tile - render_target->key().base_tiles) &
            (xenos::kEdramTileCount - 1);
        const uint32_t row_source_x =
            (row_local_first % target_pitch_tiles) * target_tile_width;
        const uint32_t row_source_y =
            (row_local_first / target_pitch_tiles) * target_tile_height;
        const uint32_t row_local_last =
            (row_first_tile + dispatch.width_tiles - 1 - render_target->key().base_tiles) &
            (xenos::kEdramTileCount - 1);
        const bool contiguous =
            target_pitch_tiles == dump_pitch && row_local_last >= row_local_first &&
            row_local_last - row_local_first + 1 == dispatch.width_tiles &&
            (row_local_first % target_pitch_tiles) + dispatch.width_tiles <=
                target_pitch_tiles;
        if (contiguous) {
          place_block(row_source_x, row_source_y, dispatch.width_tiles * target_tile_width,
                      target_tile_height, first_column * resolve_tile_width,
                      dump_row * resolve_tile_height, dst_block_width, resolve_tile_height);
        } else {
          for (uint32_t column = 0; column < dispatch.width_tiles; ++column) {
            const uint32_t global_tile = row_first_tile + column;
            const uint32_t local_tile =
                (global_tile - render_target->key().base_tiles) &
                (xenos::kEdramTileCount - 1);
            const uint32_t tile_source_x =
                (local_tile % target_pitch_tiles) * target_tile_width;
            const uint32_t tile_source_y =
                (local_tile / target_pitch_tiles) * target_tile_height;
            place_block(tile_source_x, tile_source_y, target_tile_width, target_tile_height,
                        (first_column + column) * resolve_tile_width,
                        dump_row * resolve_tile_height, resolve_tile_width,
                        resolve_tile_height);
          }
        }
      }
    }
  }

  // Copy the dumped pixels to the guest destination texture.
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
  uint8_t* destination = memory.TranslatePhysical(copy_dest_base);
  for (uint32_t y = 0; y < copy_height; ++y) {
    for (uint32_t x = 0; x < copy_width; ++x) {
      const uint32_t sx = source_origin_x + x;
      const uint32_t sy = source_origin_y + y;
      uint32_t value;
      if (float_resolve) {
        value = resolve_dump_float_[size_t(sy) * dump_width + sx];
        value = xenos::GpuSwap(value, endian);
      } else {
        std::memcpy(&value, resolve_dump_.data() + (size_t(sy) * dump_width + sx) * 4, 4);
        if (rb_copy_dest_info.copy_dest_swap) {
          value = (value & 0xFF00FF00) | ((value & 0x00FF0000) >> 16) |
                  ((value & 0x000000FF) << 16);
        }
        value = xenos::GpuSwap(value, endian);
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
      PerformTransfer(static_cast<GlesRenderTarget*>(transfer.source), dest, transfer);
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

  bool copied = true;
  bool gpu_resolved = false;
  if (resolve_info.copy_dest_extent_length) {
    copied = ResolveCopy(memory, resolve_info, written_address_out, written_length_out,
                         gpu_resolved);
    if (copied && written_length_out) {
      if (gpu_resolved) {
        const uint32_t copy_width = resolve_info.coordinate_info.width_div_8 * 8;
        const uint32_t copy_height = resolve_info.height_div_8 * 8;
        const xenos::TextureFormat resolved_format =
            xenos::TextureFormat(resolve_info.copy_dest_info.copy_dest_format);
        GpuResolvedImage* image = FindGpuResolvedImage(
            resolve_info.copy_dest_base, copy_width, copy_height, resolved_format);
        if (image) {
          texture_cache.RegisterGpuResolvedImage(
              image->address, image->width, image->height, image->format, image->endianness,
              image->internal_format, image->framebuffer, image->texture,
              image->texture_width, image->texture_height);
        }
        // Invalidate cached textures covering the resolved range so the next
        // guest draw materialises the new GPU image instead of sampling stale
        // guest memory.
        texture_cache.MarkRangeAsResolved(written_address_out, written_length_out);
      } else {
        // Keep the shared-memory (SSBO) mirror in sync and let the texture
        // cache know the data came from the GPU.
        shared_memory.WriteRangeFromGuestMemory(written_address_out, written_length_out);
        texture_cache.MarkRangeAsResolved(written_address_out, written_length_out);
        shared_memory.RangeWrittenByGpu(written_address_out, written_length_out);
      }
    }
  }
  const bool cleared = ResolveClear(resolve_info);
  return copied && cleared;
}

}  // namespace rex::graphics::gles
