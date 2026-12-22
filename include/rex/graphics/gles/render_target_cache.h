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
  void PerformTransfer(GlesRenderTarget* source, GlesRenderTarget* dest,
                       const Transfer& transfer);
  void BindDrawFramebuffer(RenderTarget* const* render_targets);
  void DestroyRenderTarget(GlesRenderTarget* render_target);

  // Resolve helpers.
  bool ResolveCopy(const memory::Memory& memory, const draw_util::ResolveInfo& resolve_info,
                   uint32_t& written_address_out, uint32_t& written_length_out,
                   bool& gpu_resolved_out);
  bool ResolveClear(const draw_util::ResolveInfo& resolve_info);
  void ReadRenderTargetPixels(GlesRenderTarget& render_target, uint32_t guest_x, uint32_t guest_y,
                              uint32_t width, uint32_t height, uint8_t* dest, uint32_t dest_stride);
  void ReadRenderTargetPixelsRG16F(GlesRenderTarget& render_target, uint32_t guest_x,
                                   uint32_t guest_y, uint32_t width, uint32_t height, float* dest);

  struct GpuResolvedImage {
    uint32_t address = 0;
    // Logical guest destination dimensions (used to match texture fetch
    // constants).
    uint32_t width = 0;
    uint32_t height = 0;
    // Actual GL texture dimensions (the logical dimensions divided by the
    // render downscale when downscaled resolves are enabled).
    uint32_t texture_width = 0;
    uint32_t texture_height = 0;
    xenos::TextureFormat format = xenos::TextureFormat::k_8_8_8_8;
    uint32_t endianness = 0;
    GLenum internal_format = GL_RGBA8;
    GLuint texture = 0;
    GLuint framebuffer = 0;
  };
  GpuResolvedImage* EnsureGpuResolvedImage(uint32_t address, uint32_t width, uint32_t height,
                                           xenos::TextureFormat format,
                                           GLenum internal_format);
  GpuResolvedImage* FindGpuResolvedImage(uint32_t address, uint32_t width, uint32_t height,
                                         xenos::TextureFormat format);
  bool EnsureGpuResolveResources();
  bool RenderGpuResolveCopy(GpuResolvedImage& image, GLuint source_texture,
                            uint32_t source_width, uint32_t source_height,
                            float source_origin_x, float source_origin_y,
                            float source_scale_x, float source_scale_y, bool swap_rb);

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
  std::vector<uint32_t> resolve_dump_float_;
  std::vector<uint8_t> resolve_row_;
  std::vector<uint8_t> resolve_block_;
  std::vector<float> resolve_row_float_;
  std::vector<float> resolve_block_float_;
  std::vector<ResolveCopyDumpRectangle> resolve_rectangles_;
  std::vector<Transfer> clear_transfers_[2];

  // GPU-side resolve copy resources. The resolved images are linear textures in
  // the same orientation/format as the CPU-decoded texture cache layouts; the
  // texture cache materialises cached entries from them on demand.
  GLuint gpu_resolve_program_ = 0;
  GLuint gpu_resolve_vao_ = 0;
  GLuint gpu_resolve_sampler_ = 0;
  GLint gpu_resolve_u_src_ = -1;
  GLint gpu_resolve_u_src_size_ = -1;
  GLint gpu_resolve_u_src_origin_ = -1;
  GLint gpu_resolve_u_src_scale_ = -1;
  GLint gpu_resolve_u_swap_rb_ = -1;
  bool gpu_resolve_available_ = true;
  bool gpu_resolve_logged_ = false;
  std::vector<GpuResolvedImage> gpu_resolved_images_;
};

}  // namespace rex::graphics::gles
