/**
 * @file        graphics/gles/command_processor.h
 * @brief       Xenos command processor for the OpenGL ES backend
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */

#pragma once

#include <chrono>
#include <memory>
#include <unordered_map>
#include <vector>

#include <rex/graphics/command_processor.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/primitive_processor.h>
#include <rex/graphics/util/draw.h>

#include "constants.h"
#include "gl.h"

namespace rex::graphics::gles {

using namespace ::rex::gles;

class GlesPipelineCache;
class GlesPrimitiveProcessor;
class GlesRenderTargetCache;
class GlesSharedMemory;
class GlesTextureCache;
class GlesProgram;
class GlesShader;

class GlesCommandProcessor final : public CommandProcessor {
 public:
  GlesCommandProcessor(GraphicsSystem* graphics_system, system::KernelState* kernel_state);
  ~GlesCommandProcessor() override;

  void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                 uint32_t frontbuffer_height) override;

 protected:
  bool SetupContext() override;
  void ShutdownContext() override;

  Shader* LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                     const uint32_t* host_address, uint32_t dword_count) override;
  bool IssueDraw(xenos::PrimitiveType prim_type, uint32_t index_count,
                 IndexBufferInfo* index_buffer_info, bool major_mode_explicit) override;
  bool IssueCopy() override;

  void WriteRegister(uint32_t index, uint32_t value) override;

 private:
  void UpdateSystemConstantValues(const PrimitiveProcessor::ProcessingResult& processing_result,
                                  const draw_util::ViewportInfo& viewport_info,
                                  uint32_t used_texture_mask,
                                  reg::RB_DEPTHCONTROL normalized_depth_control,
                                  uint32_t normalized_color_mask);
  bool UpdateBindings(const GlesShader& vertex_shader, const GlesShader* pixel_shader);
  bool BindTextures(const GlesProgram& program, const GlesShader& vertex_shader,
                    const GlesShader* pixel_shader);
  void SetStageConstants(const GlesProgram& program, const GlesShader& vertex_shader,
                         const GlesShader* pixel_shader);
  void ApplyRenderState(reg::RB_DEPTHCONTROL normalized_depth_control,
                        uint32_t normalized_color_mask, bool primitive_polygonal);
  bool DrawPrimitives(const PrimitiveProcessor::ProcessingResult& processing_result);
  void PresentSwapTexture(GLuint texture, GLenum target, uint32_t width, uint32_t height);
  void PresentRenderTargetTexture(GLuint texture, uint32_t width, uint32_t height);

  // ES 3.0 vertex memory textures.
  struct VertexMemoryTexture {
    GLuint texture = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t data_hash = 0;
    uint32_t data_size = 0;
  };
  bool BindVertexMemoryTextures(const GlesProgram& program, uint32_t index_guest_base,
                                uint32_t index_bytes);
  void UploadMemoryUniform(GLuint program, GLint location, const void* data,
                           uint32_t dword_count);
  GLuint UploadUintTexture(VertexMemoryTexture& destination, const void* data,
                           uint32_t dword_count, bool always_upload = false);

  GLuint GetWindowDrawableWidth() const;
  GLuint GetWindowDrawableHeight() const;

  std::unique_ptr<GlesSharedMemory> shared_memory_;
  std::unique_ptr<GlesTextureCache> texture_cache_;
  std::unique_ptr<GlesRenderTargetCache> render_target_cache_;
  std::unique_ptr<GlesPipelineCache> pipeline_cache_;
  std::unique_ptr<GlesPrimitiveProcessor> primitive_processor_;

  GLuint vertex_array_ = 0;
  GLuint present_framebuffer_ = 0;
  GLuint guest_index_buffer_ = 0;
  GLuint debug_program_ = 0;
  GLuint debug_white_texture_ = 0;
  GLuint debug_sample_program_ = 0;
  VertexMemoryTexture dummy_memory_texture_;
  VertexMemoryTexture index_memory_texture_;
  std::unordered_map<uint32_t, VertexMemoryTexture> vfetch_memory_textures_;
  std::vector<uint32_t> memory_texture_staging_;
  std::vector<std::pair<uint32_t, uint32_t>> vfetch_range_staging_;
  // Draw index within the current frame, for the GLES_ONLY_DRAW probe knob.
  uint32_t frame_draw_index_ = 0;

  void FlushDrawBatch();
  struct DrawBatch {
    bool active = false;
    GLuint program = 0;
    const GlesShader* vertex_shader = nullptr;
    const GlesShader* pixel_shader = nullptr;
    uint64_t vertex_modification = 0;
    uint64_t pixel_modification = 0;
    uint32_t interpolator_mask = 0;
    uint32_t ps_param_gen_pos = 0;
    uint32_t used_texture_mask = 0;
    PrimitiveProcessor::ProcessingResult processing_result = {};
    uint32_t vertex_stride_words = 0;
    uint32_t vertex_fetch_constant = 0;
    GLint memory_uniform_location = -1;
    uint32_t vertex_index_max = 0;
    uint32_t quad_count = 0;
    uint32_t vertex_count = 0;
    std::vector<uint32_t> vertex_data;
    GLint viewport[4] = {};
    GLfloat depth_range[2] = {};
    GLint scissor_box[4] = {};
    uint32_t draw_width = 0;
    uint32_t draw_height = 0;
    uint32_t depth_control_bits = 0;
    uint32_t color_mask = 0;
    SpirvShaderTranslator::SystemConstants system_constants = {};
    uint32_t bool_loop_constants[8 + 32] = {};
    uint32_t fetch_constants[32 * 6] = {};
    std::vector<uint32_t> float_constants_bits[2];
    std::vector<uint32_t> raw_registers;
  };
  DrawBatch draw_batch_;
  bool batching_enabled_ = false;

  // Optional presentation pacing (GLES_FPS_CAP, 0 = uncapped).
  double fps_cap_ = 0.0;
  // Optional adaptive quality (GLES_ADAPTIVE_QUALITY=1): when the smoothed
  // frame time exceeds GLES_ADAPTIVE_FRAME_MS (default 25 ms), reduce the
  // texture decode cap and clear cached textures.
  bool adaptive_quality_ = false;
  double adaptive_frame_budget_seconds_ = 0.025;
  double adaptive_average_frame_seconds_ = 0.0;
  uint32_t adaptive_sample_count_ = 0;
  std::chrono::steady_clock::time_point adaptive_next_reduce_time_{};

  // Per-frame GL state mirror used to skip redundant state-setting calls.
  struct GlStateCache {
    bool valid = false;
    GLuint program = 0;
    bool program_valid = false;
    GLint viewport[4] = {};
    bool viewport_valid = false;
    GLfloat depth_range[2] = {};
    bool depth_range_valid = false;
    bool scissor_enabled = false;
    bool scissor_enabled_valid = false;
    GLint scissor_box[4] = {};
    bool scissor_box_valid = false;
    bool depth_test = false;
    bool depth_test_valid = false;
    GLenum depth_func = 0;
    bool depth_func_valid = false;
    GLboolean depth_mask = GL_FALSE;
    bool depth_mask_valid = false;
    bool stencil_test = false;
    bool stencil_test_valid = false;
    bool cull_face = false;
    bool cull_face_valid = false;
    GLenum cull_mode = 0;
    bool cull_mode_valid = false;
    GLenum front_face = 0;
    bool front_face_valid = false;
    GLboolean color_mask[4] = {};
    bool color_mask_valid = false;
    bool blend = false;
    bool blend_valid = false;
    GLenum blend_src_rgb = 0, blend_dst_rgb = 0, blend_src_alpha = 0, blend_dst_alpha = 0;
    bool blend_func_valid = false;
    GLenum blend_eq_rgb = 0, blend_eq_alpha = 0;
    bool blend_eq_valid = false;
    GLfloat blend_color[4] = {};
    bool blend_color_valid = false;
    bool polygon_offset = false;
    bool polygon_offset_valid = false;
    GLfloat poly_offset_factor = 0.0f, poly_offset_units = 0.0f;
    bool poly_offset_values_valid = false;
    GLuint element_array_buffer = 0;
    bool element_array_buffer_valid = false;
    struct TextureUnitCache {
      bool valid = false;
      GLenum target = 0;
      GLuint texture = 0;
      bool swizzle_valid = false;
      uint32_t swizzle = 0;
      bool sampler_valid = false;
      GLuint sampler = 0;
    };
    TextureUnitCache texture_units[kGuestTextureUnitCount];
    void Invalidate() { *this = GlStateCache{}; }
  } gl_state_;
  // Binding 0 - system constants, 1 - vertex float constants, 2 - pixel float
  // constants, 3 - bool and loop constants, 4 - fetch constants.
  SpirvShaderTranslator::SystemConstants system_constants_ = {};

  // Uniform value cache per linked program: uniform values live in the program
  // object, so an unchanged value does not need to be uploaded again when the
  // same program is used (even after switching to another program and back).
  // UI frames issue 400-500 draws with identical constant groups; skipping the
  // driver-side uniform updates cuts the per-draw state cost on the R36S.
  struct ProgramUniformCache {
    struct Stage {
      SpirvShaderTranslator::SystemConstants system = {};
      bool system_field_valid[kSystemConstantUniformCount] = {};
      uint32_t bool_constants[8] = {};
      bool bool_constants_valid = false;
      uint32_t loop_constants[32] = {};
      bool loop_constants_valid = false;
      uint32_t fetch_constants[48 * 4] = {};
      bool fetch_constants_valid = false;
      std::vector<float> float_constants;
      bool float_constants_valid = false;
    };
    Stage stages[2];
    std::unordered_map<int32_t, int32_t> int_uniforms;
    std::unordered_map<int32_t, std::vector<uint32_t>> memory_uniforms;
  };
  std::unordered_map<GLuint, ProgramUniformCache> program_uniform_cache_;
  bool uniform_cache_enabled_ = true;
};

}  // namespace rex::graphics::gles
