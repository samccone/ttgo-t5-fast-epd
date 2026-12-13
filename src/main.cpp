#include <Arduino.h>
#include <esp_timer.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_pins.h"
#include "epd_video.h"
#include "gb_runner.h"
#include "mario2_runner.h"
#include "mono_canvas.h"
#include "smb2_audio.h"

namespace {

enum class DemoMode : uint8_t {
  Benchmark = 0,  // High-FPS physics + live big FPS HUD + dither contrast strip
  Cube3D    = 1,  // Real-time 3D Lambert Bayer-shaded cube
  FullSweep = 2,  // Full-screen worst-case 100% pixel change throughput test
  GameBoy   = 3,  // Live Peanut-GB (maxpirateeb.gb) with 2x2 Bayer dithering
  Yellow3C  = 4,  // Native 3-color Black/White/Yellow showcase
  Mario2    = 5,  // Infinite on-device generative Super Mario Bros. 2 platform runner!
  Count     = 6,
};

constexpr uint16_t kLW = t5_hw::kLogicalWidth;      // 296
constexpr uint16_t kLH = t5_hw::kLogicalHeight;     // 128
constexpr uint16_t kLPitch = t5_hw::kLogicalPitch;  // 37
constexpr size_t kLBytes = t5_hw::kLogicalBufBytes; // 4736

uint8_t g_canvas[kLBytes];
uint8_t g_yellow_canvas[kLBytes];
uint8_t g_native_ylw[t5_hw::kNativeBufBytes];

DemoMode g_mode = DemoMode::Benchmark;
bool g_yellow_rendered = false;
bool g_yellow_use_otp = false;
uint32_t g_frame_num = 0;

// Button debounce state
struct ButtonState {
  int pin;
  bool last_pressed;
  uint32_t last_change_ms;
};

ButtonState g_btns[4] = {
    {t5_hw::kPinBtn1, false, 0},
    {t5_hw::kPinBtn2, false, 0},
    {t5_hw::kPinBtn3, false, 0},
    {t5_hw::kPinBtnBoot, false, 0},
};

// Serial virtual Game Boy input with auto-release timeout
uint8_t g_serial_gb_mask = 0;
uint32_t g_serial_gb_expire_ms = 0;

// Physics state for Benchmark mode
struct Ball {
  float x, y, vx, vy;
  int r;
};

Ball g_balls[4] = {
    {40, 48, 2.2f, 1.4f, 13},
    {110, 80, -1.9f, 1.7f, 11},
    {155, 44, 1.6f, -1.9f, 10},
    {75, 96, -2.4f, -1.3f, 9},
};

const char *mode_name(DemoMode m) {
  switch (m) {
    case DemoMode::Benchmark: return "BENCH";
    case DemoMode::Cube3D:    return "3DCUBE";
    case DemoMode::FullSweep: return "SWEEP";
    case DemoMode::GameBoy:   return "GAMEBOY";
    case DemoMode::Yellow3C:  return "YELLOW3C";
    case DemoMode::Mario2:    return "MARIO2";
    default: return "?";
  }
}

void draw_hud_header(const EpdVideoStats &st, const EpdTuneConfig &cfg) {
  // Compact 14px high inverted black header bar with live profile + FPS
  mono_fill_rect(g_canvas, kLPitch, kLW, kLH, 0, 0, kLW, 13, false);
  char line[64];
  snprintf(line, sizeof(line), "%s %s %uF %uB/%uW %.1fFPS %lums",
           mode_name(g_mode),
           cfg.name,
           cfg.lut_frames,
           cfg.black_passes,
           cfg.white_passes,
           st.scan_fps,
           static_cast<unsigned long>((st.avg_frame_us + 500U) / 1000U));
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 4, 3, line, 1, true);
}

void render_benchmark_mode(const EpdVideoStats &st, const EpdTuneConfig &cfg) {
  mono_clear(g_canvas, kLBytes, true);
  draw_hud_header(st, cfg);

  // Left arena (0..183, 14..127): bouncing solid balls + radar sweep + sine wave
  mono_draw_frame(g_canvas, kLPitch, kLW, kLH, 1, 15, 182, 112, 2, false);

  for (auto &b : g_balls) {
    b.x += b.vx;
    b.y += b.vy;
    if (b.x - b.r < 4) { b.x = 4 + b.r; b.vx = fabsf(b.vx); }
    if (b.x + b.r > 180) { b.x = 180 - b.r; b.vx = -fabsf(b.vx); }
    if (b.y - b.r < 18) { b.y = 18 + b.r; b.vy = fabsf(b.vy); }
    if (b.y + b.r > 123) { b.y = 123 - b.r; b.vy = -fabsf(b.vy); }
    mono_fill_circle(g_canvas, kLPitch, kLW, kLH,
                     static_cast<int>(b.x), static_cast<int>(b.y), b.r, false);
  }

  // Animated thick sine wave across arena
  const float phase = static_cast<float>(g_frame_num) * 0.16f;
  int prev_y = 70;
  for (int x = 6; x < 178; x += 2) {
    int y = 70 + static_cast<int>(26.0f * sinf(phase + static_cast<float>(x) * 0.065f));
    if (x > 6) {
      mono_draw_line(g_canvas, kLPitch, kLW, kLH, x - 2, prev_y - 1, x, y - 1, false);
      mono_draw_line(g_canvas, kLPitch, kLW, kLH, x - 2, prev_y, x, y, false);
      mono_draw_line(g_canvas, kLPitch, kLW, kLH, x - 2, prev_y + 1, x, y + 1, false);
    }
    prev_y = y;
  }

  // Right telemetry panel (186..295, 15..127): BIG live FPS + Bayer shade strip
  mono_draw_frame(g_canvas, kLPitch, kLW, kLH, 186, 15, 109, 112, 2, false);

  char big_fps[16];
  snprintf(big_fps, sizeof(big_fps), "%4.1f", st.scan_fps);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 194, 24, big_fps, 3, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 204, 49, "FPS", 2, false);

  char ms_line[24];
  snprintf(ms_line, sizeof(ms_line), "B:%4.1f S:%3.1f",
           st.avg_busy_us / 1000.0f, st.avg_spi_us / 1000.0f);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 192, 69, ms_line, 1, false);

  snprintf(ms_line, sizeof(ms_line), "FRM:%lu", static_cast<unsigned long>(g_frame_num));
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 192, 81, ms_line, 1, false);

  // 4-shade Bayer dither strip (0%, 33%, 66%, 100% black)
  mono_fill_dither_rect(g_canvas, kLPitch, kLW, kLH, 192, 95, 24, 24, 0);
  mono_fill_dither_rect(g_canvas, kLPitch, kLW, kLH, 217, 95, 24, 24, 85);
  mono_fill_dither_rect(g_canvas, kLPitch, kLW, kLH, 242, 95, 24, 24, 170);
  mono_draw_frame(g_canvas, kLPitch, kLW, kLH, 267, 95, 22, 24, 1, false);
}

// Fast 4x4 Bayer ordered dithered scanline triangle fill for real-time Lambertian 3D shading!
static const uint8_t kBayer4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

void fill_bayer_triangle(int x0, int y0, int x1, int y1, int x2, int y2, uint8_t luma_0_16) {
  if (y0 > y1) { int t = y0; y0 = y1; y1 = t; t = x0; x0 = x1; x1 = t; }
  if (y1 > y2) { int t = y1; y1 = y2; y2 = t; t = x1; x1 = x2; x2 = t; }
  if (y0 > y1) { int t = y0; y0 = y1; y1 = t; t = x0; x0 = x1; x1 = t; }
  if (y2 == y0) return;

  const int total_h = y2 - y0;
  for (int y = y0; y <= y2; ++y) {
    if (y < 14 || y >= kLH) continue;
    const bool second_half = (y > y1) || (y1 == y0);
    const int seg_h = second_half ? (y2 - y1) : (y1 - y0);
    if (seg_h <= 0) continue;
    int xa = x0 + ((x2 - x0) * (y - y0)) / total_h;
    int xb = second_half
        ? (x1 + ((x2 - x1) * (y - y1)) / seg_h)
        : (x0 + ((x1 - x0) * (y - y0)) / seg_h);
    if (xa > xb) { int t = xa; xa = xb; xb = t; }
    if (xa < 0) xa = 0;
    if (xb >= kLW) xb = kLW - 1;
    const uint8_t *brow = kBayer4[y & 3];
    for (int x = xa; x <= xb; ++x) {
      const bool white = (luma_0_16 > brow[x & 3]);
      mono_put_pixel(g_canvas, kLPitch, kLW, kLH, x, y, white);
    }
  }
}

void draw_thick_line(int x0, int y0, int x1, int y1) {
  mono_draw_line(g_canvas, kLPitch, kLW, kLH, x0, y0, x1, y1, false);
  mono_draw_line(g_canvas, kLPitch, kLW, kLH, x0 + 1, y0, x1 + 1, y1, false);
  mono_draw_line(g_canvas, kLPitch, kLW, kLH, x0, y0 + 1, x1, y1 + 1, false);
}

void render_cube3d_mode(const EpdVideoStats &st, const EpdTuneConfig &cfg) {
  mono_clear(g_canvas, kLBytes, true);
  draw_hud_header(st, cfg);

  const float a = static_cast<float>(g_frame_num) * 0.052f;
  const float b = static_cast<float>(g_frame_num) * 0.035f;
  const float ca = cosf(a), sa = sinf(a);
  const float cb = cosf(b), sb = sinf(b);

  static const float kVerts[8][3] = {
      {-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
      {-1, -1,  1}, {1, -1,  1}, {1, 1,  1}, {-1, 1,  1},
  };
  // 6 outward-facing quads (camera at -Z looking toward +Z, +Y is screen down)
  static const uint8_t kFaces[6][4] = {
      {0, 1, 2, 3},  // -Z front
      {5, 4, 7, 6},  // +Z back
      {1, 5, 6, 2},  // +X right
      {4, 0, 3, 7},  // -X left
      {4, 5, 1, 0},  // -Y top
      {3, 2, 6, 7},  // +Y bottom
  };

  float rx[8], ry[8], rz[8];
  int px[8], py[8];
  const float cx = 92.0f + 14.0f * sinf(a * 0.5f);
  const float cy = 70.0f;
  for (int i = 0; i < 8; ++i) {
    float x = kVerts[i][0], y = kVerts[i][1], z = kVerts[i][2];
    float x1 = x * ca - z * sa;
    float z1 = x * sa + z * ca;
    float y2 = y * cb - z1 * sb;
    float z2 = y * sb + z1 * cb;
    rx[i] = x1; ry[i] = y2; rz[i] = z2;
    float scale = 104.0f / (z2 + 3.4f);
    px[i] = static_cast<int>(cx + x1 * scale);
    py[i] = static_cast<int>(cy + y2 * scale);
  }

  // Directional light (normalized: upper-left-front)
  constexpr float lx = -0.42f, ly = -0.58f, lz = -0.70f;

  // Backface-culled real-time Lambertian 4x4 Bayer shaded solid cube + razor-sharp 2px edges!
  for (int f = 0; f < 6; ++f) {
    const int i0 = kFaces[f][0], i1 = kFaces[f][1], i2 = kFaces[f][2], i3 = kFaces[f][3];
    // 2D screen-space signed area for backface culling
    const int cross2d = (px[i1] - px[i0]) * (py[i2] - py[i0]) -
                        (py[i1] - py[i0]) * (px[i2] - px[i0]);
    if (cross2d <= 0) continue;

    // Outward 3D face normal (v x u so front -Z face has normal (0,0,-1))
    const float ux = rx[i1] - rx[i0], uy = ry[i1] - ry[i0], uz = rz[i1] - rz[i0];
    const float vx = rx[i2] - rx[i0], vy = ry[i2] - ry[i0], vz = rz[i2] - rz[i0];
    float nx = vy * uz - vz * uy;
    float ny = vz * ux - vx * uz;
    float nz = vx * uy - vy * ux;
    float nlen = sqrtf(nx * nx + ny * ny + nz * nz);
    if (nlen > 0.0001f) { nx /= nlen; ny /= nlen; nz /= nlen; }

    float ndotl = nx * lx + ny * ly + nz * lz;
    if (ndotl < 0.0f) ndotl = 0.0f;
    // Map lighting cleanly to high-contrast 4x4 Bayer luma (3..15) so faces pop!
    uint8_t luma = static_cast<uint8_t>(2.0f + ndotl * 13.5f);
    if (luma > 15U) luma = 15U;

    fill_bayer_triangle(px[i0], py[i0], px[i1], py[i1], px[i2], py[i2], luma);
    fill_bayer_triangle(px[i0], py[i0], px[i2], py[i2], px[i3], py[i3], luma);

    // Bold crisp black edges around visible faces
    draw_thick_line(px[i0], py[i0], px[i1], py[i1]);
    draw_thick_line(px[i1], py[i1], px[i2], py[i2]);
    draw_thick_line(px[i2], py[i2], px[i3], py[i3]);
    draw_thick_line(px[i3], py[i3], px[i0], py[i0]);
  }

  // Right telemetry panel: crisp framed live stats
  mono_draw_frame(g_canvas, kLPitch, kLW, kLH, 184, 16, 110, 110, 2, false);
  char buf[24];
  snprintf(buf, sizeof(buf), "%4.1f", st.scan_fps);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 194, 24, buf, 3, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 204, 50, "FPS", 2, false);
  snprintf(buf, sizeof(buf), "BUSY %.1fMS", st.avg_busy_us / 1000.0f);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 191, 74, buf, 1, false);
  snprintf(buf, sizeof(buf), "SPI  %.1fMS", st.avg_spi_us / 1000.0f);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 191, 86, buf, 1, false);
  snprintf(buf, sizeof(buf), "PACK %luUS", static_cast<unsigned long>(st.avg_pack_us));
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 191, 98, buf, 1, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 191, 112, "3D BAYER LIT", 1, false);
}

void render_sweep_mode(const EpdVideoStats &st, const EpdTuneConfig &cfg) {
  // Full-screen worst-case dynamic test: moving thick bars + scrolling giant counter
  mono_clear(g_canvas, kLBytes, true);
  draw_hud_header(st, cfg);

  const int bar_x = static_cast<int>((g_frame_num * 9U) % (kLW + 64U)) - 64;
  mono_fill_rect(g_canvas, kLPitch, kLW, kLH, bar_x, 14, 56, kLH - 14, false);

  const int bar_y = 16 + static_cast<int>((g_frame_num * 5U) % (kLH - 36U));
  mono_fill_rect(g_canvas, kLPitch, kLW, kLH, 0, bar_y, kLW, 20, false);

  // Giant counter centered on white pill box
  mono_fill_rect(g_canvas, kLPitch, kLW, kLH, 54, 42, 188, 48, true);
  mono_draw_frame(g_canvas, kLPitch, kLW, kLH, 54, 42, 188, 48, 2, false);
  char txt[24];
  snprintf(txt, sizeof(txt), "%4.1f FPS", st.scan_fps);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 68, 56, txt, 3, false);
}

void render_gameboy_mode(const EpdVideoStats &st, const EpdTuneConfig &cfg, uint8_t gb_input) {
  // Run 2 DMG frames per display update when scanning ~30-45 FPS so gameplay runs near 60Hz!
  mono_clear(g_canvas, kLBytes, true);
  gb_runner_step(gb_input, g_canvas, 0, false);
  gb_runner_step(gb_input, g_canvas, 0, true);

  // Right sidebar (162..295): crisp Game Boy HUD + FPS
  mono_draw_line(g_canvas, kLPitch, kLW, kLH, 161, 0, 161, kLH - 1, false);
  mono_fill_rect(g_canvas, kLPitch, kLW, kLH, 162, 0, 134, 15, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 4, "T5 GAMEBOY", 1, true);

  char line[24];
  snprintf(line, sizeof(line), "%s", gb_runner_rom_title());
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 20, line, 1, false);

  snprintf(line, sizeof(line), "%4.1f", st.scan_fps);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 168, 36, line, 3, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 246, 46, "FPS", 1, false);

  snprintf(line, sizeof(line), "PROF: %s", cfg.name);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 66, line, 1, false);
  snprintf(line, sizeof(line), "LUT:%uF %uB/%uW", cfg.lut_frames, cfg.black_passes, cfg.white_passes);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 78, line, 1, false);
  snprintf(line, sizeof(line), "BUSY:%.1fMS", st.avg_busy_us / 1000.0f);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 90, line, 1, false);

  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 106, "WASD/JK/ENT", 1, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 166, 117, "BTN1:SPD 2:MD", 1, false);
}

void render_yellow_3color_showcase(bool use_otp) {
  mono_clear(g_canvas, kLBytes, true);         // BW plane (1=white, 0=black)
  mono_clear(g_yellow_canvas, kLBytes, true);  // Yellow plane (1=white, 0=yellow)

  // Yellow header banner + yellow accent badges + sharp black typography!
  mono_fill_rect(g_yellow_canvas, kLPitch, kLW, kLH, 0, 0, kLW, 28, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 14, 7, "TTGO T5 YELLOW 3C", 2, false);

  mono_draw_frame(g_canvas, kLPitch, kLW, kLH, 6, 34, 284, 88, 2, false);
  mono_fill_circle(g_yellow_canvas, kLPitch, kLW, kLH, 44, 78, 28, false);
  mono_draw_circle(g_canvas, kLPitch, kLW, kLH, 44, 78, 28, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 26, 71, "3C", 2, false);

  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 84, 46,
                 use_otp ? "OTP 15S WAVEFORM" : "FAST 1.6S 3C LUT", 2, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 84, 72, "B/W VIDEO: 40-58 FPS", 1, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 84, 86, "BTN2 OR 'm0': BACK", 1, false);
  mono_draw_text(g_canvas, kLPitch, kLW, kLH, 84, 100, "PRESS 'o': OTP 3C", 1, false);

  uint8_t *back = epd_video_get_backbuffer();
  mono_rotate_landscape_to_native(g_canvas, back);
  mono_rotate_landscape_to_native(g_yellow_canvas, g_native_ylw);

  int64_t t0 = esp_timer_get_time();
  epd_video_present_3color(back, g_native_ylw, use_otp);
  int64_t dt = esp_timer_get_time() - t0;
  Serial.printf("[3C] %s 3-color refresh finished in %.1f ms\n",
                use_otp ? "OTP" : "FAST-LUT", dt / 1000.0);
}

void run_automated_benchmark() {
  Serial.println("\n================ AUTOMATED 6-PROFILE HARDWARE BENCHMARK ================");
  Serial.println("Mode       | Partial | LUT | Passes | SPI_MHz | Scan_FPS | Sub_FPS | Busy_ms | SPI_ms | Pack_us | Bytes");
  Serial.println("-----------+---------+-----+--------+---------+----------+---------+---------+--------+---------+------");

  const EpdSpeedProfile saved_profile = epd_video_get_profile();
  const DemoMode saved_mode = g_mode;

  for (uint8_t p = 0; p < static_cast<uint8_t>(EpdSpeedProfile::Count); ++p) {
    for (int partial_flag = 1; partial_flag >= 0; --partial_flag) {
      epd_video_set_profile(static_cast<EpdSpeedProfile>(p));
      EpdTuneConfig cfg = epd_video_get_config();
      cfg.partial_window = (partial_flag != 0);
      epd_video_set_custom(cfg);

      // Warm up 250ms, then stream continuously for 2.2 seconds!
      int64_t start_us = esp_timer_get_time();
      uint32_t local_frames = 0;
      uint32_t start_scans = epd_video_get_vsync_count();
      int64_t measure_start_us = 0;
      uint32_t measure_start_scans = 0;
      bool measuring = false;

      while (true) {
        int64_t now = esp_timer_get_time();
        if (!measuring && (now - start_us) >= 350000LL) {
          measuring = true;
          measure_start_us = now;
          measure_start_scans = epd_video_get_vsync_count();
          local_frames = 0;
        }
        if (measuring && (now - measure_start_us) >= 2000000LL) {
          break;
        }

        if (epd_video_can_submit()) {
          EpdVideoStats st = epd_video_get_stats();
          if (partial_flag) {
            // Moving sprite benchmark (realistic game/UI dirty box ~35% screen)
            render_benchmark_mode(st, cfg);
          } else {
            // Full-screen worst-case sweep
            render_sweep_mode(st, cfg);
          }
          uint8_t *back = epd_video_get_backbuffer();
          mono_rotate_landscape_to_native(g_canvas, back);
          epd_video_submit(0, t5_hw::kNativeHeight);
          ++g_frame_num;
          if (measuring) ++local_frames;
        } else {
          vTaskDelay(1);
        }
      }

      const float elapsed_s = static_cast<float>(esp_timer_get_time() - measure_start_us) / 1000000.0f;
      const uint32_t scans = epd_video_get_vsync_count() - measure_start_scans;
      const float measured_scan_fps = static_cast<float>(scans) / elapsed_s;
      const float measured_sub_fps = static_cast<float>(local_frames) / elapsed_s;
      const EpdVideoStats st = epd_video_get_stats();
      (void)start_scans;

      Serial.printf("%-10s | %-7s | %2uF | %uB/%uW  | %4.1fMHz | %8.2f | %7.2f | %7.2f | %6.2f | %7lu | %5lu\n",
                    cfg.name,
                    partial_flag ? "PARTIAL" : "FULL",
                    cfg.lut_frames,
                    cfg.black_passes,
                    cfg.white_passes,
                    cfg.spi_hz / 1000000.0f,
                    measured_scan_fps,
                    measured_sub_fps,
                    st.avg_busy_us / 1000.0f,
                    st.avg_spi_us / 1000.0f,
                    static_cast<unsigned long>(st.avg_pack_us),
                    static_cast<unsigned long>(st.last_dirty_bytes));
    }
  }

  // Bonus: Small-window (32x64 dirty sprite) peak ceiling test at HYPER (1F) & TURBO (2F)
  for (EpdSpeedProfile prof : {EpdSpeedProfile::Hyper, EpdSpeedProfile::Turbo}) {
    epd_video_set_profile(prof);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.partial_window = true;
    epd_video_set_custom(cfg);
    epd_video_clean();
    mono_clear(g_canvas, kLBytes, true);
    int64_t start_us = esp_timer_get_time();
    int64_t measure_start_us = 0;
    uint32_t measure_start_scans = 0;
    uint32_t local_frames = 0;
    bool measuring = false;
    while (true) {
      int64_t now = esp_timer_get_time();
      if (!measuring && (now - start_us) >= 300000LL) {
        measuring = true;
        measure_start_us = now;
        measure_start_scans = epd_video_get_vsync_count();
        local_frames = 0;
      }
      if (measuring && (now - measure_start_us) >= 2000000LL) break;
      if (epd_video_can_submit()) {
        // Flip a 40x24 box in place -> tiny ~240B partial window DMA!
        mono_fill_rect(g_canvas, kLPitch, kLW, kLH, 120, 48, 40, 24, (g_frame_num & 1U) != 0U);
        uint8_t *back = epd_video_get_backbuffer();
        mono_rotate_landscape_to_native(g_canvas, back);
        epd_video_submit(120, 40);
        ++g_frame_num;
        if (measuring) ++local_frames;
      } else {
        vTaskDelay(1);
      }
    }
    const float elapsed_s = static_cast<float>(esp_timer_get_time() - measure_start_us) / 1000000.0f;
    const uint32_t scans = epd_video_get_vsync_count() - measure_start_scans;
    const EpdVideoStats st = epd_video_get_stats();
    Serial.printf("%-10s | %-7s | %2uF | %uB/%uW  | %4.1fMHz | %8.2f | %7.2f | %7.2f | %6.2f | %7lu | %5lu\n",
                  cfg.name, "TINYWIN", cfg.lut_frames, cfg.black_passes, cfg.white_passes,
                  cfg.spi_hz / 1000000.0f, scans / elapsed_s, local_frames / elapsed_s,
                  st.avg_busy_us / 1000.0f, st.avg_spi_us / 1000.0f,
                  static_cast<unsigned long>(st.avg_pack_us),
                  static_cast<unsigned long>(st.last_dirty_bytes));
  }

  Serial.println("========================================================================\n");
  epd_video_set_profile(saved_profile);
  g_mode = saved_mode;
  epd_video_clean();
}

void print_help() {
  EpdTuneConfig cfg = epd_video_get_config();
  EpdVideoStats st = epd_video_get_stats();
  Serial.println("\n--- TTGO T5 V2.4.1 (IL0373 Yellow) Fast EPD Engine ---");
  Serial.printf("Mode=%s  Profile=%s  PLL=0x%02X  LUT=%uF  Passes=%uB/%uW  VDH=0x%02X  SPI=%.1fMHz  Partial=%s\n",
                mode_name(g_mode), cfg.name, cfg.pll, cfg.lut_frames,
                cfg.black_passes, cfg.white_passes, cfg.vdh,
                cfg.spi_hz / 1000000.0f, cfg.partial_window ? "ON" : "OFF");
  Serial.printf("Live: scan=%.2f FPS  submit=%.2f FPS  busy=%.2fms  spi=%.2fms  pack=%luus  bytes=%lu\n",
                st.scan_fps, st.submit_fps, st.avg_busy_us / 1000.0f,
                st.avg_spi_us / 1000.0f, static_cast<unsigned long>(st.avg_pack_us),
                static_cast<unsigned long>(st.last_dirty_bytes));
  Serial.println("Commands:");
  Serial.println("  1..6        : Profile (1=HYPER 49FPS  2=SONIC 35FPS  3=TURBO 30FPS  4=GAME 26FPS  5=CRISP 22FPS  6=SHARP 12FPS-INK)");
  Serial.println("  m0..m5      : Mode (0=Bench 1=3DCube 2=FullSweep 3=GameBoy 4=Yellow3C 5=Mario2)");
  Serial.println("  z <0|1|2>   : Audio (0=Mute, 1=SMB2 SFX [default], 2=SMB2 SFX + Overworld Music)");
  Serial.println("  k <0..5>    : LUT mode (0=classic, 1..3=VCOM-2x diff, 4=VCOM-2x direct, 5=VCOM-2x shake)");
  Serial.println("  e <wb> <bw> : Set independent black-write & white-erase LUT frames");
  Serial.println("  d <h> [l]   : Set VDH / VDL hex (e.g. d 3F 3F) | v <hex>: VCOM_DC | r <hex>: PLL");
  Serial.println("  f <1..32>   : Set LUT frames per pass | p <B> <W>: multi-pass | a <bb> <ww>: hold");
  Serial.println("  s <4..20>   : Set SPI DMA clock in MHz");
  Serial.println("  w <0|1>     : Partial Window DMA off/on");
  Serial.println("  c           : Charge-balanced panel clean (~1.3s)");
  Serial.println("  l           : Draw 6-column Contrast Lab");
  Serial.println("  o           : Render factory OTP 33s 3-color yellow frame");
  Serial.println("  b           : Run automated 6-profile benchmark sweep");
  Serial.println("  GameBoy keys: w/a/s/d=D-pad, j=A, k=B, u=SELECT, i=START");
}

void handle_serial_line(char *line) {
  while (*line == ' ' || *line == '\r' || *line == '\n') ++line;
  if (*line == '\0') return;

  // Single-key Game Boy controls checked FIRST so w/a/s/d never collide with tuner cmds!
  if (g_mode == DemoMode::GameBoy && line[1] == '\0') {
    uint8_t mask = 0;
    switch (line[0]) {
      case 'w': mask = GB_BTN_UP; break;
      case 's': mask = GB_BTN_DOWN; break;
      case 'a': mask = GB_BTN_LEFT; break;
      case 'd': mask = GB_BTN_RIGHT; break;
      case 'j': mask = GB_BTN_A; break;
      case 'k': mask = GB_BTN_B; break;
      case 'u': mask = GB_BTN_SELECT; break;
      case 'i': mask = GB_BTN_START; break;
      default: break;
    }
    if (mask) {
      g_serial_gb_mask = mask;
      g_serial_gb_expire_ms = millis() + 260;
      return;
    }
  }

  // Single-key Mario 2 manual override (j/w=Jump, k/f=Pluck/Throw Turnip)
  if (g_mode == DemoMode::Mario2 && line[1] == '\0') {
    if (line[0] == 'j' || line[0] == 'w') {
      g_serial_gb_mask = 0x01;
      g_serial_gb_expire_ms = millis() + 260;
      return;
    }
    if (line[0] == 'k' || line[0] == 'f') {
      g_serial_gb_mask = 0x02;
      g_serial_gb_expire_ms = millis() + 260;
      return;
    }
  }

  if (line[0] >= '1' && line[0] <= '6' && line[1] == '\0') {
    epd_video_set_profile(static_cast<EpdSpeedProfile>(line[0] - '1'));
    Serial.printf("Switched profile -> %s\n", epd_video_profile_name(epd_video_get_profile()));
    return;
  }
  if (line[0] == 'm' && line[1] >= '0' && line[1] <= '5') {
    g_mode = static_cast<DemoMode>(line[1] - '0');
    g_yellow_rendered = false;
    g_yellow_use_otp = false;
    if (g_mode == DemoMode::Mario2) {
      mario2_init(static_cast<uint32_t>(esp_timer_get_time()));
    }
    Serial.printf("Switched mode -> %s\n", mode_name(g_mode));
    return;
  }
  if (line[0] == 'c' && line[1] == '\0') {
    Serial.println("Cleaning panel...");
    epd_video_clean();
    Serial.println("Clean complete.");
    return;
  }
  if (line[0] == 'o' && line[1] == '\0') {
    g_mode = DemoMode::Yellow3C;
    g_yellow_use_otp = true;
    g_yellow_rendered = false;
    return;
  }
  if (line[0] == 'l' && line[1] == '\0') {
    g_mode = DemoMode::Yellow3C;
    g_yellow_rendered = true;
    epd_video_run_visual_ladder();
    return;
  }
  if (line[0] == 'x' && line[1] == '\0') {
    epd_video_run_silicon_probe();
    return;
  }
  if (line[0] == 'b' && line[1] == '\0') {
    run_automated_benchmark();
    return;
  }
  if (line[0] == 'h' || line[0] == '?') {
    print_help();
    return;
  }
  // Parameterized tuner commands require a space after the command letter
  if (line[1] != ' ') return;

  if (line[0] == 'z' && line[1] == ' ') {
    int am = atoi(line + 2);
    smb2_audio_set_mode(static_cast<uint8_t>(am));
    Serial.printf("Audio mode -> %u (0=Mute, 1=SFX, 2=SFX+BGM)\n", smb2_audio_get_mode());
    return;
  }
  if (line[0] == 'f') {
    int f = atoi(line + 2);
    if (f >= 1 && f <= 32) {
      EpdTuneConfig cfg = epd_video_get_config();
      cfg.name = "CUSTOM";
      cfg.lut_frames = static_cast<uint8_t>(f);
      epd_video_set_custom(cfg);
      Serial.printf("Set LUT frames = %d\n", f);
    }
    return;
  }
  if (line[0] == 'p') {
    int bp = 3, wp = 4;
    if (sscanf(line + 2, "%d %d", &bp, &wp) >= 1) {
      if (bp < 1) bp = 1;
      if (bp > 7) bp = 7;
      if (wp < 1) wp = 1;
      if (wp > 7) wp = 7;
      EpdTuneConfig cfg = epd_video_get_config();
      cfg.name = "CUSTOM";
      cfg.black_passes = static_cast<uint8_t>(bp);
      cfg.white_passes = static_cast<uint8_t>(wp);
      epd_video_set_custom(cfg);
      Serial.printf("Set passes = %dB / %dW\n", bp, wp);
    }
    return;
  }
  if (line[0] == 's') {
    int mhz = atoi(line + 2);
    if (mhz >= 4 && mhz <= 40) {
      EpdTuneConfig cfg = epd_video_get_config();
      cfg.spi_hz = static_cast<uint32_t>(mhz) * 1000000U;
      epd_video_set_custom(cfg);
      Serial.printf("Set SPI = %d MHz\n", mhz);
    }
    return;
  }
  if (line[0] == 'w') {
    int en = atoi(line + 2);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.partial_window = (en != 0);
    epd_video_set_custom(cfg);
    Serial.printf("Set partial window = %s\n", cfg.partial_window ? "ON" : "OFF");
    return;
  }
  if (line[0] == 'v') {
    int val = strtol(line + 2, nullptr, 0);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.vcom_dc = static_cast<int16_t>(val);
    epd_video_set_custom(cfg);
    Serial.printf("Set VCOM_DC = %d (0x%02X)\n", val, val & 0xFF);
    return;
  }
  if (line[0] == 'r') {
    int pll = strtol(line + 2, nullptr, 0);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.pll = static_cast<uint8_t>(pll);
    epd_video_set_custom(cfg);
    Serial.printf("Set PLL = 0x%02X\n", cfg.pll);
    return;
  }
  if (line[0] == 't') {
    int tcon = strtol(line + 2, nullptr, 0);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.tcon = static_cast<uint8_t>(tcon);
    epd_video_set_custom(cfg);
    Serial.printf("Set TCON = 0x%02X\n", cfg.tcon);
    return;
  }
  if (line[0] == 'd') {
    unsigned int vdh = 0, vdl = 0;
    int n = sscanf(line + 2, "%x %x", &vdh, &vdl);
    if (n >= 1) {
      EpdTuneConfig cfg = epd_video_get_config();
      cfg.vdh = static_cast<uint8_t>(vdh);
      cfg.vdl = static_cast<uint8_t>((n >= 2) ? vdl : vdh);
      epd_video_set_custom(cfg);
      Serial.printf("Set VDH=0x%02X VDL=0x%02X\n", cfg.vdh, cfg.vdl);
    }
    return;
  }
  if (line[0] == 'k') {
    int lm = atoi(line + 2);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.lut_mode = static_cast<uint8_t>(lm);
    epd_video_set_custom(cfg);
    Serial.printf("Set lut_mode=%u\n", cfg.lut_mode);
    return;
  }
  if (line[0] == 'e') {
    int wbf = 0, bwf = 0;
    sscanf(line + 2, "%d %d", &wbf, &bwf);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.wb_frames = static_cast<uint8_t>(wbf);
    cfg.bw_frames = static_cast<uint8_t>(bwf);
    epd_video_set_custom(cfg);
    Serial.printf("Set wb_frames=%u bw_frames=%u\n", cfg.wb_frames, cfg.bw_frames);
    return;
  }
  if (line[0] == 'a') {
    int bb = 0, ww = 0;
    sscanf(line + 2, "%d %d", &bb, &ww);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.bb_hold = static_cast<uint8_t>(bb);
    cfg.ww_hold = static_cast<uint8_t>(ww);
    epd_video_set_custom(cfg);
    Serial.printf("Set hold BB=%u WW=%u\n", cfg.bb_hold, cfg.ww_hold);
    return;
  }
}

void poll_serial() {
  static char buf[64];
  static size_t pos = 0;
  while (Serial.available() > 0) {
    int ch = Serial.read();
    if (ch == '\r' || ch == '\n') {
      buf[pos] = '\0';
      if (pos > 0) handle_serial_line(buf);
      pos = 0;
    } else if (pos + 1 < sizeof(buf)) {
      buf[pos++] = static_cast<char>(ch);
    }
  }
}

void poll_buttons() {
  const uint32_t now = millis();
  for (int i = 0; i < 4; ++i) {
    bool pressed = (digitalRead(g_btns[i].pin) == LOW);
    if (pressed != g_btns[i].last_pressed && (now - g_btns[i].last_change_ms) > 120U) {
      g_btns[i].last_pressed = pressed;
      g_btns[i].last_change_ms = now;
      if (!pressed) continue;

      if (i == 0) {  // BTN1: cycle speed profile
        uint8_t next = (static_cast<uint8_t>(epd_video_get_profile()) + 1U) %
                       static_cast<uint8_t>(EpdSpeedProfile::Count);
        epd_video_set_profile(static_cast<EpdSpeedProfile>(next));
        Serial.printf("[BTN1] Profile -> %s\n", epd_video_profile_name(epd_video_get_profile()));
      } else if (i == 1) {  // BTN2: cycle demo mode
        uint8_t next = (static_cast<uint8_t>(g_mode) + 1U) %
                       static_cast<uint8_t>(DemoMode::Count);
        g_mode = static_cast<DemoMode>(next);
        g_yellow_rendered = false;
        g_yellow_use_otp = false;
        Serial.printf("[BTN2] Mode -> %s\n", mode_name(g_mode));
      } else if (i == 2 || i == 3) {  // BTN3 or BOOT: clean panel (except in Mario2 where they are Jump/Action!)
        if (g_mode != DemoMode::Mario2) {
          Serial.println("[BTN] Cleaning panel...");
          epd_video_clean();
        }
      }
    }
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== LILYGO TTGO T5 V2.4.1 (IL0373 Yellow) Ultra-Fast EPD Engine ===");

  pinMode(t5_hw::kPinBtn1, INPUT);
  pinMode(t5_hw::kPinBtn2, INPUT);
  pinMode(t5_hw::kPinBtn3, INPUT);
  pinMode(t5_hw::kPinBtnBoot, INPUT_PULLUP);

  if (!epd_video_init() || !epd_video_start()) {
    Serial.println("FATAL: epd_video startup failed!");
    while (true) delay(1000);
  }

  if (!gb_runner_init()) {
    Serial.println("WARN: Game Boy emulator init failed");
  } else {
    Serial.printf("Game Boy core ready (ROM: %s)\n", gb_runner_rom_title());
  }

  smb2_audio_init();
  mario2_init(static_cast<uint32_t>(esp_timer_get_time()) ^ static_cast<uint32_t>(ESP.getEfuseMac()));

  // Board B (MAC ending 0x78) boots straight into Infinite Generative Mario 2 @ SHARP (11.7 FPS ink-on-paper + SFX!)
  // Board A (MAC ending 0xb0) boots into Real-Time 3D Bayer-Shaded Cube @ GAME (25.9 FPS, muted)!
  const uint64_t mac = ESP.getEfuseMac();
  const uint8_t mac_last = static_cast<uint8_t>((mac >> 40) & 0xFFU);
  if (mac_last == 0x78U) {
    epd_video_set_profile(EpdSpeedProfile::Sharp);
    g_mode = DemoMode::Mario2;
    smb2_audio_set_mode(1U);  // Real SMB2 NES 2A03 sound effects ON!
    smb2_audio_play_sfx(SMB2_SFX_CHECKPOINT);
  } else {
    epd_video_set_profile(EpdSpeedProfile::Game);
    g_mode = DemoMode::Cube3D;
    smb2_audio_set_mode(0U);  // Quiet on 3D Cube board
  }
  print_help();
}

void loop() {
  poll_serial();
  poll_buttons();

  static uint32_t last_log_ms = 0;
  const uint32_t now_ms = millis();
  if (now_ms - last_log_ms >= 2000U) {
    last_log_ms = now_ms;
    EpdVideoStats st = epd_video_get_stats();
    EpdTuneConfig cfg = epd_video_get_config();
    Serial.printf("[%s/%s] scan=%.2f FPS  sub=%.2f FPS  busy=%.2fms  spi=%.2fms  pack=%luus  bytes=%lu\n",
                  mode_name(g_mode), cfg.name,
                  st.scan_fps, st.submit_fps,
                  st.avg_busy_us / 1000.0f, st.avg_spi_us / 1000.0f,
                  static_cast<unsigned long>(st.avg_pack_us),
                  static_cast<unsigned long>(st.last_dirty_bytes));
  }

  if (g_mode == DemoMode::Yellow3C) {
    if (!g_yellow_rendered) {
      g_yellow_rendered = true;
      render_yellow_3color_showcase(g_yellow_use_otp);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    return;
  }

  if (!epd_video_can_submit()) {
    vTaskDelay(1);
    return;
  }

  EpdVideoStats st = epd_video_get_stats();
  EpdTuneConfig cfg = epd_video_get_config();

  switch (g_mode) {
    case DemoMode::Benchmark:
      render_benchmark_mode(st, cfg);
      break;
    case DemoMode::Cube3D:
      render_cube3d_mode(st, cfg);
      break;
    case DemoMode::FullSweep:
      render_sweep_mode(st, cfg);
      break;
    case DemoMode::GameBoy: {
      uint8_t gb_mask = 0;
      if (millis() < g_serial_gb_expire_ms) {
        gb_mask |= g_serial_gb_mask;
      } else {
        // Gentle attract auto-start press every ~5 seconds so title screen enters gameplay!
        if ((g_frame_num % 180U) == 60U) {
          gb_mask |= GB_BTN_START;
        }
      }
      render_gameboy_mode(st, cfg, gb_mask);
      break;
    }
    case DemoMode::Mario2: {
      const bool btn_jump = (digitalRead(t5_hw::kPinBtn3) == LOW);
      const bool btn_act = (digitalRead(t5_hw::kPinBtnBoot) == LOW);
      const bool ser_jump = (millis() < g_serial_gb_expire_ms) && ((g_serial_gb_mask & 0x01U) != 0U);
      const bool ser_act = (millis() < g_serial_gb_expire_ms) && ((g_serial_gb_mask & 0x02U) != 0U);
      mario2_step_and_render(g_canvas, st.scan_fps, btn_jump || ser_jump, btn_act || ser_act);
      break;
    }
    default:
      break;
  }

  uint8_t *back = epd_video_get_backbuffer();
  mono_rotate_landscape_to_native(g_canvas, back);
  epd_video_submit(0, t5_hw::kNativeHeight);
  ++g_frame_num;
}
