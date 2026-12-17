#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum class EpdSpeedProfile : uint8_t {
  Hyper = 0,  // 168Hz 1F direct-drive (~48.8 FPS max speed showcase!)
  Sonic = 1,  // 196Hz VCOM-2x +-30V 1F/2F (~35.4 FPS ultra-fast action!)
  Turbo = 2,  // 196Hz Fractional +-30V/+15V 4F (~29.8 FPS crisp ~30 FPS!)
  Game  = 3,  // 196Hz Fractional +-30V/+15V 5F (~25.9 FPS DEFAULT: zero-ghost 26 FPS!)
  Crisp = 4,  // 168Hz Fractional +-30V/+15V 5F (~22.4 FPS zero-ghost ink-on-paper!)
  Sharp = 5,  // 147Hz Fractional +-30V/+15V 5F (~19.7 FPS LCD-clean pitch black!)
  Count = 6,
};

struct EpdTuneConfig {
  const char *name;
  uint8_t pll;           // 0x31=138Hz (full TFT saturation!), 0x3A=98Hz, 0x39=196Hz
  uint8_t tcon;          // 0x00=5.3us dead-time (unlocks 138Hz full charge!)
  uint8_t lut_frames;    // LUT pulse frames per scan pass (1..32)
  uint8_t black_passes;  // T5S3-GameBoy style multi-pass count for ->black (1..7)
  uint8_t white_passes;  // T5S3-GameBoy style multi-pass count for ->white (1..7)
  uint8_t vdh;           // 0x3F = max silicon VDH/VDL drive
  uint8_t vdl;           // 0x3F = max silicon VDH/VDL drive
  int16_t vcom_dc;       // -1 = keep factory OTP VCOM, else 0x00..0x3F (-0.1V..-3.25V)
  uint8_t btst;          // 0x37 = high-strength booster for sustained animation
  uint8_t cdi;           // 0x50 CDI register (0xD7=floating border, 0x97=white border)
  uint8_t bb_hold;       // Frames of VDH black-hold in BB LUT (0=GND/zero-drive)
  uint8_t ww_hold;       // Frames of VDL white-hold in WW LUT (0=GND/zero-drive)
  uint8_t lut_mode;      // 0=classic VCOM_DC, 1=VCOM 2x diff, 2=VCOM 2x+scrub, 3=VCOM 2x+WW2x, 4=VCOM 2x direct, 5=VCOM 2x+shake
  uint8_t wb_frames;     // Override WB (white->black) phase frames (0 = use lut_frames)
  uint8_t bw_frames;     // Override BW (black->white) phase frames (0 = use lut_frames)
  uint32_t spi_hz;       // 4MHz..20MHz (20MHz = verified IL0373 max)
  bool partial_window;   // Use 0x90/0x91 partial window DMA for dirty bbox
};

struct EpdVideoStats {
  float scan_fps;
  float submit_fps;
  uint32_t avg_busy_us;
  uint32_t avg_spi_us;
  uint32_t avg_pack_us;
  uint32_t avg_frame_us;
  uint32_t last_dirty_rows;
  uint32_t last_dirty_bytes;
  uint32_t total_scans;
  uint32_t total_submits;
  bool powered_on;
};

bool epd_video_init();
bool epd_video_start();
void epd_video_shutdown();

// Double-buffered native 128x296 1bpp framebuffer (bit 1 = white, bit 0 = black)
uint8_t *epd_video_get_backbuffer();
size_t epd_video_get_backbuffer_size();

// Non-blocking submit (T5S3-GameBoy style): queues backbuffer flip for Core 1 scan task.
// dirty_y / dirty_height are in NATIVE rows (0..295); pass (0, 296) for full screen.
bool epd_video_submit(uint16_t dirty_y, uint16_t dirty_height);
// Blocking flip: waits until Core 1 accepts the new frame.
void epd_video_flip(uint16_t dirty_y, uint16_t dirty_height);

bool epd_video_can_submit();
bool epd_video_is_driving();
uint32_t epd_video_get_vsync_count();

// Charge-balanced full panel clean (Black->White->Black->White) to eliminate
// ghosting and any yellow-pigment drift on the 3-color panel.
void epd_video_clean();

// Deep 50Hz full-panel wipe followed by pitch-black crisp B/W static print,
// then restores the active fast/partial config and syncs internal state so
// subsequent partial-window updates only redraw changing pixels.
void epd_video_present_crisp_bw(const uint8_t *native_128x296);

// Datasheet-grounded +-11V (V_gs=-5V hard TFT cutoff) full-SRAM differential
// B/W partial presenter for Weather mode: drives ONLY pixels where OLD != NEW
// (LUT_WW=0V GND, LUT_BB=0V GND, flat VCOM_DC, active 0V gate clamp across all
// 296 gates, pulsed WB black to prevent 3-color yellow wake-up, continuous BW
// white erase). Eliminates horizontal source-line subthreshold fade & SRAM desync.
void epd_video_present_weather_diff(const uint8_t *native_128x296);

// Present a 3-color Black/White/Yellow frame (bit 0 = ink, bit 1 = white in both planes).
// use_otp=true uses factory 33s OTP waveform; use_otp=false uses custom fast ~1.8s 3C waveform.
void epd_video_present_3color(
    const uint8_t *bw_native_128x296,
    const uint8_t *yellow_native_128x296,
    bool use_otp);

// Draw a 6-column visual contrast vs speed calibration ladder (300ms down to 22msx7)
// directly onto the screen so true optical contrast at every speed is immediately visible.
void epd_video_run_visual_ladder();

// Deep IL0373 silicon register probe: sweeps PLL M/N, CDI, PSR, TSE, PFS, TRES, ST_XON/CHV,
// VCOM_VG, and SPI-during-BUSY to uncover every hardware speed/overhead optimization.
void epd_video_run_silicon_probe();

// Live runtime profile & parameter tuning (thread-safe, applied on next scan tick)
void epd_video_set_profile(EpdSpeedProfile profile);
EpdSpeedProfile epd_video_get_profile();
EpdTuneConfig epd_video_get_config();
void epd_video_set_custom(const EpdTuneConfig &cfg);

EpdVideoStats epd_video_get_stats();
const char *epd_video_profile_name(EpdSpeedProfile profile);
const char *epd_video_chip_info();
