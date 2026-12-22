/**
 * @file        graphics/gles/settings.h
 * @brief       TOML/CVar-backed GLES backend configuration snapshot
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */

#pragma once

#include <cstdint>
#include <string>

namespace rex::graphics::gles {

// Snapshot of the [gles] TOML section / gles_* CVars, initialized once on
// first use after the config file has been loaded. Keeping a typed snapshot
// avoids string parsing in per-draw and per-texture hot paths.
struct GlesSettings {
  // Pipeline / memory features.
  bool force_ssbo = false;
  bool force_texture_memory = false;
  bool vertex_texture_fetch = false;
  bool relax_nan = true;

  // Render targets / textures / write-watch.
  int32_t render_downscale = 1;
  int32_t max_texture_size = 0;
  int32_t max_stacked_texture_mb = 0;
  int32_t write_watch_block_kb = 0;
  bool no_write_watch = false;
  bool log_write_watch = false;
  bool log_render_targets = false;
  bool no_gpu_resolve = false;
  // Resolve GPU-side targets at the render-downscale resolution instead of
  // expanding them back to the full logical guest resolution.
  bool downscale_resolves = true;
  bool log_resolves = false;
  bool green_rt = false;
  bool log_textures = false;
  std::string dump_textures;

  // Presentation pacing.
  double fps_cap = 0.0;
  bool adaptive_quality = false;
  double adaptive_frame_ms = 25.0;
  int32_t swap_interval = 1;

  // Logging / profiling.
  bool log_fps = false;
  bool log_frame_draws = false;
  bool log_draws = false;
  bool log_uniforms = false;
  bool log_bindings = false;
  bool log_draw_textures = false;
  bool log_vfetch_verts = false;
  bool profile_draws = false;
  bool gpu_profile = false;
  bool implicit_texture_lod = true;
  bool fetch_specialization = true;
  bool fetch_bias_zero = true;
  bool fetch_size_reciprocal = true;
  bool stats_overlay = false;
  bool check_gl_errors = false;
  bool disable_uniform_cache = false;
  bool no_draw_batching = false;
  bool link_selftest = false;

  // Draw / state / texture probe knobs.
  bool skip_2e37 = false;
  bool debug_interps = false;
  bool force_ps_output = false;
  bool debug_vs = false;
  bool debug_vs_ps = false;
  bool skip_stage_constants = false;
  bool skip_ps_constants = false;
  bool debug_texture = false;
  bool debug_texps = false;
  bool debug_quad = false;
  bool debug_bbox = false;
  bool debug_read = false;
  bool debug_swap_read = false;
  bool read_bottom = false;
  bool sample_quad = false;
  bool sample_guest = false;
  bool sample_sampler = false;
  bool sample_grad = false;
  bool sample_vs_sampler = false;
  std::string sample_vs_int_sampler;
  bool sample_no_fs_sampler = false;
  bool sample_guest_fs = false;
  bool guest_all = false;
  bool white_all = false;
  bool force_tex_unit0 = false;
  bool clear_before_draw = false;
  bool double_draw = false;
  bool force_indexed = false;
  bool force_state = false;
  bool zero_flags = false;
  bool only_white_unit0 = false;
  bool no_swizzle = false;
  bool no_sampler = false;
  int32_t vfetch_max_dwords = 0;
  int32_t memory_unit_override = -1;
  int32_t only_draw = -1;
  int32_t only_program = -1;
  bool skip_resolve = false;

  // Shader probes.
  std::string debug_interp;
  std::string debug_vfetch_fs;
  std::string vs_value;
  bool fs_value = false;
  std::string force_vs_interp;
  bool minimal_ps = false;
  bool no_discard = false;
  std::string dump_shaders;

  // Screenshots.
  std::string screenshot_dir;
  int32_t screenshot_interval = 60;

  // True when any debug/probe knob that disables draw batching is active.
  bool debug_knobs = false;
};

const GlesSettings& GetGlesSettings();

}  // namespace rex::graphics::gles
