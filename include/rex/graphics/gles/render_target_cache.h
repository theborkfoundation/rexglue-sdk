/**
 * @file        graphics/gles/render_target_cache.h
 * @brief       EDRAM emulation with GLES framebuffer objects
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */

#pragma once

#include <cstdint>
#include <vector>

#include <rex/graphics/pipeline/render_target/cache.h>

#include "gl.h"

namespace rex::graphics::gles {

using namespace ::rex::gles;

class GlesSharedMemory;
class GlesTextureCache;

class GlesRenderTargetCache final : public RenderTargetCache {
 public:
  GlesRenderTargetCache(const RegisterFile& register_file, const memory::Memory& memory,
                        uint32_t draw_resolution_scale_x, uint32_t draw_resolution_scale_y);
  ~GlesRenderTargetCache() override;

  bool Initialize();
  void Shutdown();

  Path GetPath() const override { return Path::kHostRenderTargets; }

  void ClearCache() override;

  // Performs the resolve/copy according to the current registers into guest
  // memory, and clears the render targets if requested.
  bool Resolve(const memory::Memory& memory, GlesSharedMemory& shared_memory,
               GlesTextureCache& texture_cache, uint32_t& written_address_out,
               uint32_t& written_length_out);

  bool Update(bool is_rasterization_done, reg::RB_DEPTHCONTROL normalized_depth_control,
              uint32_t normalized_color_mask, const Shader& vertex_shader) override;

  // Framebuffer with the last update's render targets attached, ready for
  // drawing (0 if nothing is bound).
  GLuint draw_framebuffer() const { return draw_framebuffer_; }
  // Guest (logical) render target dimensions used for viewport/scissor math.
  uint32_t draw_width() const { return draw_width_; }
  uint32_t draw_height() const { return draw_height_; }
  // Actual GL texture dimensions of the bound render targets (guest dimensions
  // divided by render_downscale()).
  uint32_t draw_pixel_width() const { return draw_pixel_width_; }
  uint32_t draw_pixel_height() const { return draw_pixel_height_; }
  // Internal render resolution downscale factor (1 = full resolution, 2 = half,
  // 4 = quarter), configured by GLES_RENDER_DOWNSCALE.
  uint32_t render_downscale() const { return render_downscale_; }
  // Color texture of the last update's color render target (for presentation),
  // or 0.
  GLuint last_update_color_texture() const { return last_update_color_texture_; }
  uint32_t last_update_color_width() const { return last_update_color_width_; }
  uint32_t last_update_color_height() const { return last_update_color_height_; }

  // GPU-side resolve fast path: the last resolve copy is kept as a linear GL
  // texture in the same orientation/format as the decompressed swap texture.
  bool has_gpu_resolved_image() const { return gpu_resolved_valid_; }
  uint32_t gpu_resolved_address() const { return gpu_resolved_address_; }
  uint32_t gpu_resolved_width() const { return gpu_resolved_width_; }
  uint32_t gpu_resolved_height() const { return gpu_resolved_height_; }
  xenos::TextureFormat gpu_resolved_format() const { return gpu_resolved_format_; }
  GLuint gpu_resolved_texture() const { return gpu_resolve_texture_; }
  GLuint gpu_resolved_framebuffer() const { return gpu_resolve_framebuffer_; }
  void ConsumeGpuResolvedImage() { gpu_resolved_valid_ = false; }
  // Forget which framebuffer is currently bound after external GL code (the
  // presenter, readback or debug paths) changes the GL_FRAMEBUFFER binding.
  void InvalidateFramebufferBinding() { framebuffer_binding_valid_ = false; }

 protected:
  uint32_t GetMaxRenderTargetWidth() const override { return max_width_; }
  uint32_t GetMaxRenderTargetHeight() const override { return max_height_; }
  RenderTarget* CreateRenderTarget(RenderTargetKey key) override;
  bool IsHostDepthEncodingDifferent(xenos::DepthRenderTargetFormat format) const override {
    (void)format;
    return false;
  }
  bool IsGammaFormatHostStorageSeparate() const override { return false; }

 private:
  struct GlesRenderTarget final : RenderTarget {
    GlesRenderTarget(RenderTargetKey key, uint32_t width, uint32_t height,
                     uint32_t pixel_width, uint32_t pixel_height, bool is_depth,
                     GLenum internal_format, GLenum attachment)
        : RenderTarget(key),
          width(width),
          height(height),
          pixel_width(pixel_width),
          pixel_height(pixel_height),
          is_depth(is_depth),
          internal_format(internal_format),
          attachment(attachment) {}

    // Guest logical dimensions (EDRAM/guest pixels).
    uint32_t width;
    uint32_t height;
    // Host GL texture dimensions, divided by render_downscale_.
    uint32_t pixel_width;
    uint32_t pixel_height;
    bool is_depth;
    GLenum internal_format;
    GLenum attachment;
    GLuint texture = 0;
    GLuint framebuffer = 0;
  };

  bool PerformTransfers();
  void BindDrawFramebuffer(RenderTarget* const* render_targets);
  void DestroyRenderTarget(GlesRenderTarget* render_target);

  // Resolve helpers.
  bool ResolveCopy(const memory::Memory& memory, const draw_util::ResolveInfo& resolve_info,
                   uint32_t& written_address_out, uint32_t& written_length_out,
                   bool& gpu_resolved_out);
  bool ResolveClear(const draw_util::ResolveInfo& resolve_info);
  void ReadRenderTargetPixels(GlesRenderTarget& render_target, uint32_t guest_x, uint32_t guest_y,
                              uint32_t width, uint32_t height, uint8_t* dest, uint32_t dest_stride);

  bool EnsureGpuResolveResources(uint32_t width, uint32_t height);
  bool RenderGpuResolveCopy(GLuint source_texture, uint32_t source_width, uint32_t source_height,
                            uint32_t width, uint32_t height, bool swap_rb);

  const memory::Memory& memory_;
  uint32_t max_width_ = 0;
  uint32_t max_height_ = 0;

  GLuint draw_framebuffer_ = 0;
  // Cached attachments of draw_framebuffer_ so repeated draws using the same
  // render targets skip glFramebufferTexture2D/glCheckFramebufferStatus.
  GLuint bound_color_texture_ = 0;
  GLuint bound_depth_texture_ = 0;
  bool draw_framebuffer_valid_ = false;
  // Last GL_FRAMEBUFFER binding made/observed by BindDrawFramebuffer, so
  // consecutive draws to the same render target skip glBindFramebuffer.
  GLuint framebuffer_binding_ = 0;
  bool framebuffer_binding_valid_ = false;
  uint32_t draw_width_ = 0;
  uint32_t draw_height_ = 0;
  uint32_t draw_pixel_width_ = 0;
  uint32_t draw_pixel_height_ = 0;
  uint32_t render_downscale_ = 1;
  GLuint last_update_color_texture_ = 0;
  uint32_t last_update_color_width_ = 0;
  uint32_t last_update_color_height_ = 0;
  GLuint last_update_depth_texture_ = 0;

  std::vector<uint8_t> resolve_dump_;
  std::vector<uint8_t> resolve_row_;
  std::vector<ResolveCopyDumpRectangle> resolve_rectangles_;
  std::vector<Transfer> clear_transfers_[2];

  // GPU-side resolve copy resources.
  GLuint gpu_resolve_program_ = 0;
  GLuint gpu_resolve_vao_ = 0;
  GLuint gpu_resolve_texture_ = 0;
  GLuint gpu_resolve_framebuffer_ = 0;
  GLuint gpu_resolve_sampler_ = 0;
  GLint gpu_resolve_u_src_ = -1;
  GLint gpu_resolve_u_src_size_ = -1;
  GLint gpu_resolve_u_swap_rb_ = -1;
  uint32_t gpu_resolve_texture_width_ = 0;
  uint32_t gpu_resolve_texture_height_ = 0;
  bool gpu_resolve_available_ = true;
  bool gpu_resolve_logged_ = false;
  bool gpu_resolved_valid_ = false;
  uint32_t gpu_resolved_address_ = 0;
  uint32_t gpu_resolved_width_ = 0;
  uint32_t gpu_resolved_height_ = 0;
  xenos::TextureFormat gpu_resolved_format_ = xenos::TextureFormat::k_8_8_8_8;
};

}  // namespace rex::graphics::gles
