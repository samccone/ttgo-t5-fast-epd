#include "gb_runner.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <string.h>

#include "board_pins.h"
#include "maxpirate_rom.h"
#include "mono_canvas.h"

#define ENABLE_SOUND 0
#define ENABLE_LCD 1
#include "peanut_gb.h"

namespace {

struct GbContext {
  struct gb_s gb;
  uint8_t cart_ram[8192];
  uint8_t *canvas;
  uint16_t dst_x;
  bool render_enabled;
  char title[17];
};

GbContext *g_ctx = nullptr;

uint8_t gb_rom_read(struct gb_s *gb, const uint_fast32_t addr) {
  (void)gb;
  if (addr < kMaxPirateRomSize) {
    return kMaxPirateRomData[addr];
  }
  return 0xFFU;
}

uint8_t gb_cart_ram_read(struct gb_s *gb, const uint_fast32_t addr) {
  auto *ctx = static_cast<GbContext *>(gb->direct.priv);
  return (addr < sizeof(ctx->cart_ram)) ? ctx->cart_ram[addr] : 0xFFU;
}

void gb_cart_ram_write(struct gb_s *gb, const uint_fast32_t addr, const uint8_t val) {
  auto *ctx = static_cast<GbContext *>(gb->direct.priv);
  if (addr < sizeof(ctx->cart_ram)) {
    ctx->cart_ram[addr] = val;
  }
}

void gb_error_handler(struct gb_s *gb, const enum gb_error_e err, const uint16_t val) {
  (void)gb;
  Serial.printf("[GB] error=%d addr=0x%04X\n", static_cast<int>(err), val);
}

// Render 160x144 DMG line into 160x128 slice of 296x128 landscape canvas
// using T5S3-GameBoy's exact 2x2 Bayer ordered dithering!
void gb_lcd_draw_line(struct gb_s *gb, const uint8_t *pixels, const uint_fast8_t line) {
  auto *ctx = static_cast<GbContext *>(gb->direct.priv);
  if (!ctx || !ctx->render_enabled || !ctx->canvas) return;
  if (line >= 144U) return;

  // Map 144 DMG rows cleanly into 128 display rows: y = (line * 128) / 144 = (line * 8) / 9
  // Skip every 9th line slightly or overwrite cleanly (144->128 nearest-neighbor).
  const uint16_t dst_y = static_cast<uint16_t>((static_cast<uint32_t>(line) * 128U) / 144U);
  if (dst_y >= t5_hw::kLogicalHeight) return;

  // Fast byte-aligned 1bpp Bayer packing (dst_x is multiple of 8 for max speed!)
  uint8_t *row = ctx->canvas + static_cast<size_t>(dst_y) * t5_hw::kLogicalPitch;
  const uint16_t x_byte_base = ctx->dst_x >> 3;
  for (uint16_t bx = 0; bx < 20U; ++bx) {  // 20 * 8 = 160 pixels
    const uint16_t sx = bx * 8U;
    uint8_t packed = 0;
    for (uint8_t bit = 0; bit < 8U; ++bit) {
      // Peanut-GB shade bits 1..0: 0 = darkest? Wait: check DMG palette:
      // In Peanut-GB: 0=white, 1=light gray, 2=dark gray, 3=black!
      const uint8_t shade = pixels[sx + bit] & 0x03U;
      if (mono_bayer2x2_shade_is_white(shade, sx + bit, dst_y)) {
        packed |= static_cast<uint8_t>(0x80U >> bit);
      }
    }
    row[x_byte_base + bx] = packed;
  }
}

}  // namespace

bool gb_runner_init() {
  if (g_ctx != nullptr) return true;
  g_ctx = static_cast<GbContext *>(heap_caps_calloc(1, sizeof(GbContext), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!g_ctx) return false;

  enum gb_init_error_e rc = gb_init(
      &g_ctx->gb,
      gb_rom_read,
      gb_cart_ram_read,
      gb_cart_ram_write,
      gb_error_handler,
      g_ctx);
  if (rc != GB_INIT_NO_ERROR) {
    Serial.printf("[GB] gb_init failed: %d\n", static_cast<int>(rc));
    heap_caps_free(g_ctx);
    g_ctx = nullptr;
    return false;
  }

  gb_init_lcd(&g_ctx->gb, gb_lcd_draw_line);
  gb_get_rom_name(&g_ctx->gb, g_ctx->title);

  // Fast-forward past the initial blank Game Boy boot/splash fade-in (~8s -> 90ms at 240MHz!)
  // and press START + A so switching into Game Boy mode lands immediately in live gameplay!
  g_ctx->render_enabled = false;
  g_ctx->gb.direct.frame_skip = 1;
  for (int i = 0; i < 650; ++i) {
    uint8_t mask = 0;
    if (i >= 280 && i < 298) mask = GB_BTN_START;
    else if (i >= 400 && i < 418) mask = GB_BTN_START;
    else if (i >= 520 && i < 538) mask = GB_BTN_A;
    else if (i >= 580 && i < 598) mask = GB_BTN_START;
    g_ctx->gb.direct.joypad = static_cast<uint8_t>(~mask);
    gb_run_frame(&g_ctx->gb);
  }
  return true;
}

void gb_runner_reset() {
  if (!g_ctx) return;
  gb_reset(&g_ctx->gb);
}

void gb_runner_step(
    uint8_t input_mask,
    uint8_t *landscape_canvas_296x128,
    uint16_t dst_x,
    bool render_video) {
  if (!g_ctx) return;
  // Peanut-GB joypad bits are active LOW (0 = pressed, 1 = released)
  g_ctx->gb.direct.joypad = static_cast<uint8_t>(~input_mask);
  g_ctx->canvas = landscape_canvas_296x128;
  g_ctx->dst_x = static_cast<uint16_t>(dst_x & ~7U);
  g_ctx->render_enabled = render_video;
  g_ctx->gb.direct.frame_skip = render_video ? 0 : 1;
  gb_run_frame(&g_ctx->gb);
}

const char *gb_runner_rom_title() {
  return (g_ctx && g_ctx->title[0]) ? g_ctx->title : "NONE";
}
