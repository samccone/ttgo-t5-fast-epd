#pragma once

#include <stdbool.h>
#include <stdint.h>

// Joypad bitmask (active HIGH: 1 = pressed)
enum GbButtonMask : uint8_t {
  GB_BTN_A      = 0x01,
  GB_BTN_B      = 0x02,
  GB_BTN_SELECT = 0x04,
  GB_BTN_START  = 0x08,
  GB_BTN_RIGHT  = 0x10,
  GB_BTN_LEFT   = 0x20,
  GB_BTN_UP     = 0x40,
  GB_BTN_DOWN   = 0x80,
};

bool gb_runner_init();
void gb_runner_reset();
// Runs one emulated DMG frame and renders it with 2x2 Bayer dithering into the
// target 296x128 landscape 1bpp canvas at offset (dst_x, dst_y) with 160x128 viewport.
void gb_runner_step(
    uint8_t input_mask,
    uint8_t *landscape_canvas_296x128,
    uint16_t dst_x,
    bool render_video);
const char *gb_runner_rom_title();
