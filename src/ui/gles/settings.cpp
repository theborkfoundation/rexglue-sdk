/**
 * @file        ui/gles/settings.cpp
 * @brief       TOML/CVar-backed GLES backend configuration snapshot
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */

#include <rex/graphics/gles/settings.h>
#include <rex/cvar.h>

using rex::cvar::Lifecycle;

// All GLES runtime knobs live in the [gles] TOML section and map to gles_*
// CVars (e.g. [gles] max_texture_size -> gles_max_texture_size).

REXCVAR_DEFINE_BOOL(gles_force_ssbo, false, "GPU/GLES",
                    "Use the ES 3.1+ shared-memory SSBO mirror instead of vertex memory")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_force_texture_memory, false, "GPU/GLES",
                    "Force the vertex-memory texture/uniform path")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_vertex_texture_fetch, false, "GPU/GLES",
                    "Read vertex/index memory through integer textures in the vertex stage")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_relax_nan, true, "GPU/GLES",
                    "Relax NaN checks in translated GLSL shaders")
    .lifecycle(Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(gles_render_downscale, 1, "GPU/GLES",
                     "Internal EDRAM render resolution downscale (1, 2, 4, 8 or 16)")
    .range(1, 16)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_max_texture_size, 0, "GPU/GLES",
                     "Nearest-downsample decoded RGBA8 textures to this maximum axis (0 = off)")
    .range(0, 8192)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_max_stacked_texture_mb, 0, "GPU/GLES",
                     "Clamp eagerly uploaded stacked textures to this many MB (0 = off)")
    .range(0, 1024)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_write_watch_block_kb, 0, "GPU/GLES",
                     "Write-watch unwatch block size in KB (0 = built-in 256 KB)")
    .range(0, 4096)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_no_write_watch, false, "GPU/GLES",
                    "Disable GPU write-watch memory protection")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_write_watch, false, "GPU/GLES",
                    "Log write-watch fault addresses and expanded ranges")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_render_targets, false, "GPU/GLES",
                    "Log distinct render target formats")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_no_gpu_resolve, false, "GPU/GLES",
                    "Use the CPU resolve path instead of the GPU resolve path")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_downscale_resolves, true, "GPU/GLES",
                    "Resolve color GPU-side targets at the render-downscale resolution")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_resolves, false, "GPU/GLES",
                    "Log CPU resolve fallback shapes")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_green_rt, false, "GPU/GLES",
                    "Clear render targets to green for debugging")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_textures, false, "GPU/GLES",
                    "Log texture loads and formats")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_dump_textures, "", "GPU/GLES",
                      "Directory to dump decoded textures as PPM")
    .lifecycle(Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_DOUBLE(gles_fps_cap, 0.0, "GPU/GLES",
                      "Presentation frame pacing cap in Hz (0 = off)")
    .range(0.0, 240.0)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_adaptive_quality, false, "GPU/GLES",
                    "Lower the texture decode cap when frames miss the budget")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_DOUBLE(gles_adaptive_frame_ms, 25.0, "GPU/GLES",
                      "Frame budget in ms for adaptive quality")
    .range(1.0, 1000.0)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_swap_interval, 1, "GPU/GLES", "EGL swap interval")
    .range(-1, 1)
    .lifecycle(Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(gles_log_fps, false, "GPU/GLES",
                    "Log per-frame GLES timing breakdown")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_frame_draws, false, "GPU/GLES",
                    "Log per-frame draw summary")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_draws, false, "GPU/GLES", "Log individual draws")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_uniforms, false, "GPU/GLES", "Log uniform usage")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_bindings, false, "GPU/GLES", "Log program bindings")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_draw_textures, false, "GPU/GLES",
                    "Log textures used by each draw")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_log_vfetch_verts, false, "GPU/GLES",
                    "Log the first vertices of each vertex fetch")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_implicit_texture_lod, true, "GPU/GLES",
                    "Use implicit-LOD texture() sampling for computed-LOD fetches instead of "
                    "shader-computed gradients and textureGrad()")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_fetch_specialization, true, "GPU/GLES",
                    "Specialize texture fetch translations for all-unsigned/all-signed fetch "
                    "constants (one texture binding, no signedness switch)")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_fetch_bias_zero, true, "GPU/GLES",
                    "Specialize fetch constants with zero LOD/exponent bias to omit the bias "
                    "handling")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_fetch_size_reciprocal, true, "GPU/GLES",
                    "Use precomputed reciprocal texture sizes for normalized coordinate offsets")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_gpu_profile, false, "GPU/GLES",
                    "Synchronize after each draw and log per-program GPU time")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_profile_draws, false, "GPU/GLES",
                    "Profile per-draw state and submission costs")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_stats_overlay, false, "GPU/GLES",
                    "Show the on-screen GLES performance overlay")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_check_gl_errors, false, "GPU/GLES",
                    "Check for GL errors after browser/state operations")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_disable_uniform_cache, false, "GPU/GLES",
                    "Disable the per-program uniform cache")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_no_draw_batching, false, "GPU/GLES", "Disable draw batching")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_link_selftest, false, "GPU/GLES",
                    "Run GLES link self-tests at startup and on draw")
    .lifecycle(Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(gles_skip_2e37, false, "GPU/GLES",
                    "Skip the known-broken 2E37 fragment shader")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_interps, false, "GPU/GLES",
                    "Use the debug interpolator shader")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_force_ps_output, false, "GPU/GLES",
                    "Force a magenta fragment shader output")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_vs, false, "GPU/GLES", "Use the debug vertex shader")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_vs_ps, false, "GPU/GLES",
                    "Use the real pixel shader with the debug vertex shader")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_skip_stage_constants, false, "GPU/GLES",
                    "Skip vertex-stage constant uploads")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_skip_ps_constants, false, "GPU/GLES",
                    "Skip pixel-stage constant uploads")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_texture, false, "GPU/GLES",
                    "Bind a white texture to all samplers")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_texps, false, "GPU/GLES",
                    "Sample the white texture in the debug pixel shader")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_quad, false, "GPU/GLES", "Draw the debug fullscreen quad")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_bbox, false, "GPU/GLES",
                    "Log render target non-zero bbox/checksum after draws")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_read, false, "GPU/GLES",
                    "Read back and log the render target after each draw")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_debug_swap_read, false, "GPU/GLES",
                    "Read back and log the presented frame")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_read_bottom, false, "GPU/GLES",
                    "Read the bottom instead of the top of the render target")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_quad, false, "GPU/GLES",
                    "Draw the texture sampling probe quad")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_guest, false, "GPU/GLES",
                    "Sample the guest texture in the probe quad")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_sampler, false, "GPU/GLES",
                    "Use the guest sampler in the probe quad")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_grad, false, "GPU/GLES",
                    "Use textureGrad in the probe quad")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_vs_sampler, false, "GPU/GLES",
                    "Sample a 2D array texture in the vertex stage probe")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_sample_vs_int_sampler, "", "GPU/GLES",
                      "Sample an integer texture in the vertex stage probe (mode string)")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_no_fs_sampler, false, "GPU/GLES",
                    "Use a fragment shader without samplers in the probe quad")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_sample_guest_fs, false, "GPU/GLES",
                    "Bind guest sampler uniforms in the probe")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_guest_all, false, "GPU/GLES",
                    "Force guest texture sampling for all samplers")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_white_all, false, "GPU/GLES", "Force white textures for all samplers")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_force_tex_unit0, false, "GPU/GLES",
                    "Force all samplers to texture unit 0")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_clear_before_draw, false, "GPU/GLES",
                    "Clear the render target before each draw")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_double_draw, false, "GPU/GLES", "Draw each draw twice for debugging")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_force_indexed, false, "GPU/GLES", "Force indexed draws")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_force_state, false, "GPU/GLES", "Force full GL state application")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_zero_flags, false, "GPU/GLES", "Zero the system constant flags")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_only_white_unit0, false, "GPU/GLES",
                    "Only bind a white texture on unit 0")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_no_swizzle, false, "GPU/GLES", "Disable texture swizzle")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_no_sampler, false, "GPU/GLES", "Do not bind guest samplers")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_vfetch_max_dwords, 0, "GPU/GLES",
                     "Limit uploaded vertex-buffer dwords (0 = no limit)")
    .range(0, 1000000)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_memory_unit_override, -1, "GPU/GLES",
                     "Override the base unit for vertex-memory textures (-1 = auto)")
    .range(-1, 64)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_only_draw, -1, "GPU/GLES",
                     "Render only this draw index of each frame (-1 = all)")
    .range(-1, 1000000)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_only_program, -1, "GPU/GLES",
                     "Render only this GL program id (-1 = all)")
    .range(-1, 1000000)
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_skip_resolve, false, "GPU/GLES", "Skip EDRAM resolve")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_debug_interp, "", "GPU/GLES",
                      "Interpolator mode for the minimal/debug pixel shader probe")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_debug_vfetch_fs, "", "GPU/GLES",
                      "Fragment-stage vertex-memory texture probe mode")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_vs_value, "", "GPU/GLES", "Vertex-stage value probe mode")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_fs_value, false, "GPU/GLES", "Fragment-stage value probe")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_force_vs_interp, "", "GPU/GLES",
                      "Force vertex shader interpolator probe mode")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_minimal_ps, false, "GPU/GLES",
                    "Replace the pixel shader with a minimal probe shader")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(gles_no_discard, false, "GPU/GLES",
                    "Strip discard from translated fragment shaders")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_dump_shaders, "", "GPU/GLES",
                      "Directory to dump translated GLSL shaders")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_STRING(gles_screenshot_dir, "", "GPU/GLES",
                      "Directory for headless BMP screenshots")
    .lifecycle(Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(gles_screenshot_interval, 60, "GPU/GLES",
                     "Screenshot interval in presented frames")
    .range(1, 1000000)
    .lifecycle(Lifecycle::kRequiresRestart);

namespace rex::graphics::gles {

const GlesSettings& GetGlesSettings() {
  static const GlesSettings settings = [] {
    GlesSettings s;
    s.force_ssbo = REXCVAR_GET(gles_force_ssbo);
    s.force_texture_memory = REXCVAR_GET(gles_force_texture_memory);
    s.vertex_texture_fetch = REXCVAR_GET(gles_vertex_texture_fetch);
    s.relax_nan = REXCVAR_GET(gles_relax_nan);

    s.render_downscale = REXCVAR_GET(gles_render_downscale);
    s.max_texture_size = REXCVAR_GET(gles_max_texture_size);
    s.max_stacked_texture_mb = REXCVAR_GET(gles_max_stacked_texture_mb);
    s.write_watch_block_kb = REXCVAR_GET(gles_write_watch_block_kb);
    s.no_write_watch = REXCVAR_GET(gles_no_write_watch);
    s.log_write_watch = REXCVAR_GET(gles_log_write_watch);
    s.log_render_targets = REXCVAR_GET(gles_log_render_targets);
    s.no_gpu_resolve = REXCVAR_GET(gles_no_gpu_resolve);
    s.downscale_resolves = REXCVAR_GET(gles_downscale_resolves);
    s.log_resolves = REXCVAR_GET(gles_log_resolves);
    s.green_rt = REXCVAR_GET(gles_green_rt);
    s.log_textures = REXCVAR_GET(gles_log_textures);
    s.dump_textures = REXCVAR_GET(gles_dump_textures);

    s.fps_cap = REXCVAR_GET(gles_fps_cap);
    s.adaptive_quality = REXCVAR_GET(gles_adaptive_quality);
    s.adaptive_frame_ms = REXCVAR_GET(gles_adaptive_frame_ms);
    s.swap_interval = REXCVAR_GET(gles_swap_interval);

    s.log_fps = REXCVAR_GET(gles_log_fps);
    s.log_frame_draws = REXCVAR_GET(gles_log_frame_draws);
    s.log_draws = REXCVAR_GET(gles_log_draws);
    s.log_uniforms = REXCVAR_GET(gles_log_uniforms);
    s.log_bindings = REXCVAR_GET(gles_log_bindings);
    s.log_draw_textures = REXCVAR_GET(gles_log_draw_textures);
    s.log_vfetch_verts = REXCVAR_GET(gles_log_vfetch_verts);
    s.profile_draws = REXCVAR_GET(gles_profile_draws);
    s.gpu_profile = REXCVAR_GET(gles_gpu_profile);
    s.implicit_texture_lod = REXCVAR_GET(gles_implicit_texture_lod);
    s.fetch_specialization = REXCVAR_GET(gles_fetch_specialization);
    s.fetch_bias_zero = REXCVAR_GET(gles_fetch_bias_zero);
    s.fetch_size_reciprocal = REXCVAR_GET(gles_fetch_size_reciprocal);
    s.stats_overlay = REXCVAR_GET(gles_stats_overlay);
    s.check_gl_errors = REXCVAR_GET(gles_check_gl_errors);
    s.disable_uniform_cache = REXCVAR_GET(gles_disable_uniform_cache);
    s.no_draw_batching = REXCVAR_GET(gles_no_draw_batching);
    s.link_selftest = REXCVAR_GET(gles_link_selftest);

    s.skip_2e37 = REXCVAR_GET(gles_skip_2e37);
    s.debug_interps = REXCVAR_GET(gles_debug_interps);
    s.force_ps_output = REXCVAR_GET(gles_force_ps_output);
    s.debug_vs = REXCVAR_GET(gles_debug_vs);
    s.debug_vs_ps = REXCVAR_GET(gles_debug_vs_ps);
    s.skip_stage_constants = REXCVAR_GET(gles_skip_stage_constants);
    s.skip_ps_constants = REXCVAR_GET(gles_skip_ps_constants);
    s.debug_texture = REXCVAR_GET(gles_debug_texture);
    s.debug_texps = REXCVAR_GET(gles_debug_texps);
    s.debug_quad = REXCVAR_GET(gles_debug_quad);
    s.debug_bbox = REXCVAR_GET(gles_debug_bbox);
    s.debug_read = REXCVAR_GET(gles_debug_read);
    s.debug_swap_read = REXCVAR_GET(gles_debug_swap_read);
    s.read_bottom = REXCVAR_GET(gles_read_bottom);
    s.sample_quad = REXCVAR_GET(gles_sample_quad);
    s.sample_guest = REXCVAR_GET(gles_sample_guest);
    s.sample_sampler = REXCVAR_GET(gles_sample_sampler);
    s.sample_grad = REXCVAR_GET(gles_sample_grad);
    s.sample_vs_sampler = REXCVAR_GET(gles_sample_vs_sampler);
    s.sample_vs_int_sampler = REXCVAR_GET(gles_sample_vs_int_sampler);
    s.sample_no_fs_sampler = REXCVAR_GET(gles_sample_no_fs_sampler);
    s.sample_guest_fs = REXCVAR_GET(gles_sample_guest_fs);
    s.guest_all = REXCVAR_GET(gles_guest_all);
    s.white_all = REXCVAR_GET(gles_white_all);
    s.force_tex_unit0 = REXCVAR_GET(gles_force_tex_unit0);
    s.clear_before_draw = REXCVAR_GET(gles_clear_before_draw);
    s.double_draw = REXCVAR_GET(gles_double_draw);
    s.force_indexed = REXCVAR_GET(gles_force_indexed);
    s.force_state = REXCVAR_GET(gles_force_state);
    s.zero_flags = REXCVAR_GET(gles_zero_flags);
    s.only_white_unit0 = REXCVAR_GET(gles_only_white_unit0);
    s.no_swizzle = REXCVAR_GET(gles_no_swizzle);
    s.no_sampler = REXCVAR_GET(gles_no_sampler);
    s.vfetch_max_dwords = REXCVAR_GET(gles_vfetch_max_dwords);
    s.memory_unit_override = REXCVAR_GET(gles_memory_unit_override);
    s.only_draw = REXCVAR_GET(gles_only_draw);
    s.only_program = REXCVAR_GET(gles_only_program);
    s.skip_resolve = REXCVAR_GET(gles_skip_resolve);

    s.debug_interp = REXCVAR_GET(gles_debug_interp);
    s.debug_vfetch_fs = REXCVAR_GET(gles_debug_vfetch_fs);
    s.vs_value = REXCVAR_GET(gles_vs_value);
    s.fs_value = REXCVAR_GET(gles_fs_value);
    s.force_vs_interp = REXCVAR_GET(gles_force_vs_interp);
    s.minimal_ps = REXCVAR_GET(gles_minimal_ps);
    s.no_discard = REXCVAR_GET(gles_no_discard);
    s.dump_shaders = REXCVAR_GET(gles_dump_shaders);
    s.screenshot_dir = REXCVAR_GET(gles_screenshot_dir);
    s.screenshot_interval = REXCVAR_GET(gles_screenshot_interval);

    s.debug_knobs =
        s.debug_quad || s.debug_texture || s.debug_texps || s.debug_bbox || s.debug_read ||
        s.debug_swap_read || s.debug_vs || s.debug_vs_ps || s.debug_interps ||
        s.force_ps_output || s.force_tex_unit0 || s.sample_quad || s.sample_guest ||
        s.sample_sampler || s.sample_grad || s.sample_vs_sampler ||
        !s.sample_vs_int_sampler.empty() || s.sample_guest_fs || s.guest_all ||
        s.white_all || s.double_draw || s.log_bindings || s.only_white_unit0 ||
        s.only_draw >= 0 || s.only_program >= 0 || s.force_indexed ||
        s.clear_before_draw || s.log_uniforms || s.log_draws || s.skip_2e37;
    return s;
  }();
  return settings;
}

}  // namespace rex::graphics::gles
