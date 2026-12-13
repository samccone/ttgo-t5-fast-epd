#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1bpp logical canvas helpers (bit 1 = white, bit 0 = black), ported from
// T5S3-GameBoy's mono_canvas with added Bayer ordered dithering and fast
// landscape -> native panel rotation.

void mono_clear(uint8_t *buffer, size_t size, bool white);

void mono_put_pixel(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    bool white);

// Ordered 4x4 Bayer dithered pixel (luma 0 = black .. 255 = white).
void mono_put_gray_pixel(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    uint8_t luma);

// Exact 2x2 Bayer 4-shade dither from T5S3-GameBoy (shade 0=white..3=black).
bool mono_bayer2x2_shade_is_white(uint8_t shade, uint16_t x, uint16_t y);

void mono_fill_rect(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    int rect_width,
    int rect_height,
    bool white);

void mono_fill_dither_rect(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    int rect_width,
    int rect_height,
    uint8_t luma);

void mono_draw_frame(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    int rect_width,
    int rect_height,
    int thickness,
    bool white);

void mono_draw_line(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x0,
    int y0,
    int x1,
    int y1,
    bool white);

void mono_draw_circle(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int center_x,
    int center_y,
    int radius,
    bool white);

void mono_fill_circle(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int center_x,
    int center_y,
    int radius,
    bool white);

void mono_draw_text(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    const char *text,
    uint8_t scale,
    bool white);

// Fast 90-degree rotation from logical landscape (296 x 128, pitch 37)
// into native IL0373 portrait panel layout (128 x 296, pitch 16).
// Bit polarity preserved: 1 = white, 0 = black.
void mono_rotate_landscape_to_native(
    const uint8_t *landscape_296x128,
    uint8_t *native_128x296);

#ifdef __cplusplus
}
#endif
