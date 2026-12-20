/**
 * @file        graphics/gles/stats_overlay.cpp
 * @brief       Opt-in GLES performance overlay (GLES_STATS_OVERLAY=1)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the root for more details.
 */

// Adapted from the Worms World Party port's host stats overlay: an opt-in
// top-left PERFORMANCE panel with an embedded JetBrains Mono font (SIL OFL
// 1.1), a 500 ms averaging window, process CPU%, RSS, and CPU/GPU names.
// This variant renders directly through GLES (a cached glyph-atlas vertex
// batch in one draw call) and adds the Xenos GLES frame-timing breakdown.

#include "stats_overlay.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#if defined(__linux__)
#include <sys/types.h>
#include <unistd.h>
#endif

#include <rex/graphics/gles/gl.h>
#include <rex/graphics/gles/shader.h>
#include <rex/logging.h>

#include "overlay_font_atlas.h"

namespace rex::graphics::gles {

namespace {

namespace font = overlay_font;

constexpr uint64_t kRefreshNs = 500'000'000ULL;

struct Color {
  float r, g, b, a;
};

constexpr Color Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  return {float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f, float(a) / 255.0f};
}

// Borrowed from wwp overlay.c so the panel reads the same across the ports.
constexpr Color kMuted = Rgba(145, 160, 178, 255);
constexpr Color kBright = Rgba(246, 249, 253, 255);
constexpr Color kNameCol = Rgba(225, 233, 242, 255);
constexpr Color kPanelBg = Rgba(14, 18, 24, 212);
constexpr Color kPanelShadow = Rgba(0, 0, 0, 80);
constexpr Color kAccentBar = Rgba(70, 170, 255, 240);
constexpr Color kBorder = Rgba(255, 255, 255, 36);
constexpr Color kDivider = Rgba(255, 255, 255, 28);

struct Vertex {
  float x, y;
  float u, v;
  float r, g, b, a;
};

struct DisplayMetrics {
  double fps = 0;
  double frame_ms = 0;
  double cpu_pct = 0;
  double draw_ms = 0;
  double draw_calls = 0;
  double uniform_ms = 0;
  double texture_ms = 0;
  double decode_ms = 0;
  double upload_ms = 0;
  double state_ms = 0;
  double resolve_ms = 0;
  double readback_ms = 0;
  double other_ms = 0;
  double texture_loads = 0;
  double readback_kb = 0;
  char mem[32] = "n/a";
};

bool g_enabled = false;
bool g_enabled_checked = false;
bool g_initialized = false;
bool g_gpu_detected = false;
bool g_panel_dirty = true;
bool g_failed = false;
bool g_resources_initialized = false;

uint64_t g_last_refresh_ns = 0;
uint64_t g_prev_cpu_ns = 0;
uint64_t g_prev_cpu_wall_ns = 0;
uint32_t g_window_frames = 0;

double g_sum_draw = 0.0;
double g_sum_uniform = 0.0;
double g_sum_texture = 0.0;
double g_sum_decode = 0.0;
double g_sum_upload = 0.0;
double g_sum_resolve = 0.0;
double g_sum_readback = 0.0;
double g_sum_frame_seconds = 0.0;
uint64_t g_sum_draw_calls = 0;
uint64_t g_sum_texture_loads = 0;
uint64_t g_sum_resolve_bytes = 0;

DisplayMetrics g_metrics;
std::string g_cpu_name = "Unknown CPU";
std::string g_gpu_name = "Unknown GPU";

GLuint g_program = 0;
GLuint g_vao = 0;
GLuint g_vbo = 0;
GLuint g_texture = 0;
GLint g_u_viewport = -1;
GLint g_u_tex = -1;
std::vector<Vertex> g_vertices;
bool g_vbo_dirty = true;

constexpr char kOverlayVertexShader[] = R"(#version 300 es
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
uniform vec2 u_viewport;
out vec2 v_uv;
out vec4 v_color;
void main() {
  vec2 ndc = vec2(a_pos.x / u_viewport.x * 2.0 - 1.0,
                  1.0 - a_pos.y / u_viewport.y * 2.0);
  gl_Position = vec4(ndc, 0.0, 1.0);
  v_uv = a_uv;
  v_color = a_color;
}
)";

constexpr char kOverlayFragmentShader[] = R"(#version 300 es
precision mediump float;
uniform sampler2D u_tex;
in vec2 v_uv;
in vec4 v_color;
out vec4 o;
void main() {
  float coverage = texture(u_tex, v_uv).r;
  o = vec4(v_color.rgb, v_color.a * coverage);
}
)";

bool OverlayEnabled() {
  if (!g_enabled_checked) {
    g_enabled_checked = true;
    const char* env = std::getenv("GLES_STATS_OVERLAY");
    g_enabled = env && *env && std::strcmp(env, "0") != 0;
    if (g_enabled) {
      REXGPU_INFO("GLES: stats overlay enabled (GLES_STATS_OVERLAY={})", env);
    }
  }
  return g_enabled;
}

uint64_t NowNs() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

uint64_t ProcessCpuNs() {
#if defined(__linux__) || defined(__APPLE__)
  struct timespec ts;
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
    return 0;
  }
  return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
#else
  return uint64_t(std::clock()) * (1000000000ULL / CLOCKS_PER_SEC);
#endif
}

// ---- Hardware and memory information (borrowed from wwp overlay.c) -------

size_t ReadFileBytes(const char* path, char* buf, size_t cap) {
  if (!cap) {
    return 0;
  }
  FILE* f = std::fopen(path, "rb");
  if (!f) {
    return 0;
  }
  const size_t n = std::fread(buf, 1, cap - 1, f);
  std::fclose(f);
  buf[n] = '\0';
  return n;
}

char AsciiLower(char c) {
  return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

void StripToken(std::string& s, const char* token) {
  const size_t tl = std::strlen(token);
  if (!tl) {
    return;
  }
  std::string lower;
  lower.reserve(s.size());
  for (char c : s) {
    lower.push_back(AsciiLower(c));
  }
  std::string lower_token;
  for (size_t i = 0; i < tl; ++i) {
    lower_token.push_back(AsciiLower(token[i]));
  }
  for (;;) {
    const size_t pos = lower.find(lower_token);
    if (pos == std::string::npos) {
      break;
    }
    s.erase(pos, tl);
    lower.erase(pos, tl);
  }
}

void CleanHwName(std::string& s) {
  StripToken(s, "(R)");
  StripToken(s, "(TM)");
  std::string out;
  out.reserve(s.size());
  bool pending_space = false;
  for (char c : s) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      pending_space = !out.empty();
    } else {
      if (pending_space) {
        out.push_back(' ');
        pending_space = false;
      }
      out.push_back(c);
    }
  }
  s = std::move(out);
}

const char* ArmCoreName(const std::string& part) {
  static const struct {
    const char* id;
    const char* name;
  } kCores[] = {
      {"0xd03", "Cortex-A53"}, {"0xd04", "Cortex-A35"}, {"0xd05", "Cortex-A55"},
      {"0xd06", "Cortex-A65"}, {"0xd07", "Cortex-A57"}, {"0xd08", "Cortex-A72"},
      {"0xd09", "Cortex-A73"}, {"0xd0a", "Cortex-A75"}, {"0xd0b", "Cortex-A76"},
      {"0xd40", "Cortex-A76"}, {"0xd41", "Cortex-A78"}, {"0xd44", "Cortex-X1"},
      {"0xd46", "Cortex-A510"}, {"0xd47", "Cortex-A710"},
  };
  for (const auto& core : kCores) {
    if (part == core.id) {
      return core.name;
    }
  }
  return nullptr;
}

const char* SocName(const std::string& compat) {
  static const struct {
    const char* needle;
    const char* name;
  } kSocs[] = {
      {"allwinner,sun50i-h616", "Allwinner H616"},
      {"allwinner,sun50i-h6", "Allwinner H6"},
      {"allwinner,sun50i-a64", "Allwinner A64"},
      {"allwinner,sun8i-h3", "Allwinner H3"},
      {"raspberrypi,4-model-b", "Raspberry Pi 4"},
      {"raspberrypi,5-model-b", "Raspberry Pi 5"},
      {"rockchip,rk3326", "Rockchip RK3326"},
      {"rockchip,rk3399", "Rockchip RK3399"},
      {"rockchip,rk3588", "Rockchip RK3588"},
      {"amlogic,meson-g12b", "Amlogic G12B"},
      {"fsl,imx8mq", "NXP i.MX8M"},
  };
  for (const auto& soc : kSocs) {
    if (compat.find(soc.needle) != std::string::npos) {
      return soc.name;
    }
  }
  return nullptr;
}

void DetectCpuName() {
  std::string model, hardware, processor, part;
  int cores = 0;
#if defined(__linux__)
  FILE* f = std::fopen("/proc/cpuinfo", "r");
  if (f) {
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
      char* colon = std::strchr(line, ':');
      if (!colon) {
        continue;
      }
      *colon++ = '\0';
      std::string key(line);
      std::string value(colon);
      CleanHwName(key);
      CleanHwName(value);
      if (key == "model name" && model.empty()) {
        model = value;
      } else if (key == "Hardware" && hardware.empty()) {
        hardware = value;
      } else if (key == "Processor" && processor.empty()) {
        processor = value;
      } else if (key == "CPU part" && part.empty()) {
        part = value;
      } else if (key == "processor") {
        ++cores;
      }
    }
    std::fclose(f);
  }
  if (!model.empty()) {
    CleanHwName(model);
    g_cpu_name = model;
    return;
  }
  char compat[1024] = {};
  const size_t cn = ReadFileBytes("/proc/device-tree/compatible", compat, sizeof(compat));
  for (size_t i = 0; i < cn; ++i) {
    if (compat[i] == '\0') {
      compat[i] = ' ';
    }
  }
  std::string compat_str(compat, cn);
  const char* soc = SocName(compat_str);
  const char* core = ArmCoreName(part);
  char buf[256];
  if (soc || core) {
    if (soc && core && cores > 0) {
      std::snprintf(buf, sizeof(buf), "%s (%dx %s)", soc, cores, core);
    } else if (soc && core) {
      std::snprintf(buf, sizeof(buf), "%s (%s)", soc, core);
    } else if (soc) {
      std::snprintf(buf, sizeof(buf), "%s", soc);
    } else if (cores > 0) {
      std::snprintf(buf, sizeof(buf), "%dx %s", cores, core);
    } else {
      std::snprintf(buf, sizeof(buf), "%s", core);
    }
    g_cpu_name = buf;
    return;
  }
  if (!hardware.empty()) {
    CleanHwName(hardware);
    g_cpu_name = hardware;
    return;
  }
  if (!processor.empty()) {
    CleanHwName(processor);
    g_cpu_name = processor;
    return;
  }
#elif defined(__APPLE__)
  g_cpu_name = "Apple Silicon";
  return;
#endif
  g_cpu_name = "Unknown CPU";
}

int GpuDriverRank(const char* driver) {
  static const char* const kRanked[] = {
      "panfrost", "i915", "xe", "amdgpu", "radeon", "nouveau", "nvidia",
      "msm", "v3d", "vc4", "lima", "etnaviv", "virtio_gpu", "vmwgfx", "bochs-drm",
  };
  for (size_t i = 0; i < std::size(kRanked); ++i) {
    if (std::strcmp(driver, kRanked[i]) == 0) {
      return 100 - int(i);
    }
  }
  return 1;
}

void DetectGpuFallback() {
  std::string driver, compat;
#if defined(__linux__)
  int best = 0;
  for (int i = 0; i < 8; ++i) {
    char path[128], buf[1024];
    std::snprintf(path, sizeof(path), "/sys/class/drm/card%d/device/uevent", i);
    if (!ReadFileBytes(path, buf, sizeof(buf))) {
      continue;
    }
    char* p = std::strstr(buf, "DRIVER=");
    if (!p) {
      continue;
    }
    p += 7;
    if (char* e = std::strpbrk(p, "\r\n")) {
      *e = '\0';
    }
    const int rank = GpuDriverRank(p);
    if (rank > best) {
      best = rank;
      driver = p;
      char* c = std::strstr(buf, "OF_COMPATIBLE_0=");
      if (c) {
        c += 16;
        if (char* e = std::strpbrk(c, "\r\n")) {
          *e = '\0';
        }
        compat = c;
      } else {
        compat.clear();
      }
    }
  }
  if (compat.empty()) {
    char buf[1024] = {};
    const size_t n = ReadFileBytes("/proc/device-tree/compatible", buf, sizeof(buf));
    for (size_t i = 0; i < n; ++i) {
      if (buf[i] == '\0') {
        buf[i] = ' ';
      }
    }
    compat.assign(buf, n);
  }
#endif
  char buf[256];
  if (compat.find("allwinner,sun50i-h616-mali") != std::string::npos) {
    std::snprintf(buf, sizeof(buf), "Mali-G31 (Panfrost)");
  } else if (compat.find("arm,mali-bifrost") != std::string::npos) {
    std::snprintf(buf, sizeof(buf), "Mali Bifrost (Panfrost)");
  } else if (compat.find("arm,mali-valhall") != std::string::npos) {
    std::snprintf(buf, sizeof(buf), "Mali Valhall");
  } else if (compat.find("arm,mali-utgard") != std::string::npos) {
    std::snprintf(buf, sizeof(buf), "Mali Utgard");
  } else if (driver == "panfrost") {
    std::snprintf(buf, sizeof(buf), "Mali GPU (Panfrost)");
  } else if (driver == "i915" || driver == "xe") {
    std::snprintf(buf, sizeof(buf), "Intel Graphics (%s)", driver.c_str());
  } else if (driver == "amdgpu" || driver == "radeon") {
    std::snprintf(buf, sizeof(buf), "AMD GPU (%s)", driver.c_str());
  } else if (driver == "nouveau" || driver == "nvidia") {
    std::snprintf(buf, sizeof(buf), "NVIDIA GPU (%s)", driver.c_str());
  } else if (!driver.empty()) {
    std::snprintf(buf, sizeof(buf), "%s", driver.c_str());
  } else {
    std::snprintf(buf, sizeof(buf), "Unknown GPU");
  }
  g_gpu_name = buf;
}

void DetectGpuName() {
  const GLubyte* renderer = GetFunctions().GetString(GL_RENDERER);
  if (renderer && *renderer) {
    std::string name(reinterpret_cast<const char*>(renderer));
    CleanHwName(name);
    if (!name.empty()) {
      g_gpu_name = std::move(name);
      return;
    }
  }
  DetectGpuFallback();
}

void FormatMemory(char* out, size_t cap) {
#if defined(__linux__)
  unsigned long size = 0, resident = 0;
  FILE* f = std::fopen("/proc/self/statm", "r");
  if (f) {
    if (std::fscanf(f, "%lu %lu", &size, &resident) != 2) {
      resident = 0;
    }
    std::fclose(f);
  }
  long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0) {
    page_size = 4096;
  }
  const double mb =
      static_cast<double>(static_cast<unsigned long long>(resident) *
                          static_cast<unsigned long long>(page_size)) /
      (1024.0 * 1024.0);
  if (mb >= 1024.0) {
    std::snprintf(out, cap, "%.2f GB", mb / 1024.0);
  } else {
    std::snprintf(out, cap, "%.0f MB", mb);
  }
#else
  (void)out;
  (void)cap;
  std::snprintf(out, cap, "n/a");
#endif
}

// ---- Text and quad batching ----------------------------------------------

float TextWidth(int face, const char* text) {
  const font::Face& f = font::kFaces[face];
  float width = 0.0f;
  for (const char* p = text; *p; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (c < 32 || c > 126) {
      continue;
    }
    width += float(f.glyphs[c - 32].advance);
  }
  return width;
}

std::string FitText(int face, const std::string& src, float max_width) {
  std::string out = src;
  if (TextWidth(face, out.c_str()) <= max_width) {
    return out;
  }
  while (!out.empty() && TextWidth(face, (out + "...").c_str()) > max_width) {
    out.pop_back();
  }
  out += "...";
  return out;
}

void AddQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
             Color color) {
  const Vertex v0x{x0, y0, u0, v0, color.r, color.g, color.b, color.a};
  const Vertex v1x{x1, y0, u1, v0, color.r, color.g, color.b, color.a};
  const Vertex v0y{x0, y1, u0, v1, color.r, color.g, color.b, color.a};
  const Vertex v1y{x1, y1, u1, v1, color.r, color.g, color.b, color.a};
  g_vertices.insert(g_vertices.end(), {v0x, v1x, v0y, v0y, v1x, v1y});
}

void AddRect(float x, float y, float w, float h, Color color) {
  if (w <= 0.0f || h <= 0.0f) {
    return;
  }
  const float u = (float(font::kWhiteU) + 0.5f) / float(font::kAtlasWidth);
  const float v = (float(font::kWhiteV) + 0.5f) / float(font::kAtlasHeight);
  AddQuad(x, y, x + w, y + h, u, v, u, v, color);
}

void AddText(int face, const char* text, Color color, float x, float y, bool right_align = false) {
  if (right_align) {
    x -= TextWidth(face, text);
  }
  const font::Face& f = font::kFaces[face];
  float pen = x;
  for (const char* p = text; *p; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (c < 32 || c > 126) {
      continue;
    }
    const font::Glyph& g = f.glyphs[c - 32];
    if (g.w > 0 && g.h > 0) {
      const float gx = std::round(pen + float(g.left));
      const float gy = std::round(y + float(f.ascent) - float(g.top));
      const float u0 = float(g.x) / float(font::kAtlasWidth);
      const float v0 = float(g.y) / float(font::kAtlasHeight);
      const float u1 = float(g.x + g.w) / float(font::kAtlasWidth);
      const float v1 = float(g.y + g.h) / float(font::kAtlasHeight);
      AddQuad(gx, gy, gx + float(g.w), gy + float(g.h), u0, v0, u1, v1, color);
    }
    pen += float(g.advance);
  }
}

void RebuildPanel() {
  g_vertices.clear();

  const int pad = 5;
  const int h_label = font::kFaces[0].line_height;
  const int h_body = font::kFaces[1].line_height;
  const int h_val = font::kFaces[2].line_height;
  const int h_row = std::max(h_val, h_body);
  const int h_hw_label = font::kFaces[3].line_height;
  const int h_hw_body = font::kFaces[4].line_height;
  const int h_hw_row = std::max(h_hw_label, h_hw_body);
  const int label_col = int(std::ceil(TextWidth(0, "RESOLVE"))) + 5;
  const int hw_label_col = int(std::ceil(TextWidth(3, "CPU NAME"))) + 4;

  const float hw_w = std::max(TextWidth(4, g_cpu_name.c_str()), TextWidth(4, g_gpu_name.c_str()));
  const int need_w = int(std::ceil(float(pad + hw_label_col) + hw_w + float(pad)));
  const int panel_w = std::clamp(need_w, 220, 340);
  const int panel_x = 8;
  const int panel_y = 8;

  int y = panel_y + pad;

  int rows[8];
  rows[0] = y;
  y += h_row + 1;
  rows[1] = y;
  y += h_row + 3;
  const int div1_y = y;
  y += 3;
  for (int i = 0; i < 6; ++i) {
    rows[2 + i] = y;
    y += (i == 5) ? (h_row + 3) : (h_row + 1);
  }
  const int div2_y = y;
  y += 3;
  const int cpu_y = y;
  y += h_hw_row + 1;
  const int gpu_y = y;
  y += h_hw_row;
  const int panel_h = (y - panel_y) + pad;

  // Background, accent bar, border and section dividers.
  AddRect(float(panel_x + 1), float(panel_y + 1), float(panel_w), float(panel_h), kPanelShadow);
  AddRect(float(panel_x), float(panel_y), float(panel_w), float(panel_h), kPanelBg);
  AddRect(float(panel_x), float(panel_y), 2.0f, float(panel_h), kAccentBar);
  AddRect(float(panel_x), float(panel_y), float(panel_w), 1.0f, kBorder);
  AddRect(float(panel_x), float(panel_y + panel_h - 1), float(panel_w), 1.0f, kBorder);
  AddRect(float(panel_x), float(panel_y), 1.0f, float(panel_h), kBorder);
  AddRect(float(panel_x + panel_w - 1), float(panel_y), 1.0f, float(panel_h), kBorder);
  AddRect(float(panel_x + 6), float(div1_y), float(panel_w - 12), 1.0f, kDivider);
  AddRect(float(panel_x + 6), float(div2_y), float(panel_w - 12), 1.0f, kDivider);

  const int x0 = panel_x + pad;
  const int xr = panel_x + panel_w - pad;
  const int xcol = panel_x + panel_w / 2;
  const int x_left_value = x0 + label_col;

  auto add_row = [&](int row_y, const char* left_label, const char* left_value,
                     const char* right_label, const char* right_value) {
    AddText(0, left_label, kMuted, float(x0), float(row_y + (h_row - h_label) / 2));
    AddText(2, left_value, kBright, float(x_left_value),
            float(row_y + (h_row - h_val) / 2));
    AddText(0, right_label, kMuted, float(xcol), float(row_y + (h_row - h_label) / 2));
    AddText(2, right_value, kBright, float(xr), float(row_y + (h_row - h_val) / 2),
            /*right_align=*/true);
  };

  char fps_s[32], cpu_s[32], frame_s[32], draw_s[32], calls_s[32], tex_s[32], loads_s[32];
  char dec_s[32], upld_s[32], resolve_s[32], readbk_s[32], unif_s[32], state_s[32], other_s[32],
      rbuf_s[32];
  std::snprintf(fps_s, sizeof(fps_s), "%.1f", g_metrics.fps);
  std::snprintf(cpu_s, sizeof(cpu_s), "%.0f%%", g_metrics.cpu_pct);
  std::snprintf(frame_s, sizeof(frame_s), "%.1f ms", g_metrics.frame_ms);
  std::snprintf(draw_s, sizeof(draw_s), "%.1f ms", g_metrics.draw_ms);
  std::snprintf(calls_s, sizeof(calls_s), "%.1f", g_metrics.draw_calls);
  std::snprintf(tex_s, sizeof(tex_s), "%.1f ms", g_metrics.texture_ms);
  std::snprintf(loads_s, sizeof(loads_s), "%.1f", g_metrics.texture_loads);
  std::snprintf(dec_s, sizeof(dec_s), "%.1f ms", g_metrics.decode_ms);
  std::snprintf(upld_s, sizeof(upld_s), "%.1f ms", g_metrics.upload_ms);
  std::snprintf(resolve_s, sizeof(resolve_s), "%.1f ms", g_metrics.resolve_ms);
  std::snprintf(readbk_s, sizeof(readbk_s), "%.1f ms", g_metrics.readback_ms);
  std::snprintf(unif_s, sizeof(unif_s), "%.1f ms", g_metrics.uniform_ms);
  std::snprintf(state_s, sizeof(state_s), "%.1f ms", g_metrics.state_ms);
  std::snprintf(other_s, sizeof(other_s), "%.1f ms", g_metrics.other_ms);
  std::snprintf(rbuf_s, sizeof(rbuf_s), "%.0f KB", g_metrics.readback_kb);

  add_row(rows[0], "FPS", fps_s, "CPU", cpu_s);
  add_row(rows[1], "FRAME", frame_s, "MEM", g_metrics.mem);
  add_row(rows[2], "DRAW", draw_s, "CALLS", calls_s);
  add_row(rows[3], "TEX", tex_s, "LOADS", loads_s);
  add_row(rows[4], "DEC", dec_s, "UPLD", upld_s);
  add_row(rows[5], "RESOLVE", resolve_s, "READBK", readbk_s);
  add_row(rows[6], "UNIF", unif_s, "STATE", state_s);
  add_row(rows[7], "OTHER", other_s, "RBUF", rbuf_s);

  const float hw_max_w = float(xr - (x0 + hw_label_col));
  const std::string cpu_fit = FitText(4, g_cpu_name, hw_max_w);
  const std::string gpu_fit = FitText(4, g_gpu_name, hw_max_w);
  AddText(3, "CPU NAME", kMuted, float(x0), float(cpu_y + (h_hw_row - h_hw_label) / 2));
  AddText(4, cpu_fit.c_str(), kNameCol, float(x0 + hw_label_col),
          float(cpu_y + (h_hw_row - h_hw_body) / 2));
  AddText(3, "GPU NAME", kMuted, float(x0), float(gpu_y + (h_hw_row - h_hw_label) / 2));
  AddText(4, gpu_fit.c_str(), kNameCol, float(x0 + hw_label_col),
          float(gpu_y + (h_hw_row - h_hw_body) / 2));

  g_vbo_dirty = true;
}

void ResetWindow(uint64_t now) {
  g_last_refresh_ns = now;
  g_prev_cpu_wall_ns = now;
  g_prev_cpu_ns = ProcessCpuNs();
  g_window_frames = 0;
  g_sum_draw = g_sum_uniform = g_sum_texture = g_sum_decode = g_sum_upload = 0.0;
  g_sum_resolve = g_sum_readback = g_sum_frame_seconds = 0.0;
  g_sum_draw_calls = g_sum_texture_loads = g_sum_resolve_bytes = 0;
}

bool InitializeResources() {
  if (g_resources_initialized) {
    return true;
  }
  if (g_failed) {
    return false;
  }
  auto& gl = GetFunctions();
  GLuint vs = 0, fs = 0;
  if (!CompileGlslEsShader(GL_VERTEX_SHADER, kOverlayVertexShader, vs) ||
      !CompileGlslEsShader(GL_FRAGMENT_SHADER, kOverlayFragmentShader, fs)) {
    g_failed = true;
    return false;
  }
  g_program = gl.CreateProgram();
  if (!g_program) {
    gl.DeleteShader(vs);
    gl.DeleteShader(fs);
    g_failed = true;
    return false;
  }
  gl.AttachShader(g_program, vs);
  gl.AttachShader(g_program, fs);
  gl.LinkProgram(g_program);
  gl.DeleteShader(vs);
  gl.DeleteShader(fs);
  GLint linked = 0;
  gl.GetProgramiv(g_program, GL_LINK_STATUS, &linked);
  if (!linked) {
    REXGPU_ERROR("GLES overlay: failed to link the stats overlay shader program");
    gl.DeleteProgram(g_program);
    g_program = 0;
    g_failed = true;
    return false;
  }
  g_u_viewport = gl.GetUniformLocation(g_program, "u_viewport");
  g_u_tex = gl.GetUniformLocation(g_program, "u_tex");

  gl.GenVertexArrays(1, &g_vao);
  gl.GenBuffers(1, &g_vbo);
  gl.GenTextures(1, &g_texture);
  if (!g_vao || !g_vbo || !g_texture) {
    REXGPU_ERROR("GLES overlay: failed to create the stats overlay GL objects");
    g_failed = true;
    return false;
  }

  gl.BindTexture(GL_TEXTURE_2D, g_texture);
  gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
  gl.TexImage2D(GL_TEXTURE_2D, 0, GL_R8, font::kAtlasWidth, font::kAtlasHeight, 0, GL_RED,
                GL_UNSIGNED_BYTE, font::kAtlasPixels);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
  gl.BindTexture(GL_TEXTURE_2D, 0);
  g_resources_initialized = true;
  return true;
}

}  // namespace

void OnGlesStatsOverlaySwap(const GlesFrameTimings& timings, double frame_seconds) {
  if (!OverlayEnabled()) {
    return;
  }
  const uint64_t now = NowNs();
  if (!g_initialized) {
    g_initialized = true;
    DetectCpuName();
    FormatMemory(g_metrics.mem, sizeof(g_metrics.mem));
    g_panel_dirty = true;
    ResetWindow(now);
    return;
  }

  ++g_window_frames;
  g_sum_draw += timings.draw_seconds;
  g_sum_uniform += timings.uniform_seconds;
  g_sum_texture += timings.texture_seconds;
  g_sum_decode += timings.decode_seconds;
  g_sum_upload += timings.upload_seconds;
  g_sum_resolve += timings.resolve_seconds;
  g_sum_readback += timings.readback_seconds;
  g_sum_frame_seconds += frame_seconds;
  g_sum_draw_calls += timings.draw_calls;
  g_sum_texture_loads += timings.texture_loads;
  g_sum_resolve_bytes += timings.resolve_readback_bytes;

  if (now - g_last_refresh_ns < kRefreshNs || g_window_frames == 0) {
    return;
  }

  const double seconds = double(now - g_last_refresh_ns) / 1e9;
  const double frames = double(g_window_frames);
  const double frame_ms = seconds * 1000.0 / frames;
  const double draw_ms = g_sum_draw * 1000.0 / frames;
  const double uniform_ms = g_sum_uniform * 1000.0 / frames;
  const double texture_ms = g_sum_texture * 1000.0 / frames;
  const double resolve_ms = g_sum_resolve * 1000.0 / frames;

  g_metrics.fps = seconds > 0.0 ? frames / seconds : 0.0;
  g_metrics.frame_ms = frame_ms;
  const uint64_t cpu_ns = ProcessCpuNs();
  const double wall_s = double(now - g_prev_cpu_wall_ns) / 1e9;
  g_metrics.cpu_pct =
      wall_s > 0.0 ? double(cpu_ns - g_prev_cpu_ns) / 1e9 / wall_s * 100.0 : 0.0;
  g_metrics.draw_ms = draw_ms;
  g_metrics.draw_calls = double(g_sum_draw_calls) / frames;
  g_metrics.uniform_ms = uniform_ms;
  g_metrics.texture_ms = texture_ms;
  g_metrics.decode_ms = g_sum_decode * 1000.0 / frames;
  g_metrics.upload_ms = g_sum_upload * 1000.0 / frames;
  g_metrics.state_ms = std::max(0.0, draw_ms - uniform_ms - texture_ms);
  g_metrics.resolve_ms = resolve_ms;
  g_metrics.readback_ms = g_sum_readback * 1000.0 / frames;
  g_metrics.other_ms = std::max(0.0, frame_ms - draw_ms - resolve_ms);
  g_metrics.texture_loads = double(g_sum_texture_loads) / frames;
  g_metrics.readback_kb = double(g_sum_resolve_bytes) / frames / 1024.0;
  FormatMemory(g_metrics.mem, sizeof(g_metrics.mem));

  g_panel_dirty = true;
  ResetWindow(now);
}

void DrawGlesStatsOverlay(uint32_t drawable_width, uint32_t drawable_height) {
  if (!OverlayEnabled() || !g_initialized || g_failed || !drawable_width || !drawable_height) {
    return;
  }
  auto& gl = GetFunctions();

  // Save the state the guest backend relies on across frames.
  GLint prev_active_tex = GL_TEXTURE0;
  GLint prev_program = 0;
  GLint prev_tex = 0;
  GLint prev_sampler = 0;
  GLint prev_unpack = 4;
  gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_active_tex);
  gl.GetIntegerv(0x8B8D /* GL_CURRENT_PROGRAM */, &prev_program);
  gl.ActiveTexture(GL_TEXTURE0);
  gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  gl.GetIntegerv(GL_SAMPLER_BINDING, &prev_sampler);
  gl.GetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);

  if (!InitializeResources()) {
    gl.ActiveTexture(GLenum(prev_active_tex));
    return;
  }

  if (!g_gpu_detected) {
    g_gpu_detected = true;
    DetectGpuName();
    g_panel_dirty = true;
  }
  if (g_panel_dirty) {
    RebuildPanel();
    g_panel_dirty = false;
  }
  if (g_vertices.empty()) {
    gl.BindTexture(GL_TEXTURE_2D, GLuint(prev_tex));
    gl.ActiveTexture(GLenum(prev_active_tex));
    return;
  }

  gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
  gl.Viewport(0, 0, GLsizei(drawable_width), GLsizei(drawable_height));
  gl.Disable(GL_SCISSOR_TEST);
  gl.Disable(GL_DEPTH_TEST);
  gl.Disable(GL_STENCIL_TEST);
  gl.Disable(GL_CULL_FACE);
  gl.Disable(GL_DITHER);
  gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  gl.Enable(GL_BLEND);
  gl.BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

  gl.ActiveTexture(GL_TEXTURE0);
  gl.BindTexture(GL_TEXTURE_2D, g_texture);
  gl.BindSampler(0, 0);
  gl.UseProgram(g_program);
  if (g_u_tex >= 0) {
    gl.Uniform1i(g_u_tex, 0);
  }
  if (g_u_viewport >= 0) {
    gl.Uniform2f(g_u_viewport, float(drawable_width), float(drawable_height));
  }
  gl.BindVertexArray(g_vao);
  gl.BindBuffer(GL_ARRAY_BUFFER, g_vbo);
  if (g_vbo_dirty) {
    gl.BufferData(GL_ARRAY_BUFFER, GLsizeiptr(g_vertices.size() * sizeof(Vertex)),
                  g_vertices.data(), GL_DYNAMIC_DRAW);
    g_vbo_dirty = false;
  }
  gl.EnableVertexAttribArray(0);
  gl.EnableVertexAttribArray(1);
  gl.EnableVertexAttribArray(2);
  gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                         reinterpret_cast<const void*>(offsetof(Vertex, x)));
  gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                         reinterpret_cast<const void*>(offsetof(Vertex, u)));
  gl.VertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                         reinterpret_cast<const void*>(offsetof(Vertex, r)));
  gl.DrawArrays(GL_TRIANGLES, 0, GLsizei(g_vertices.size()));

  // Restore state for the guest backend.
  gl.DisableVertexAttribArray(0);
  gl.DisableVertexAttribArray(1);
  gl.DisableVertexAttribArray(2);
  gl.BindVertexArray(0);
  gl.BindBuffer(GL_ARRAY_BUFFER, 0);
  gl.UseProgram(GLuint(prev_program));
  gl.Disable(GL_BLEND);
  gl.BindTexture(GL_TEXTURE_2D, GLuint(prev_tex));
  gl.BindSampler(0, GLuint(prev_sampler));
  gl.PixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
  gl.ActiveTexture(GLenum(prev_active_tex));
}

void ShutdownGlesStatsOverlay() {
  if (g_resources_initialized) {
    auto& gl = GetFunctions();
    if (g_program) {
      gl.DeleteProgram(g_program);
    }
    if (g_vbo) {
      gl.DeleteBuffers(1, &g_vbo);
    }
    if (g_vao) {
      gl.DeleteVertexArrays(1, &g_vao);
    }
    if (g_texture) {
      gl.DeleteTextures(1, &g_texture);
    }
  }
  g_program = g_vao = g_vbo = g_texture = 0;
  g_u_viewport = g_u_tex = -1;
  g_resources_initialized = false;
  g_failed = false;
  g_initialized = false;
  g_gpu_detected = false;
  g_panel_dirty = true;
  g_vbo_dirty = true;
  g_vertices.clear();
  g_metrics = {};
  ResetWindow(0);
}

}  // namespace rex::graphics::gles
