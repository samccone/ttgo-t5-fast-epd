#include "mono_canvas.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

namespace {

const uint8_t kBayer4x4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

const uint8_t *glyph_for(char ch) {
  static const uint8_t kBlank[5] = {0x00, 0x00, 0x00, 0x00, 0x00};
  static const uint8_t kExclamation[5] = {0x00, 0x00, 0x5F, 0x00, 0x00};
  static const uint8_t kPercent[5] = {0x23, 0x13, 0x08, 0x64, 0x62};
  static const uint8_t kApostrophe[5] = {0x00, 0x05, 0x03, 0x00, 0x00};
  static const uint8_t kLeftParen[5] = {0x00, 0x1C, 0x22, 0x41, 0x00};
  static const uint8_t kRightParen[5] = {0x00, 0x41, 0x22, 0x1C, 0x00};
  static const uint8_t kPlus[5] = {0x08, 0x08, 0x3E, 0x08, 0x08};
  static const uint8_t kComma[5] = {0x00, 0x50, 0x30, 0x00, 0x00};
  static const uint8_t kDash[5] = {0x08, 0x08, 0x08, 0x08, 0x08};
  static const uint8_t kDot[5] = {0x00, 0x60, 0x60, 0x00, 0x00};
  static const uint8_t kSlash[5] = {0x20, 0x10, 0x08, 0x04, 0x02};
  static const uint8_t kColon[5] = {0x00, 0x36, 0x36, 0x00, 0x00};
  static const uint8_t kLess[5] = {0x08, 0x14, 0x22, 0x41, 0x00};
  static const uint8_t kEqual[5] = {0x14, 0x14, 0x14, 0x14, 0x14};
  static const uint8_t kGreater[5] = {0x00, 0x41, 0x22, 0x14, 0x08};
  static const uint8_t kQuestion[5] = {0x02, 0x01, 0x51, 0x09, 0x06};
  static const uint8_t kLeftBracket[5] = {0x00, 0x7F, 0x41, 0x41, 0x00};
  static const uint8_t kBackslash[5] = {0x02, 0x04, 0x08, 0x10, 0x20};
  static const uint8_t kRightBracket[5] = {0x00, 0x41, 0x41, 0x7F, 0x00};
  static const uint8_t kUnderscore[5] = {0x40, 0x40, 0x40, 0x40, 0x40};
  static const uint8_t kPipe[5] = {0x00, 0x00, 0x7F, 0x00, 0x00};
  static const uint8_t k0[5] = {0x3E, 0x51, 0x49, 0x45, 0x3E};
  static const uint8_t k1[5] = {0x00, 0x42, 0x7F, 0x40, 0x00};
  static const uint8_t k2[5] = {0x62, 0x51, 0x49, 0x49, 0x46};
  static const uint8_t k3[5] = {0x22, 0x49, 0x49, 0x49, 0x36};
  static const uint8_t k4[5] = {0x18, 0x14, 0x12, 0x7F, 0x10};
  static const uint8_t k5[5] = {0x2F, 0x49, 0x49, 0x49, 0x31};
  static const uint8_t k6[5] = {0x3E, 0x49, 0x49, 0x49, 0x32};
  static const uint8_t k7[5] = {0x01, 0x71, 0x09, 0x05, 0x03};
  static const uint8_t k8[5] = {0x36, 0x49, 0x49, 0x49, 0x36};
  static const uint8_t k9[5] = {0x26, 0x49, 0x49, 0x49, 0x3E};
  static const uint8_t kA[5] = {0x7E, 0x09, 0x09, 0x09, 0x7E};
  static const uint8_t kB[5] = {0x7F, 0x49, 0x49, 0x49, 0x36};
  static const uint8_t kC[5] = {0x3E, 0x41, 0x41, 0x41, 0x22};
  static const uint8_t kD[5] = {0x7F, 0x41, 0x41, 0x22, 0x1C};
  static const uint8_t kE[5] = {0x7F, 0x49, 0x49, 0x49, 0x41};
  static const uint8_t kF[5] = {0x7F, 0x09, 0x09, 0x09, 0x01};
  static const uint8_t kG[5] = {0x3E, 0x41, 0x49, 0x49, 0x7A};
  static const uint8_t kH[5] = {0x7F, 0x08, 0x08, 0x08, 0x7F};
  static const uint8_t kI[5] = {0x00, 0x41, 0x7F, 0x41, 0x00};
  static const uint8_t kJ[5] = {0x20, 0x40, 0x41, 0x3F, 0x01};
  static const uint8_t kK[5] = {0x7F, 0x08, 0x14, 0x22, 0x41};
  static const uint8_t kL[5] = {0x7F, 0x40, 0x40, 0x40, 0x40};
  static const uint8_t kM[5] = {0x7F, 0x02, 0x0C, 0x02, 0x7F};
  static const uint8_t kN[5] = {0x7F, 0x04, 0x08, 0x10, 0x7F};
  static const uint8_t kO[5] = {0x3E, 0x41, 0x41, 0x41, 0x3E};
  static const uint8_t kP[5] = {0x7F, 0x09, 0x09, 0x09, 0x06};
  static const uint8_t kQ[5] = {0x3E, 0x41, 0x51, 0x21, 0x5E};
  static const uint8_t kR[5] = {0x7F, 0x09, 0x19, 0x29, 0x46};
  static const uint8_t kS[5] = {0x26, 0x49, 0x49, 0x49, 0x32};
  static const uint8_t kT[5] = {0x01, 0x01, 0x7F, 0x01, 0x01};
  static const uint8_t kU[5] = {0x3F, 0x40, 0x40, 0x40, 0x3F};
  static const uint8_t kV[5] = {0x1F, 0x20, 0x40, 0x20, 0x1F};
  static const uint8_t kW[5] = {0x7F, 0x20, 0x18, 0x20, 0x7F};
  static const uint8_t kX[5] = {0x63, 0x14, 0x08, 0x14, 0x63};
  static const uint8_t kY[5] = {0x03, 0x04, 0x78, 0x04, 0x03};
  static const uint8_t kZ[5] = {0x61, 0x51, 0x49, 0x45, 0x43};

  switch (toupper(static_cast<unsigned char>(ch))) {
    case '!': return kExclamation;
    case '%': return kPercent;
    case '\'': return kApostrophe;
    case '(': return kLeftParen;
    case ')': return kRightParen;
    case '+': return kPlus;
    case ',': return kComma;
    case '-': return kDash;
    case '.': return kDot;
    case '/': return kSlash;
    case ':': return kColon;
    case '<': return kLess;
    case '=': return kEqual;
    case '>': return kGreater;
    case '?': return kQuestion;
    case '0': return k0;
    case '1': return k1;
    case '2': return k2;
    case '3': return k3;
    case '4': return k4;
    case '5': return k5;
    case '6': return k6;
    case '7': return k7;
    case '8': return k8;
    case '9': return k9;
    case 'A': return kA;
    case 'B': return kB;
    case 'C': return kC;
    case 'D': return kD;
    case 'E': return kE;
    case 'F': return kF;
    case 'G': return kG;
    case 'H': return kH;
    case 'I': return kI;
    case 'J': return kJ;
    case 'K': return kK;
    case 'L': return kL;
    case 'M': return kM;
    case 'N': return kN;
    case 'O': return kO;
    case 'P': return kP;
    case 'Q': return kQ;
    case 'R': return kR;
    case 'S': return kS;
    case 'T': return kT;
    case 'U': return kU;
    case 'V': return kV;
    case 'W': return kW;
    case 'X': return kX;
    case 'Y': return kY;
    case 'Z': return kZ;
    case '[': return kLeftBracket;
    case '\\': return kBackslash;
    case ']': return kRightBracket;
    case '_': return kUnderscore;
    case '|': return kPipe;
    default: return kBlank;
  }
}

}  // namespace

void mono_clear(uint8_t *buffer, size_t size, bool white) {
  if (!buffer || size == 0U) return;
  memset(buffer, white ? 0xFF : 0x00, size);
}

void mono_put_pixel(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    bool white) {
  if (!buffer || x < 0 || y < 0 || x >= width || y >= height) return;
  const size_t offset = static_cast<size_t>(y) * pitch_bytes + static_cast<size_t>(x >> 3);
  const uint8_t mask = static_cast<uint8_t>(0x80U >> (x & 7));
  if (white) {
    buffer[offset] |= mask;
  } else {
    buffer[offset] &= static_cast<uint8_t>(~mask);
  }
}

void mono_put_gray_pixel(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    uint8_t luma) {
  if (!buffer || x < 0 || y < 0 || x >= width || y >= height) return;
  const uint8_t thresh = static_cast<uint8_t>(kBayer4x4[y & 3][x & 3] * 16U + 8U);
  mono_put_pixel(buffer, pitch_bytes, width, height, x, y, luma >= thresh);
}

bool mono_bayer2x2_shade_is_white(uint8_t shade, uint16_t x, uint16_t y) {
  static const uint8_t kBayer2x2[2][2] = {{0U, 2U}, {3U, 1U}};
  const uint8_t rank = kBayer2x2[y & 1U][x & 1U];
  switch (shade & 0x03U) {
    case 0U: return true;
    case 1U: return rank != 3U;
    case 2U: return rank == 0U;
    default: return false;
  }
}

void mono_fill_rect(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    int rect_width,
    int rect_height,
    bool white) {
  if (!buffer || rect_width <= 0 || rect_height <= 0) return;
  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = (x + rect_width > width) ? width : (x + rect_width);
  int y1 = (y + rect_height > height) ? height : (y + rect_height);
  if (x0 >= x1 || y0 >= y1) return;

  for (int py = y0; py < y1; ++py) {
    uint8_t *row = buffer + static_cast<size_t>(py) * pitch_bytes;
    int px = x0;
    // Byte-aligned fast path
    while (px < x1 && (px & 7) != 0) {
      const uint8_t mask = static_cast<uint8_t>(0x80U >> (px & 7));
      if (white) row[px >> 3] |= mask;
      else row[px >> 3] &= static_cast<uint8_t>(~mask);
      ++px;
    }
    while (px + 8 <= x1) {
      row[px >> 3] = white ? 0xFFU : 0x00U;
      px += 8;
    }
    while (px < x1) {
      const uint8_t mask = static_cast<uint8_t>(0x80U >> (px & 7));
      if (white) row[px >> 3] |= mask;
      else row[px >> 3] &= static_cast<uint8_t>(~mask);
      ++px;
    }
  }
}

void mono_fill_dither_rect(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    int rect_width,
    int rect_height,
    uint8_t luma) {
  for (int py = y; py < y + rect_height; ++py) {
    for (int px = x; px < x + rect_width; ++px) {
      mono_put_gray_pixel(buffer, pitch_bytes, width, height, px, py, luma);
    }
  }
}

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
    bool white) {
  mono_fill_rect(buffer, pitch_bytes, width, height, x, y, rect_width, thickness, white);
  mono_fill_rect(buffer, pitch_bytes, width, height, x, y + rect_height - thickness, rect_width, thickness, white);
  mono_fill_rect(buffer, pitch_bytes, width, height, x, y, thickness, rect_height, white);
  mono_fill_rect(buffer, pitch_bytes, width, height, x + rect_width - thickness, y, thickness, rect_height, white);
}

void mono_draw_line(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x0,
    int y0,
    int x1,
    int y1,
    bool white) {
  int dx = abs(x1 - x0);
  int sx = (x0 < x1) ? 1 : -1;
  int dy = -abs(y1 - y0);
  int sy = (y0 < y1) ? 1 : -1;
  int err = dx + dy;
  while (true) {
    mono_put_pixel(buffer, pitch_bytes, width, height, x0, y0, white);
    if (x0 == x1 && y0 == y1) break;
    const int e2 = err * 2;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

void mono_draw_circle(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int cx,
    int cy,
    int radius,
    bool white) {
  if (radius < 0) return;
  int x = radius;
  int y = 0;
  int err = 1 - x;
  while (x >= y) {
    mono_put_pixel(buffer, pitch_bytes, width, height, cx + x, cy + y, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx + y, cy + x, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx - y, cy + x, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx - x, cy + y, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx - x, cy - y, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx - y, cy - x, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx + y, cy - x, white);
    mono_put_pixel(buffer, pitch_bytes, width, height, cx + x, cy - y, white);
    ++y;
    if (err < 0) {
      err += 2 * y + 1;
    } else {
      --x;
      err += 2 * (y - x) + 1;
    }
  }
}

void mono_fill_circle(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int cx,
    int cy,
    int radius,
    bool white) {
  if (radius < 0) return;
  int x = radius;
  int y = 0;
  int err = 1 - x;
  while (x >= y) {
    mono_fill_rect(buffer, pitch_bytes, width, height, cx - x, cy + y, 2 * x + 1, 1, white);
    mono_fill_rect(buffer, pitch_bytes, width, height, cx - x, cy - y, 2 * x + 1, 1, white);
    mono_fill_rect(buffer, pitch_bytes, width, height, cx - y, cy + x, 2 * y + 1, 1, white);
    mono_fill_rect(buffer, pitch_bytes, width, height, cx - y, cy - x, 2 * y + 1, 1, white);
    ++y;
    if (err < 0) {
      err += 2 * y + 1;
    } else {
      --x;
      err += 2 * (y - x) + 1;
    }
  }
}

void mono_draw_text(
    uint8_t *buffer,
    uint16_t pitch_bytes,
    uint16_t width,
    uint16_t height,
    int x,
    int y,
    const char *text,
    uint8_t scale,
    bool white) {
  if (!buffer || !text || scale == 0U) return;
  int cursor_x = x;
  for (size_t i = 0; text[i] != '\0'; ++i) {
    const uint8_t *glyph = glyph_for(text[i]);
    for (int col = 0; col < 5; ++col) {
      const uint8_t bits = glyph[col];
      for (int row = 0; row < 7; ++row) {
        if ((bits & (1U << row)) != 0U) {
          mono_fill_rect(
              buffer, pitch_bytes, width, height,
              cursor_x + col * scale, y + row * scale,
              scale, scale, white);
        }
      }
    }
    cursor_x += 6 * scale;
  }
}

// Fast 8x8 bit-matrix transpose: rotates 296x128 landscape -> 128x296 native
// Logical (lx, ly) maps to native (nx = 127 - ly, ny = lx) so USB port is on left/right cleanly.
void mono_rotate_landscape_to_native(
    const uint8_t *landscape_296x128,
    uint8_t *native_128x296) {
  // Process 8x8 tiles: 37 horizontal tiles (x = 0..295) x 16 vertical tiles (y = 0..127)
  // Native pitch = 16 bytes (nx = 0..127 -> byte bx = 0..15).
  // Landscape pitch = 37 bytes (lx = 0..295 -> byte tx = 0..36).
  for (int tx = 0; tx < 37; ++tx) {
    const int ny_base = tx * 8;
    for (int ty = 0; ty < 16; ++ty) {
      // Load 8x8 tile from landscape rows (ty*8 .. ty*8+7), byte column tx
      const int ly_base = ty * 8;
      uint8_t src[8];
      for (int r = 0; r < 8; ++r) {
        src[r] = landscape_296x128[(ly_base + r) * 37 + tx];
      }
      // Native byte column for ly in [ly_base..ly_base+7] with nx = 127 - ly:
      // nx ranges from (127 - (ly_base+7)) .. (127 - ly_base), which is exact byte (15 - ty)!
      const int nx_byte = 15 - ty;
      // Within native byte nx_byte, bit 7 (MSB) is smallest nx = (127 - (ly_base + 7)),
      // i.e. r = 7 goes to bit 7, r = 0 goes to bit 0!
      // And native row ny = ny_base + c corresponds to landscape bit (7 - c) in src[r]!
      for (int c = 0; c < 8; ++c) {
        const uint8_t shift = static_cast<uint8_t>(7 - c);
        uint8_t out =
            static_cast<uint8_t>((((src[7] >> shift) & 1U) << 7) |
                                 (((src[6] >> shift) & 1U) << 6) |
                                 (((src[5] >> shift) & 1U) << 5) |
                                 (((src[4] >> shift) & 1U) << 4) |
                                 (((src[3] >> shift) & 1U) << 3) |
                                 (((src[2] >> shift) & 1U) << 2) |
                                 (((src[1] >> shift) & 1U) << 1) |
                                 (((src[0] >> shift) & 1U) << 0));
        native_128x296[(ny_base + c) * 16 + nx_byte] = out;
      }
    }
  }
}
