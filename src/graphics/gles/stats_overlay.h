/**
 * @file        graphics/gles/stats_overlay.h
 * @brief       Opt-in GLES performance overlay ([gles] stats_overlay = true)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */
#pragma once

#include <cstdint>

namespace rex::graphics::gles {

// Per-frame GLES command-processor timings accumulated between two swaps.
struct GlesFrameTimings {
  double draw_seconds = 0.0;
  double uniform_seconds = 0.0;
  double texture_seconds = 0.0;
  double decode_seconds = 0.0;
  double upload_seconds = 0.0;
  double resolve_seconds = 0.0;
  double readback_seconds = 0.0;
  uint64_t draw_calls = 0;
  uint64_t texture_loads = 0;
  uint64_t texture_bytes = 0;
  uint64_t resolve_readback_calls = 0;
  uint64_t resolve_readback_bytes = 0;
};

// Feed one swapped frame (call once per IssueSwap before presenting). Updates
// the 500 ms rolling FPS/CPU/timing window used by the overlay.
void OnGlesStatsOverlaySwap(const GlesFrameTimings& timings, double frame_seconds);

// Draw the cached overlay panel into the default framebuffer. Must be called
// on the GL thread with the EGL/GLES context current, after the guest output
// has been blitted and before swapping. No-op unless [gles] stats_overlay is enabled.
void DrawGlesStatsOverlay(uint32_t drawable_width, uint32_t drawable_height);

// Release GL objects and state (called when the GL context is shut down).
void ShutdownGlesStatsOverlay();

}  // namespace rex::graphics::gles
