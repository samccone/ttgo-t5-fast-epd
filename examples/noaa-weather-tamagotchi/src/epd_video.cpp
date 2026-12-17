#include "epd_video.h"

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

#include "board_pins.h"
#include "mono_canvas.h"

namespace {

constexpr const char *kTag = "epd_video";
constexpr uint16_t kW = t5_hw::kNativeWidth;       // 128
constexpr uint16_t kH = t5_hw::kNativeHeight;      // 296
constexpr uint16_t kPitch = t5_hw::kNativePitch;   // 16 bytes
constexpr size_t kFrameBytes = t5_hw::kNativeBufBytes;  // 4736 bytes
// 2 pixels per byte: high nibble = even pixel, low nibble = odd pixel.
// Each nibble: bit3 = target_white (1=white, 0=black), bits2..0 = remaining passes (0..7).
constexpr size_t kStateRowBytes = kW / 2U;         // 64 bytes/row
constexpr size_t kStateBytes = static_cast<size_t>(kH) * kStateRowBytes;  // 18,944 bytes
constexpr int64_t kIdlePowerOffUs = 8000000LL;     // Keep HV rails steady during 3s anim (no PON/POF yellow kick!)

// 6 webcam-video-verified ZERO-GHOSTING FRACTIONAL +-30V/+15V profiles for WFT0290CZ10 (IL0373).
// Empirically discovered via silicon deep probe + parallel dual-board webcam A/B video sweeps:
//   - Fractional Sub-Voltage VCOM-2x (lut_mode=8):
//       Phase 0 (bwF, VCOM=+15V): White pixels driven at -30V (instant snow-white erase!).
//       Phase 1 (wbF + bbH, VCOM=-15V): Black pixels kicked by +30V for wbF, then gently
//       finished at +15V (00=GND) for bbH -> full pitch-black saturation WITHOUT over-packing!
//   - Exact silicon PLL frequencies measured on hardware:
//       0x39 = 195.8 Hz (5.11ms/F), 0x31 = 167.8 Hz (5.96ms/F), 0x29 = 146.8 Hz (6.81ms/F).
//   - Single-plane 0x13 full-frame DMA @ 20.0 MHz: 1.95ms SPI, ~31us CPU pack, zero sidebar fade!
const EpdTuneConfig kProfiles[static_cast<uint8_t>(EpdSpeedProfile::Count)] = {
    // name,    pll,  tcon, f,  bP, wP, vdh,  vdl,  vcom, btst, cdi,  bbH, wwH, lm, wbF, bwF, spi_hz,   partial
    {"HYPER",  0x31, 0x00,  1,  7,  7, 0x3F, 0x3F, 0x12, 0x37, 0xD7, 1,   1,   0,  0,   0,   20000000, true},
    {"SONIC",  0x39, 0x00,  3,  5,  6, 0x3F, 0x3F, 0x28, 0x37, 0xD7, 3,   3,   4,  1,   2,   20000000, false},
    {"TURBO",  0x39, 0x00,  4,  5,  6, 0x3F, 0x3F, 0x14, 0x37, 0xD7, 1,   0,   8,  1,   2,   20000000, false},
    {"GAME",   0x39, 0x00,  5,  4,  5, 0x3F, 0x3F, 0x24, 0x37, 0xD7, 1,   0,   8,  1,   3,   20000000, false},
    {"CRISP",  0x31, 0x00,  5,  4,  5, 0x3F, 0x3F, 0x20, 0x37, 0xD7, 1,   0,   8,  1,   3,   20000000, false},
    {"SHARP",  0x3A, 0x00,  6,  3,  4, 0x3F, 0x3F, 0x18, 0x37, 0xD7, 6,   6,   4,  2,   4,   20000000, false},
};

// Lookup table mapping 8 target bits -> settled 32-bit state word (rem=0, dir=bits)
// Byte 0 (LSB of uint32_t on little-endian ESP32): bits 7 & 6 of target
// Byte 1: bits 5 & 4, Byte 2: bits 3 & 2, Byte 3: bits 1 & 0
uint32_t g_settled_state_lut[256];

spi_device_handle_t g_spi = nullptr;
uint32_t g_current_spi_hz = 0;

TaskHandle_t g_scan_task = nullptr;
TaskHandle_t g_flip_waiter = nullptr;
TaskHandle_t g_sync_waiter = nullptr;
portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;

uint8_t *g_buffers[2] = {nullptr, nullptr};
uint8_t *g_prev_frame = nullptr;
uint8_t *g_state_buf = nullptr;
uint8_t *g_dma_old = nullptr;
uint8_t *g_dma_new = nullptr;
// Pre-staged compact DMA buffers built DURING BUSY wait so SPI fires with zero copy overhead!
uint8_t *g_stage_old = nullptr;
uint8_t *g_stage_new = nullptr;

uint8_t g_row_active[kH] = {0};
uint8_t g_row_dirty_ram[kH] = {0};

volatile bool g_initialized = false;
volatile bool g_running = false;
volatile bool g_flip_req = false;
volatile bool g_drive_pending = false;
volatile bool g_clean_req = false;
volatile bool g_config_dirty = false;
volatile bool g_three_color_req = false;
volatile bool g_three_color_otp = false;
volatile bool g_crisp_bw_req = false;
volatile bool g_weather_diff_req = false;
volatile bool g_ladder_req = false;
volatile bool g_probe_req = false;
const uint8_t *g_three_color_bw = nullptr;
const uint8_t *g_three_color_ylw = nullptr;
const uint8_t *g_crisp_bw_frame = nullptr;

volatile uint8_t g_front_index = 0;
volatile uint32_t g_vsync_count = 0;
volatile uint32_t g_submit_count = 0;
uint16_t g_pending_dirty_start = 0;
uint16_t g_pending_dirty_end = kH - 1;

EpdSpeedProfile g_profile = EpdSpeedProfile::Crisp;
EpdTuneConfig g_cfg = kProfiles[static_cast<uint8_t>(EpdSpeedProfile::Crisp)];
EpdVideoStats g_stats = {};

bool g_panel_powered = false;
int64_t g_last_activity_us = 0;
char g_chip_info_str[128] = "unprobed";

inline void cs_low()  { gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinCs), 0); }
inline void cs_high() { gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinCs), 1); }
inline void dc_cmd()  { gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinDc), 0); }
inline void dc_data() { gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinDc), 1); }
inline bool is_busy() { return gpio_get_level(static_cast<gpio_num_t>(t5_hw::kPinBusy)) == 0; }

void IRAM_ATTR busy_rising_isr(void *arg) {
  (void)arg;
  TaskHandle_t task = g_scan_task;
  if (task != nullptr) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(task, &woken);
    if (woken == pdTRUE) {
      portYIELD_FROM_ISR();
    }
  }
}

void build_settled_state_lut() {
  for (uint32_t b = 0; b < 256U; ++b) {
    uint8_t s0 = static_cast<uint8_t>(((b & 0x80U) ? 0x80U : 0U) | ((b & 0x40U) ? 0x08U : 0U));
    uint8_t s1 = static_cast<uint8_t>(((b & 0x20U) ? 0x80U : 0U) | ((b & 0x10U) ? 0x08U : 0U));
    uint8_t s2 = static_cast<uint8_t>(((b & 0x08U) ? 0x80U : 0U) | ((b & 0x04U) ? 0x08U : 0U));
    uint8_t s3 = static_cast<uint8_t>(((b & 0x02U) ? 0x80U : 0U) | ((b & 0x01U) ? 0x08U : 0U));
    g_settled_state_lut[b] = static_cast<uint32_t>(s0) |
                             (static_cast<uint32_t>(s1) << 8) |
                             (static_cast<uint32_t>(s2) << 16) |
                             (static_cast<uint32_t>(s3) << 24);
  }
}

bool init_spi_bus(uint32_t hz) {
  if (g_spi != nullptr && g_current_spi_hz == hz) {
    return true;
  }
  if (g_spi != nullptr) {
    spi_bus_remove_device(g_spi);
    spi_bus_free(VSPI_HOST);
    g_spi = nullptr;
  }

  spi_bus_config_t buscfg = {};
  buscfg.mosi_io_num = t5_hw::kPinMosi;
  buscfg.miso_io_num = -1;
  buscfg.sclk_io_num = t5_hw::kPinSclk;
  buscfg.quadwp_io_num = -1;
  buscfg.quadhd_io_num = -1;
  buscfg.max_transfer_sz = kFrameBytes + 64;
  if (spi_bus_initialize(VSPI_HOST, &buscfg, SPI_DMA_CH_AUTO) != ESP_OK) {
    return false;
  }

  spi_device_interface_config_t devcfg = {};
  devcfg.clock_speed_hz = static_cast<int>(hz);
  devcfg.mode = 0;
  devcfg.spics_io_num = -1;
  devcfg.queue_size = 4;
  if (spi_bus_add_device(VSPI_HOST, &devcfg, &g_spi) != ESP_OK) {
    return false;
  }

  g_current_spi_hz = hz;
  return true;
}

void spi_tx(const uint8_t *data, size_t len) {
  if (len == 0U) return;
  spi_transaction_t t = {};
  t.length = len * 8U;
  if (len <= 4U) {
    t.flags = SPI_TRANS_USE_TXDATA;
    memcpy(t.tx_data, data, len);
  } else if (esp_ptr_dma_capable(data) && (reinterpret_cast<uintptr_t>(data) & 3U) == 0U) {
    t.tx_buffer = data;
  } else {
    static uint8_t *s_small_dma = nullptr;
    if (!s_small_dma) {
      s_small_dma = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_DMA));
    }
    size_t n = (len <= kFrameBytes) ? len : kFrameBytes;
    memcpy(s_small_dma, data, n);
    t.tx_buffer = s_small_dma;
  }
  spi_device_polling_transmit(g_spi, &t);
}

void epd_cmd(uint8_t cmd, const uint8_t *data = nullptr, size_t len = 0) {
  cs_low();
  dc_cmd();
  spi_tx(&cmd, 1);
  if (data != nullptr && len > 0U) {
    dc_data();
    spi_tx(data, len);
  }
  cs_high();
}

void epd_cmd1(uint8_t cmd, uint8_t d0) {
  epd_cmd(cmd, &d0, 1);
}

// Interrupt-driven zero-CPU-burn wait for EPD_BUSY HIGH (<10us wakeup latency!)
uint32_t wait_ready_us(uint32_t timeout_ms = 5000) {
  const int64_t t0 = esp_timer_get_time();
  if (!is_busy()) {
    return 0U;
  }
  // Clear any stale notification before checking pin again
  (void)ulTaskNotifyTake(pdTRUE, 0);
  const int64_t limit = t0 + static_cast<int64_t>(timeout_ms) * 1000LL;
  while (is_busy()) {
    const int64_t rem_us = limit - esp_timer_get_time();
    if (rem_us <= 0) {
      ESP_LOGW(kTag, "BUSY timeout (%lu ms)", static_cast<unsigned long>(timeout_ms));
      break;
    }
    TickType_t wait_ticks = pdMS_TO_TICKS(static_cast<uint32_t>(rem_us / 1000LL));
    if (wait_ticks == 0) wait_ticks = 1;
    (void)ulTaskNotifyTake(pdTRUE, wait_ticks);
  }
  return static_cast<uint32_t>(esp_timer_get_time() - t0);
}

void epd_hw_reset() {
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinRst), 0);
  vTaskDelay(pdMS_TO_TICKS(10));
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinRst), 1);
  vTaskDelay(pdMS_TO_TICKS(10));
}

// Non-destructive 4-wire SPI bit-bang register read (before VSPI claims pins)
// per IL0373 datasheet Page 26 ("4-wire Serial Interface - BS=0").
void bitbang_write_byte(uint8_t v) {
  for (int b = 7; b >= 0; --b) {
    gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinMosi), (v >> b) & 1U);
    ets_delay_us(1);
    gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 1);
    ets_delay_us(1);
    gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 0);
  }
}

void bitbang_read_reg(uint8_t reg, uint8_t *out, size_t len) {
  gpio_set_direction(static_cast<gpio_num_t>(t5_hw::kPinMosi), GPIO_MODE_OUTPUT);
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 0);
  cs_low();
  dc_cmd();
  ets_delay_us(1);
  bitbang_write_byte(reg);
  if (len > 0U) {
    dc_data();
    gpio_set_direction(static_cast<gpio_num_t>(t5_hw::kPinMosi), GPIO_MODE_INPUT);
    ets_delay_us(1);
    for (size_t i = 0; i < len; ++i) {
      uint8_t val = 0;
      for (int b = 7; b >= 0; --b) {
        gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 1);
        ets_delay_us(1);
        if (gpio_get_level(static_cast<gpio_num_t>(t5_hw::kPinMosi))) {
          val |= static_cast<uint8_t>(1U << b);
        }
        gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 0);
        ets_delay_us(1);
      }
      out[i] = val;
    }
    gpio_set_direction(static_cast<gpio_num_t>(t5_hw::kPinMosi), GPIO_MODE_OUTPUT);
  }
  cs_high();
  ets_delay_us(2);
}

void bitbang_cmd(uint8_t reg, const uint8_t *data = nullptr, size_t len = 0) {
  gpio_set_direction(static_cast<gpio_num_t>(t5_hw::kPinMosi), GPIO_MODE_OUTPUT);
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 0);
  cs_low();
  dc_cmd();
  ets_delay_us(1);
  bitbang_write_byte(reg);
  if (data && len > 0U) {
    dc_data();
    ets_delay_us(1);
    for (size_t i = 0; i < len; ++i) {
      bitbang_write_byte(data[i]);
    }
  }
  cs_high();
  ets_delay_us(2);
}

void probe_il0373_boot_registers() {
  gpio_config_t clk_mosi = {};
  clk_mosi.mode = GPIO_MODE_OUTPUT;
  clk_mosi.pin_bit_mask = (1ULL << t5_hw::kPinSclk) | (1ULL << t5_hw::kPinMosi);
  gpio_config(&clk_mosi);
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinSclk), 0);
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinMosi), 0);

  epd_hw_reset();
  uint8_t rev = 0, flg0 = 0, vv0 = 0, tsc[2] = {0, 0};
  bitbang_read_reg(0x70, &rev, 1);
  bitbang_read_reg(0x71, &flg0, 1);
  bitbang_read_reg(0x81, &vv0, 1);

  // Trigger PON once in OTP mode so internal temperature sensor & OTP VCOM latch
  bitbang_cmd(0x04);
  int64_t t0 = esp_timer_get_time();
  while (is_busy() && (esp_timer_get_time() - t0) < 300000LL) {
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  uint8_t flg1 = 0, vv1 = 0;
  bitbang_read_reg(0x71, &flg1, 1);
  bitbang_read_reg(0x40, tsc, 2);
  bitbang_read_reg(0x81, &vv1, 1);
  bitbang_cmd(0x02);  // POF
  vTaskDelay(pdMS_TO_TICKS(15));
  epd_hw_reset();

  const int8_t temp_c = static_cast<int8_t>(tsc[0]);
  const float vcom_v = -0.10f - 0.05f * static_cast<float>(vv1 & 0x3FU);
  snprintf(g_chip_info_str, sizeof(g_chip_info_str),
           "REV=0x%02X FLG=0x%02X->0x%02X TEMP=%dC(0x%02X%02X) VV=0x%02X->0x%02X(%.2fV)",
           rev, flg0, flg1, static_cast<int>(temp_c), tsc[0], tsc[1], vv0, vv1, vcom_v);
  Serial.printf("[IL0373] %s\n", g_chip_info_str);
}

inline void set_lut_grp(uint8_t *lut, uint8_t grp, uint8_t levels,
                        uint8_t t0, uint8_t t1, uint8_t t2, uint8_t t3, uint8_t rep) {
  const size_t o = static_cast<size_t>(grp) * 6U;
  lut[o + 0] = levels;
  lut[o + 1] = t0;
  lut[o + 2] = t1;
  lut[o + 3] = t2;
  lut[o + 4] = t3;
  lut[o + 5] = rep;
}

void load_fast_differential_lut(const EpdTuneConfig &cfg) {
  uint8_t vcom[44] = {0};
  uint8_t ww[42] = {0};
  uint8_t bw[42] = {0};
  uint8_t wb[42] = {0};
  uint8_t bb[42] = {0};

  const uint8_t wbF = (cfg.wb_frames > 0U) ? cfg.wb_frames : cfg.lut_frames;
  const uint8_t bwF = (cfg.bw_frames > 0U) ? cfg.bw_frames : cfg.lut_frames;
  const uint8_t maxF = (wbF > bwF) ? wbF : bwF;

  // Never use code 11 (0xC0) in WW/BW/WB/BB on 3-color yellow IL0373 (11 = VDHR yellow drive!).
  if (cfg.lut_mode == 0U) {
    // Classic VCOM=VCOM_DC with independent WB/BW durations & BB/WW hold
    set_lut_grp(vcom, 0, 0x00, maxF, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x80, bwF, static_cast<uint8_t>(maxF - bwF), 0, 0, 1);  // 10=VDL -> 00=GND
    set_lut_grp(wb,   0, 0x40, wbF, static_cast<uint8_t>(maxF - wbF), 0, 0, 1);  // 01=VDH -> 00=GND
    if (cfg.ww_hold > 0U) {
      const uint8_t h = (cfg.ww_hold > maxF) ? maxF : cfg.ww_hold;
      set_lut_grp(ww, 0, 0x80, h, static_cast<uint8_t>(maxF - h), 0, 0, 1);
    } else {
      set_lut_grp(ww, 0, 0x00, maxF, 0, 0, 0, 1);
    }
    if (cfg.bb_hold > 0U) {
      const uint8_t h = (cfg.bb_hold > maxF) ? maxF : cfg.bb_hold;
      set_lut_grp(bb, 0, 0x40, h, static_cast<uint8_t>(maxF - h), 0, 0, 1);
    } else {
      set_lut_grp(bb, 0, 0x00, maxF, 0, 0, 0, 1);
    }
  } else if (cfg.lut_mode == 1U || cfg.lut_mode == 2U || cfg.lut_mode == 3U || cfg.lut_mode == 4U) {
    // VCOM-BOOSTED 2x DIFFERENTIAL (VCOM=VDH during BW erase -> -2xV; VCOM=VDL during WB write -> +2xV!)
    // Group 0 (bwF frames): VCOM = 01 (VDH+VCOM_DC)
    //   BW = 10 (VDL) => V_pixel = VDL - VDH (-20V..-30V SUPER WHITE ERASE!)
    //   Non-driving pixels = 01 (VDH) => V_pixel = 0V (ZERO disturbance, ZERO BB over-drive!)
    set_lut_grp(vcom, 0, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bb,   0, 0x40, bwF, 0, 0, 0, 1);
    if (cfg.lut_mode == 3U || cfg.lut_mode == 4U) {
      // WW also gets full -2xV white scrub in Phase 0
      set_lut_grp(ww, 0, 0x80, bwF, 0, 0, 0, 1);
    } else if (cfg.lut_mode == 2U && cfg.ww_hold > 0U) {
      // WW gets gentle -1xV scrub (00=GND vs VCOM=VDH) for ww_hold frames, then 01=VDH (0V)
      const uint8_t h = (cfg.ww_hold > bwF) ? bwF : cfg.ww_hold;
      set_lut_grp(ww, 0, 0x10, h, static_cast<uint8_t>(bwF - h), 0, 0, 1);  // 00_01_00_00
    } else {
      set_lut_grp(ww, 0, 0x40, bwF, 0, 0, 0, 1);  // 0V
    }

    // Group 1 (wbF frames): VCOM = 10 (VDL+VCOM_DC)
    //   WB = 01 (VDH) => V_pixel = VDH - VDL (+20V..+30V SUPER BLACK WRITE!)
    //   Non-driving pixels = 10 (VDL) => V_pixel = 0V (ZERO disturbance!)
    set_lut_grp(vcom, 1, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x40, wbF, 0, 0, 0, 1);
    set_lut_grp(bw,   1, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(ww,   1, 0x80, wbF, 0, 0, 0, 1);
    if (cfg.lut_mode == 4U) {
      // Direct-drive single-plane 2x (BB == WB)
      set_lut_grp(bb, 1, 0x40, wbF, 0, 0, 0, 1);
    } else if ((cfg.lut_mode == 2U || cfg.lut_mode == 3U) && cfg.bb_hold > 0U) {
      // BB gets gentle +1xV hold (00=GND vs VCOM=VDL) for bb_hold frames, then 10=VDL (0V)
      const uint8_t h = (cfg.bb_hold > wbF) ? wbF : cfg.bb_hold;
      set_lut_grp(bb, 1, 0x20, h, static_cast<uint8_t>(wbF - h), 0, 0, 1);  // 00_10_00_00
    } else {
      set_lut_grp(bb, 1, 0x80, wbF, 0, 0, 0, 1);  // 0V
    }
  } else if (cfg.lut_mode == 5U) {
    // lut_mode == 5: VCOM-BOOSTED 2x + 1-frame biphasic AC unstick kick on BW before super-erase!
    // Group 0 (1F, VCOM=VDL): BW gets +2xV 1F unstick kick (01=VDH), others=10=VDL (0V)
    set_lut_grp(vcom, 0, 0x80, 1, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x40, 1, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x80, 1, 0, 0, 0, 1);
    set_lut_grp(ww,   0, 0x80, 1, 0, 0, 0, 1);
    set_lut_grp(bb,   0, 0x80, 1, 0, 0, 0, 1);

    // Group 1 (bwF, VCOM=VDH): BW gets -2xV super-erase, WW optional -1xV scrub, WB/BB=0V
    set_lut_grp(vcom, 1, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bw,   1, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bb,   1, 0x40, bwF, 0, 0, 0, 1);
    if (cfg.ww_hold > 0U) {
      const uint8_t h = (cfg.ww_hold > bwF) ? bwF : cfg.ww_hold;
      set_lut_grp(ww, 1, 0x10, h, static_cast<uint8_t>(bwF - h), 0, 0, 1);
    } else {
      set_lut_grp(ww, 1, 0x40, bwF, 0, 0, 0, 1);
    }

    // Group 2 (wbF, VCOM=VDL): WB gets +2xV super-write, BB optional +1xV hold, WW/BW=0V
    set_lut_grp(vcom, 2, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(wb,   2, 0x40, wbF, 0, 0, 0, 1);
    set_lut_grp(bw,   2, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(ww,   2, 0x80, wbF, 0, 0, 0, 1);
    if (cfg.bb_hold > 0U) {
      const uint8_t h = (cfg.bb_hold > wbF) ? wbF : cfg.bb_hold;
      set_lut_grp(bb, 2, 0x20, h, static_cast<uint8_t>(wbF - h), 0, 0, 1);
    } else {
      set_lut_grp(bb, 2, 0x80, wbF, 0, 0, 0, 1);
    }
  } else if (cfg.lut_mode == 6U) {
    // lut_mode == 6: 4-STATE +-30V SMART OVERDRIVE!
    //   BW = full bwF @ -30V (super-erase),  WW = ww_hold @ -30V then 0V (gentle snow-white scrub)
    //   WB = full wbF @ +30V (instant black), BB = bb_hold @ +30V then 0V (anti-overpack hold!)
    //   When bwF == wbF, net VCOM DC is 0.00V -> partial window works with ZERO sidebar fade!
    const uint8_t wh = (cfg.ww_hold > bwF) ? bwF : cfg.ww_hold;
    const uint8_t bh = (cfg.bb_hold > wbF) ? wbF : cfg.bb_hold;

    // Group 0 (bwF, VCOM=+VDH): white erase phase
    set_lut_grp(vcom, 0, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bb,   0, 0x40, bwF, 0, 0, 0, 1);
    if (wh > 0U) {
      set_lut_grp(ww, 0, 0x90, wh, static_cast<uint8_t>(bwF - wh), 0, 0, 1);  // 10(-30V) -> 01(0V)
    } else {
      set_lut_grp(ww, 0, 0x40, bwF, 0, 0, 0, 1);
    }

    // Group 1 (wbF, VCOM=-VDL): black write phase
    set_lut_grp(vcom, 1, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x40, wbF, 0, 0, 0, 1);
    set_lut_grp(bw,   1, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(ww,   1, 0x80, wbF, 0, 0, 0, 1);
    if (bh > 0U) {
      set_lut_grp(bb, 1, 0x60, bh, static_cast<uint8_t>(wbF - bh), 0, 0, 1);  // 01(+30V) -> 10(0V)
    } else {
      set_lut_grp(bb, 1, 0x80, wbF, 0, 0, 0, 1);
    }
  } else if (cfg.lut_mode == 7U) {
    // lut_mode == 7: 4-STATE +-30V SMART OVERDRIVE + FREE 1F BIPHASIC AC UNSTICK KICK ON BW!
    //   Group 0 (wbF, VCOM=-VDL): WB=+30V, BB=bb_hold @ +30V, AND BW gets 1F +30V unstick kick (0ms cost!)
    //   Group 1 (bwF, VCOM=+VDH): BW=-30V nuclear erase, WW=ww_hold @ -30V scrub, WB/BB=0V
    const uint8_t wh = (cfg.ww_hold > bwF) ? bwF : cfg.ww_hold;
    const uint8_t bh = (cfg.bb_hold > wbF) ? wbF : cfg.bb_hold;

    set_lut_grp(vcom, 0, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x40, wbF, 0, 0, 0, 1);
    set_lut_grp(ww,   0, 0x80, wbF, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x60, 1, static_cast<uint8_t>(wbF > 1U ? wbF - 1U : 0U), 0, 0, 1);  // 1F +30V kick!
    if (bh > 0U) {
      set_lut_grp(bb, 0, 0x60, bh, static_cast<uint8_t>(wbF - bh), 0, 0, 1);
    } else {
      set_lut_grp(bb, 0, 0x80, wbF, 0, 0, 0, 1);
    }

    set_lut_grp(vcom, 1, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bw,   1, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bb,   1, 0x40, bwF, 0, 0, 0, 1);
    if (wh > 0U) {
      set_lut_grp(ww, 1, 0x90, wh, static_cast<uint8_t>(bwF - wh), 0, 0, 1);
    } else {
      set_lut_grp(ww, 1, 0x40, bwF, 0, 0, 0, 1);
    }
  } else if (cfg.lut_mode == 8U) {
    // lut_mode == 8: FRACTIONAL SUB-VOLTAGE DIRECT-DRIVE SINGLE-PLANE 0x13 (WHITE FIRST, BLACK SECOND)
    const uint8_t b15 = cfg.bb_hold;
    const uint8_t tot_b = static_cast<uint8_t>(wbF + b15);
    set_lut_grp(vcom, 0, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(ww,   0, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bb,   0, 0x40, bwF, 0, 0, 0, 1);

    set_lut_grp(vcom, 1, 0x80, tot_b, 0, 0, 0, 1);
    set_lut_grp(ww,   1, 0x80, tot_b, 0, 0, 0, 1);
    set_lut_grp(bw,   1, 0x80, tot_b, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x40, wbF, b15, 0, 0, 1);
    set_lut_grp(bb,   1, 0x40, wbF, b15, 0, 0, 1);
  } else {
    // lut_mode == 9: FRACTIONAL SUB-VOLTAGE DIRECT-DRIVE SINGLE-PLANE 0x13 (BLACK FIRST, WHITE SECOND!)
    const uint8_t b15 = cfg.bb_hold;
    const uint8_t tot_b = static_cast<uint8_t>(wbF + b15);
    set_lut_grp(vcom, 0, 0x80, tot_b, 0, 0, 0, 1);
    set_lut_grp(ww,   0, 0x80, tot_b, 0, 0, 0, 1);
    set_lut_grp(bw,   0, 0x80, tot_b, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x40, wbF, b15, 0, 0, 1);
    set_lut_grp(bb,   0, 0x40, wbF, b15, 0, 0, 1);

    set_lut_grp(vcom, 1, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(ww,   1, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(bw,   1, 0x80, bwF, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x40, bwF, 0, 0, 0, 1);
    set_lut_grp(bb,   1, 0x40, bwF, 0, 0, 0, 1);
  }

  epd_cmd(0x20, vcom, sizeof(vcom));
  epd_cmd(0x21, ww, sizeof(ww));
  epd_cmd(0x22, bw, sizeof(bw));
  epd_cmd(0x23, wb, sizeof(wb));
  epd_cmd(0x24, bb, sizeof(bb));
}

void load_fast_differential_lut(uint8_t frames, uint8_t bb_hold, uint8_t ww_hold) {
  EpdTuneConfig tmp = {};
  tmp.lut_frames = frames;
  tmp.bb_hold = bb_hold;
  tmp.ww_hold = ww_hold;
  tmp.lut_mode = 0;
  load_fast_differential_lut(tmp);
}

void load_full_clean_lut(uint8_t frames) {
  uint8_t vcom[44] = {0};
  uint8_t ww[42] = {0};
  uint8_t bw[42] = {0};
  uint8_t wb[42] = {0};
  uint8_t bb[42] = {0};

  vcom[0] = 0x00; vcom[1] = frames; vcom[2] = frames; vcom[3] = frames; vcom[4] = frames; vcom[5] = 1;
  vcom[6] = 0x00; vcom[7] = frames; vcom[8] = frames; vcom[9] = 0;      vcom[10] = 0;     vcom[11] = 1;

  ww[0] = 0x66; ww[1] = frames; ww[2] = frames; ww[3] = frames; ww[4] = frames; ww[5] = 1;
  ww[6] = 0xA0; ww[7] = frames; ww[8] = frames; ww[9] = 0;      ww[10] = 0;     ww[11] = 1;
  memcpy(bw, ww, sizeof(bw));

  bb[0] = 0x99; bb[1] = frames; bb[2] = frames; bb[3] = frames; bb[4] = frames; bb[5] = 1;
  bb[6] = 0x50; bb[7] = frames; bb[8] = frames; bb[9] = 0;      bb[10] = 0;     bb[11] = 1;
  memcpy(wb, bb, sizeof(wb));

  epd_cmd(0x20, vcom, sizeof(vcom));
  epd_cmd(0x21, ww, sizeof(ww));
  epd_cmd(0x22, bw, sizeof(bw));
  epd_cmd(0x23, wb, sizeof(wb));
  epd_cmd(0x24, bb, sizeof(bb));
}

void apply_fast_config(const EpdTuneConfig &cfg, bool full_reset) {
  init_spi_bus(cfg.spi_hz);
  if (full_reset) {
    epd_hw_reset();
  }
  const uint8_t pwr[5] = {0x03, 0x00, cfg.vdh, cfg.vdl, 0x03};
  epd_cmd(0x01, pwr, sizeof(pwr));

  const uint8_t btst[3] = {cfg.btst, cfg.btst, cfg.btst};
  epd_cmd(0x06, btst, sizeof(btst));

  if (!g_panel_powered || full_reset) {
    epd_cmd(0x04);  // PON
    wait_ready_us(2000);
    g_panel_powered = true;
  }

  const uint8_t psr2[2] = {0xBF, 0x0D};  // 128x296, REG LUT, KW/R=1, fast VCOM->0V
  epd_cmd(0x00, psr2, sizeof(psr2));
  epd_cmd1(0x30, cfg.pll);
  const uint8_t tres[3] = {0x80, 0x01, 0x28};
  epd_cmd(0x61, tres, sizeof(tres));
  epd_cmd1(0x60, cfg.tcon);
  epd_cmd1(0x50, cfg.cdi);
  if (cfg.vcom_dc >= 0) {
    epd_cmd1(0x82, static_cast<uint8_t>(cfg.vcom_dc));
  }
  epd_cmd1(0x03, 0x00);

  load_fast_differential_lut(cfg);
}

void power_off_panel() {
  if (!g_panel_powered) return;
  wait_ready_us(2000);
  epd_cmd(0x92);        // Always exit partial mode cleanly before POF
  epd_cmd1(0x50, 0xD7); // Floating border during power-off discharge
  epd_cmd(0x02);        // POF
  wait_ready_us(1000);
  g_panel_powered = false;
}

void ensure_panel_powered(const EpdTuneConfig &cfg) {
  if (g_panel_powered) return;
  const uint8_t pwr[5] = {0x03, 0x00, cfg.vdh, cfg.vdl, 0x03};
  epd_cmd(0x01, pwr, sizeof(pwr));
  const uint8_t btst[3] = {cfg.btst, cfg.btst, cfg.btst};
  epd_cmd(0x06, btst, sizeof(btst));
  epd_cmd(0x04);
  wait_ready_us(2000);
  g_panel_powered = true;
  const uint8_t psr2[2] = {0xBF, 0x0D};
  epd_cmd(0x00, psr2, sizeof(psr2));
  epd_cmd1(0x30, cfg.pll);
  const uint8_t tres[3] = {0x80, 0x01, 0x28};
  epd_cmd(0x61, tres, sizeof(tres));
  epd_cmd1(0x60, cfg.tcon);
  epd_cmd1(0x50, cfg.cdi);
  if (cfg.vcom_dc >= 0) {
    epd_cmd1(0x82, static_cast<uint8_t>(cfg.vcom_dc));
  }
  load_fast_differential_lut(cfg);
}

void run_panel_clean(const EpdTuneConfig &cfg, const uint8_t *current_frame) {
  wait_ready_us(3000);
  ensure_panel_powered(cfg);

  epd_cmd1(0x30, 0x3A);
  epd_cmd1(0x60, 0x22);
  epd_cmd1(0x50, 0x97);  // Drive border cleanly to white during full clean
  load_full_clean_lut(22);  // Verified ~1.3s spotless white clean on yellow 3C panel

  epd_cmd(0x92);
  memset(g_dma_old, 0xFF, kFrameBytes);
  memset(g_dma_new, 0xFF, kFrameBytes);
  epd_cmd(0x10, g_dma_old, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  epd_cmd(0x12);
  delayMicroseconds(100);
  wait_ready_us(3000);

  apply_fast_config(cfg, false);

  memset(g_state_buf, 0x88, kStateBytes);
  memset(g_prev_frame, 0xFF, kFrameBytes);
  memset(g_row_dirty_ram, 0, sizeof(g_row_dirty_ram));

  const uint8_t clean_passes = 6U;
  for (uint16_t y = 0; y < kH; ++y) {
    const uint32_t *row32 = reinterpret_cast<const uint32_t *>(current_frame + y * kPitch);
    const bool has_black = (row32[0] != 0xFFFFFFFFU) || (row32[1] != 0xFFFFFFFFU) ||
                           (row32[2] != 0xFFFFFFFFU) || (row32[3] != 0xFFFFFFFFU);
    g_row_active[y] = has_black ? clean_passes : 0U;
  }
}

void run_crisp_bw_present(const EpdTuneConfig &cfg, const uint8_t *native_frame) {
  wait_ready_us(3000);
  init_spi_bus(8000000);  // Rock-solid 8 MHz SPI for static print (apply_fast_config restores 20 MHz)
  epd_hw_reset();

  const uint8_t pwr[5] = {0x03, 0x00, 0x3F, 0x3F, 0x03};
  epd_cmd(0x01, pwr, sizeof(pwr));
  const uint8_t btst[3] = {0x37, 0x37, 0x37};
  epd_cmd(0x06, btst, sizeof(btst));
  epd_cmd(0x04);  // PON
  wait_ready_us(3000);
  g_panel_powered = true;

  const uint8_t psr2[2] = {0xBF, 0x0D};
  epd_cmd(0x00, psr2, sizeof(psr2));
  const uint8_t tres[3] = {0x80, 0x01, 0x28};
  epd_cmd(0x61, tres, sizeof(tres));
  epd_cmd1(0x03, 0x00);
  epd_cmd(0x92);  // Full panel (PTOU)

  // 1. Deep 50Hz full-panel wipe (2 passes B-W-B-W-W-W) -> annihilates ALL old ghosting & yellow!
  epd_cmd1(0x30, 0x3C);  // 50 Hz
  epd_cmd1(0x60, 0x22);
  epd_cmd1(0x50, 0x97);  // Drive border pure snow white
  epd_cmd1(0x82, 0x12);
  load_full_clean_lut(14);  // 14F x 6 @ 50Hz = 1.68s/wipe x 2 = 3.36s spotless snow-white wipe!
  memset(g_dma_old, 0xFF, kFrameBytes);
  memset(g_dma_new, 0xFF, kFrameBytes);
  for (int wipe = 0; wipe < 2; ++wipe) {
    epd_cmd(0x10, g_dma_old, kFrameBytes);
    epd_cmd(0x13, g_dma_new, kFrameBytes);
    epd_cmd(0x12);
    delayMicroseconds(150);
    wait_ready_us(5000);
  }

  // 2. Goldilocks 50 Hz TCON=0x22 Black-Only Print + 1x2F White Edge Trim:
  //    - 10 x 5F (1.0s) @ VCOM_DC=0x08 (-0.5V): deep jet-black ink WITHOUT lateral bloom!
  //    - Followed by ONE gentle 2F (40ms) white-only pass (BB=GND) to keep inner letter
  //      counters razor-sharp and bright white without eroding the black ink!
  epd_cmd1(0x30, 0x3C);  // 50 Hz (20ms/frame -> 68us/row full TFT saturation!)
  epd_cmd1(0x60, 0x22);  // Factory 15us non-overlap TCON -> zero source-line bleed!
  epd_cmd1(0x50, 0xD7);  // Floating border (stays snow white from Step 1!)
  epd_cmd1(0x82, 0x08);  // -0.5V VCOM_DC: crisp jet-black without lateral ink bloom!

  {
    uint8_t vcom[44] = {0}, ww[42] = {0}, bw[42] = {0}, wb[42] = {0}, bb[42] = {0};
    set_lut_grp(vcom, 0, 0x00, 5, 0, 0, 0, 1);  // Flat VCOM_DC=-0.5V
    set_lut_grp(ww,   0, 0x00, 5, 0, 0, 0, 1);  // GND (white paper untouched!)
    set_lut_grp(bw,   0, 0x00, 5, 0, 0, 0, 1);  // GND
    set_lut_grp(wb,   0, 0x40, 5, 0, 0, 0, 1);  // +15V VDH (100ms/pass)
    set_lut_grp(bb,   0, 0x40, 5, 0, 0, 0, 1);  // +15V VDH (100ms/pass)
    epd_cmd(0x20, vcom, sizeof(vcom));
    epd_cmd(0x21, ww, sizeof(ww));
    epd_cmd(0x22, bw, sizeof(bw));
    epd_cmd(0x23, wb, sizeof(wb));
    epd_cmd(0x24, bb, sizeof(bb));
  }
  memcpy(g_dma_old, native_frame, kFrameBytes);
  memcpy(g_dma_new, native_frame, kFrameBytes);
  for (int pass = 0; pass < 10; ++pass) {
    epd_cmd(0x10, g_dma_old, kFrameBytes);
    epd_cmd(0x13, g_dma_new, kFrameBytes);
    epd_cmd(0x12);
    delayMicroseconds(150);
    wait_ready_us(2000);
  }

  // Gentle 1x2F (40ms) white-edge trim (BB=GND) -> keeps letter counters crisp without fading black!
  epd_cmd1(0x82, 0x00);
  {
    uint8_t vcom[44] = {0}, ww[42] = {0}, bw[42] = {0}, wb[42] = {0}, bb[42] = {0};
    set_lut_grp(vcom, 0, 0x00, 2, 0, 0, 0, 1);
    set_lut_grp(ww,   0, 0x80, 2, 0, 0, 0, 1);  // 40ms -15V edge trim
    set_lut_grp(bw,   0, 0x80, 2, 0, 0, 0, 1);
    set_lut_grp(wb,   0, 0x00, 2, 0, 0, 0, 1);  // GND (protects black!)
    set_lut_grp(bb,   0, 0x00, 2, 0, 0, 0, 1);
    epd_cmd(0x20, vcom, sizeof(vcom));
    epd_cmd(0x21, ww, sizeof(ww));
    epd_cmd(0x22, bw, sizeof(bw));
    epd_cmd(0x23, wb, sizeof(wb));
    epd_cmd(0x24, bb, sizeof(bb));
  }
  epd_cmd(0x10, g_dma_old, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  epd_cmd(0x12);
  delayMicroseconds(150);
  wait_ready_us(2000);

  // 3. Restore caller's fast/partial config and mark every pixel settled at native_frame!
  apply_fast_config(cfg, false);
  memcpy(g_buffers[0], native_frame, kFrameBytes);
  memcpy(g_buffers[1], native_frame, kFrameBytes);
  memcpy(g_prev_frame, native_frame, kFrameBytes);
  memcpy(g_dma_old, native_frame, kFrameBytes);
  memcpy(g_dma_new, native_frame, kFrameBytes);
  uint32_t *st32 = reinterpret_cast<uint32_t *>(g_state_buf);
  for (size_t i = 0; i < kFrameBytes; ++i) {
    st32[i] = g_settled_state_lut[native_frame[i]];
  }
  memset(g_row_active, 0, sizeof(g_row_active));
  memset(g_row_dirty_ram, 0, sizeof(g_row_dirty_ram));
}

// Datasheet-grounded +-11.0V (0x2B) B/W Full-SRAM Differential Presenter for Weather Mode:
//   1. Fixes NMOS TFT subthreshold half-wave negative rectification on shared horizontal
//      source lines: VDH=0x2B (+11.0V) / VDL=0x2B (-11.0V) against VGH/VGL=+-16.0V gives
//      V_gs(off) = -16.0V - (-11.0V) = -5.0V hard TFT cutoff (vs -1.0V leak at 0x3F!).
//   2. Full-frame 0x92 (PTOU) 0x10=prev / 0x13=curr guarantees 100% SRAM sync across all
//      37,888 pixels and scans all 296 gates every 10ms with LUT_WW=0V (GND) & LUT_BB=0V (GND),
//      actively clamping every static pixel's storage capacitor C_st to 0.00V so horizontal
//      band fading across HI/LO, WIND, and TONIGHT/TUE cannot accumulate.
//   3. Zero-yellow 3-color microcapsule separation: WB pulses +11.0V in short 60ms bursts
//      (4 x [6F +11V, 2F GND] = 245ms) so slow yellow pigment never wakes up, while BW
//      drives continuous -11.0V for 38 frames (387ms) to pull 100% of old black & any stray
//      positive pigment down to the bottom electrode for spotless snow-white clearing.
void run_weather_diff_present(const EpdTuneConfig &cfg, const uint8_t *native_frame) {
  // Count changed bytes so no-op frames skip driving completely
  uint32_t changed_bytes = 0;
  uint16_t min_ny = kH, max_ny = 0;
  for (uint16_t y = 0; y < kH; ++y) {
    const size_t off = static_cast<size_t>(y) * kPitch;
    bool row_diff = false;
    for (uint8_t bx = 0; bx < kPitch; ++bx) {
      if (g_prev_frame[off + bx] != native_frame[off + bx]) {
        ++changed_bytes;
        row_diff = true;
      }
    }
    if (row_diff) {
      if (y < min_ny) min_ny = y;
      if (y > max_ny) max_ny = y;
    }
  }
  if (changed_bytes == 0U) {
    return;
  }

  const int64_t t_start = esp_timer_get_time();
  wait_ready_us(3000);
  init_spi_bus(cfg.spi_hz);

  // Enforce datasheet +-11.0V (0x2B) rails (never >0x2B in Weather differential mode!)
  const uint8_t vdh = (cfg.vdh <= 0x2BU) ? cfg.vdh : 0x2BU;
  const uint8_t vdl = (cfg.vdl <= 0x2BU) ? cfg.vdl : 0x2BU;
  const uint8_t pwr[5] = {0x03, 0x00, vdh, vdl, 0x03};
  epd_cmd(0x01, pwr, sizeof(pwr));
  const uint8_t btst[3] = {0x17, 0x17, 0x17};
  epd_cmd(0x06, btst, sizeof(btst));
  if (!g_panel_powered) {
    epd_cmd(0x04);  // PON
    wait_ready_us(3000);
    g_panel_powered = true;
  }

  const uint8_t psr2[2] = {0xBF, 0x0D};  // 128x296, REG LUT, B/W mode, fast VCOM->0V at end
  epd_cmd(0x00, psr2, sizeof(psr2));
  epd_cmd1(0x30, 0x3A);                  // 100 Hz (10.2ms/frame)
  const uint8_t tres[3] = {0x80, 0x01, 0x28};
  epd_cmd(0x61, tres, sizeof(tres));
  epd_cmd1(0x60, 0x22);                  // Factory 12-clk non-overlap guard band
  epd_cmd1(0x50, 0xD7);                  // Floating border
  const uint8_t vcom_dc = (cfg.vcom_dc >= 0) ? static_cast<uint8_t>(cfg.vcom_dc) : 0x08U;
  epd_cmd1(0x82, vcom_dc);

  {
    uint8_t vcom[44] = {0}, ww[42] = {0}, bw[42] = {0}, wb[42] = {0}, bb[42] = {0};
    // Group 0: 4 repeats x 8 frames = 32 frames (326 ms @ 97.9 Hz)
    set_lut_grp(vcom, 0, 0x00, 6, 2, 0, 0, 4);  // Flat VCOM_DC (0V swing)
    set_lut_grp(ww,   0, 0x00, 6, 2, 0, 0, 4);  // GND (static white clamped to 0V)
    set_lut_grp(bb,   0, 0x00, 6, 2, 0, 0, 4);  // GND (static black clamped to 0V)
    set_lut_grp(wb,   0, 0x40, 6, 2, 0, 0, 4);  // 4 x (61ms +11V, 20ms GND) = 245ms crisp black
    set_lut_grp(bw,   0, 0xA0, 6, 2, 0, 0, 4);  // 32F continuous -11V white erase

    // Group 1: 1 repeat x 6 frames = 6 frames (61 ms finishing -11V white-erase polish)
    set_lut_grp(vcom, 1, 0x00, 6, 0, 0, 0, 1);
    set_lut_grp(ww,   1, 0x00, 6, 0, 0, 0, 1);
    set_lut_grp(bb,   1, 0x00, 6, 0, 0, 0, 1);
    set_lut_grp(wb,   1, 0x00, 6, 0, 0, 0, 1);  // GND
    set_lut_grp(bw,   1, 0x80, 6, 0, 0, 0, 1);  // +61ms -11V => 387ms total white erase!

    epd_cmd(0x20, vcom, sizeof(vcom));
    epd_cmd(0x21, ww, sizeof(ww));
    epd_cmd(0x22, bw, sizeof(bw));
    epd_cmd(0x23, wb, sizeof(wb));
    epd_cmd(0x24, bb, sizeof(bb));
  }

  memcpy(g_dma_old, g_prev_frame, kFrameBytes);
  memcpy(g_dma_new, native_frame, kFrameBytes);

  const int64_t spi_t0 = esp_timer_get_time();
  epd_cmd(0x92);  // PTOU: full 296-gate scan + full-SRAM sync
  epd_cmd(0x10, g_dma_old, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  const uint32_t spi_us = static_cast<uint32_t>(esp_timer_get_time() - spi_t0);

  const int64_t drf_t0 = esp_timer_get_time();
  epd_cmd(0x12);  // DRF
  delayMicroseconds(150);
  wait_ready_us(3000);
  const uint32_t busy_us = static_cast<uint32_t>(esp_timer_get_time() - drf_t0);

  // Sync chip OLD SRAM to NEW so internal SRAM is 100% settled at rest
  epd_cmd(0x10, g_dma_new, kFrameBytes);

  // Sync software frame & state trackers
  memcpy(g_prev_frame, native_frame, kFrameBytes);
  memcpy(g_buffers[0], native_frame, kFrameBytes);
  memcpy(g_buffers[1], native_frame, kFrameBytes);
  uint32_t *st32 = reinterpret_cast<uint32_t *>(g_state_buf);
  for (size_t i = 0; i < kFrameBytes; ++i) {
    st32[i] = g_settled_state_lut[native_frame[i]];
  }
  memset(g_row_active, 0, sizeof(g_row_active));
  memset(g_row_dirty_ram, 0, sizeof(g_row_dirty_ram));

  const uint16_t dirty_rows = (max_ny >= min_ny) ? static_cast<uint16_t>(max_ny - min_ny + 1U) : 0U;
  portENTER_CRITICAL(&g_lock);
  ++g_vsync_count;
  ++g_submit_count;
  g_stats.total_scans = g_vsync_count;
  g_stats.total_submits = g_submit_count;
  g_stats.avg_busy_us = busy_us;
  g_stats.avg_spi_us = spi_us;
  g_stats.avg_frame_us = static_cast<uint32_t>(esp_timer_get_time() - t_start);
  g_stats.last_dirty_rows = dirty_rows;
  g_stats.last_dirty_bytes = changed_bytes;
  g_stats.powered_on = g_panel_powered;
  portEXIT_CRITICAL(&g_lock);
}

void run_visual_ladder_impl() {
  wait_ready_us(3000);
  // Safe 10 MHz SPI, full-frame 0x92 (no partial window variables!)
  init_spi_bus(10000000);
  epd_hw_reset();

  const uint8_t pwr[5] = {0x03, 0x00, 0x2B, 0x2B, 0x03};
  epd_cmd(0x01, pwr, sizeof(pwr));
  const uint8_t btst[3] = {0x17, 0x17, 0x17};
  epd_cmd(0x06, btst, sizeof(btst));
  epd_cmd(0x04);
  uint32_t pon_us = wait_ready_us(3000);
  g_panel_powered = true;
  Serial.printf("[LADDER] PON=%lu us\n", static_cast<unsigned long>(pon_us));

  const uint8_t psr2[2] = {0xBF, 0x0D};  // 128x296, REG LUT, KW/R=1 (2-color diff)
  epd_cmd(0x00, psr2, sizeof(psr2));
  const uint8_t tres[3] = {0x80, 0x01, 0x28};
  epd_cmd(0x61, tres, sizeof(tres));
  epd_cmd1(0x60, 0x22);
  epd_cmd1(0x50, 0x97);
  epd_cmd1(0x82, 0x08);
  epd_cmd1(0x03, 0x00);
  epd_cmd(0x92);  // Full frame

  // 1. Strong charge-balanced clean to pure white (98Hz, 22 frames per phase -> ~1.3s)
  epd_cmd1(0x30, 0x3A);
  load_full_clean_lut(22);
  memset(g_dma_old, 0xFF, kFrameBytes);
  memset(g_dma_new, 0xFF, kFrameBytes);
  epd_cmd(0x10, g_dma_old, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  epd_cmd(0x12);
  delayMicroseconds(200);
  uint32_t clean_us = wait_ready_us(5000);
  Serial.printf("[LADDER] Clean white done in %.1f ms\n", clean_us / 1000.0);

  // Use landscape scratch canvas (296x128)
  static uint8_t s_lbuf[t5_hw::kLogicalBufBytes];
  static uint8_t s_prev_nat[kFrameBytes];
  static uint8_t s_curr_nat[kFrameBytes];
  mono_clear(s_lbuf, sizeof(s_lbuf), true);
  memset(s_prev_nat, 0xFF, kFrameBytes);

  // Header
  mono_draw_text(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                 4, 2, "CONTRAST LAB (AFTER 60 ANIM TICKS)", 1, false);

  struct ColSpec {
    const char *label;
    const char *sub;
    uint8_t pll;
    uint8_t tcon;
    uint8_t frames;
    uint8_t passes;
    uint8_t vdh;
    uint8_t vcom_dc;
    uint8_t btst;
    bool float_idle;
    uint8_t kick;
  };
  const ColSpec cols[6] = {
      {"BAS", "4X5",  0x39, 0x00, 4, 5, 0x2B, 0x08, 0x17, false, 0},  // Baseline (what was in photo)
      {"FLT", "4X7",  0x39, 0x00, 4, 7, 0x2B, 0x00, 0x37, true,  0},  // Floating idle + VCOM=0 + BTST=37
      {"V3F", "4X7",  0x39, 0x00, 4, 7, 0x3F, 0x00, 0x37, true,  0},  // Max VDH/VDL=0x3F + Floating
      {"KCK", "1+5",  0x39, 0x00, 5, 6, 0x3F, 0x00, 0x37, true,  1},  // Anti-yellow 1F VDL -> 5F VDH kick
      {"138", "6X5",  0x31, 0x00, 6, 5, 0x3F, 0x00, 0x37, true,  0},  // 138Hz 6F x5 (~20 FPS, deeper charge)
      {"98H", "6X5",  0x3A, 0x00, 6, 5, 0x3F, 0x00, 0x37, true,  0},  // 98Hz  6F x5 (~12 FPS, full charge)
  };

  for (int i = 0; i < 6; ++i) {
    const int x0 = 4 + i * 48;
    mono_fill_rect(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   x0, 14, 44, 92, false);
    mono_draw_text(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   x0 + 4, 20, cols[i].label, 2, true);
    mono_draw_text(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   x0 + 4, 40, cols[i].sub, 2, true);
    mono_fill_rect(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   x0 + 10, 62, 24, 24, true);
    mono_fill_rect(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   x0 + 16, 68, 12, 12, false);

    mono_rotate_landscape_to_native(s_lbuf, s_curr_nat);

    const uint8_t pwr_c[5] = {0x03, 0x00, cols[i].vdh, cols[i].vdh, 0x03};
    epd_cmd(0x01, pwr_c, sizeof(pwr_c));
    const uint8_t btst_c[3] = {cols[i].btst, cols[i].btst, cols[i].btst};
    epd_cmd(0x06, btst_c, sizeof(btst_c));
    epd_cmd1(0x82, cols[i].vcom_dc);
    epd_cmd1(0x50, 0xD7);  // Floating border
    epd_cmd1(0x30, cols[i].pll);
    epd_cmd1(0x60, cols[i].tcon);
    load_fast_differential_lut(cols[i].frames, 0, 0);

    uint32_t last_busy_us = 0;
    for (uint8_t pass = 0; pass < cols[i].passes; ++pass) {
      memcpy(g_dma_old, s_prev_nat, kFrameBytes);
      memcpy(g_dma_new, s_curr_nat, kFrameBytes);
      epd_cmd(0x10, g_dma_old, kFrameBytes);
      epd_cmd(0x13, g_dma_new, kFrameBytes);
      epd_cmd(0x12);
      delayMicroseconds(200);
      last_busy_us = wait_ready_us(3000);
    }
    Serial.printf("[CLAB] Col %d (%s %s): pll=0x%02X vdh=0x%02X vcom=0x%02X flt=%d kick=%u -> %.2f ms (%.1f FPS)\n",
                  i + 1, cols[i].label, cols[i].sub, cols[i].pll, cols[i].vdh, cols[i].vcom_dc,
                  cols[i].float_idle ? 1 : 0, cols[i].kick,
                  last_busy_us / 1000.0, 1000000.0 / (last_busy_us + 2000.0));

    memcpy(s_prev_nat, s_curr_nat, kFrameBytes);
  }

  // Now run 60 continuous animation ticks on a small bottom bar (y=110..124)
  // using FLOATING idle + VCOM=0x00 to prove static columns do NOT fade!
  epd_cmd1(0x82, 0x00);
  epd_cmd1(0x30, 0x39);
  epd_cmd1(0x60, 0x00);
  load_fast_differential_lut(4, 0, 0);
  for (int tick = 0; tick < 60; ++tick) {
    mono_fill_rect(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   4, 110, 288, 14, true);
    int bx = 4 + ((tick * 8) % 240);
    mono_fill_rect(s_lbuf, t5_hw::kLogicalPitch, t5_hw::kLogicalWidth, t5_hw::kLogicalHeight,
                   bx, 110, 44, 14, false);
    mono_rotate_landscape_to_native(s_lbuf, s_curr_nat);
    memcpy(g_dma_old, s_prev_nat, kFrameBytes);
    memcpy(g_dma_new, s_curr_nat, kFrameBytes);
    epd_cmd(0x10, g_dma_old, kFrameBytes);
    epd_cmd(0x13, g_dma_new, kFrameBytes);
    epd_cmd(0x12);
    delayMicroseconds(150);
    wait_ready_us(2000);
    memcpy(s_prev_nat, s_curr_nat, kFrameBytes);
  }
  Serial.println("[CLAB] 60 animation ticks finished with FLOATING idle!");

  // Sync buffers & power off cleanly so image holds crisply on screen
  memcpy(g_prev_frame, s_curr_nat, kFrameBytes);
  memcpy(g_buffers[0], s_curr_nat, kFrameBytes);
  memcpy(g_buffers[1], s_curr_nat, kFrameBytes);
  uint32_t *st32 = reinterpret_cast<uint32_t *>(g_state_buf);
  for (size_t i = 0; i < kFrameBytes; ++i) {
    st32[i] = g_settled_state_lut[s_curr_nat[i]];
  }
  memset(g_row_active, 0, sizeof(g_row_active));
  memset(g_row_dirty_ram, 0, sizeof(g_row_dirty_ram));
  power_off_panel();
  g_config_dirty = true;
  Serial.println("[LADDER] DONE - inspect columns 1..6 on screen!");
}

void run_3color_present(
    const EpdTuneConfig &cfg,
    const uint8_t *bw_native,
    const uint8_t *ylw_native,
    bool use_otp) {
  wait_ready_us(3000);
  epd_hw_reset();

  if (use_otp) {
    init_spi_bus(4000000);
    const uint8_t btst[3] = {0x17, 0x17, 0x17};
    epd_cmd(0x06, btst, sizeof(btst));
    epd_cmd(0x04);
    uint32_t pon_us = wait_ready_us(3000);
    ESP_LOGI(kTag, "OTP PON ready in %lu us", static_cast<unsigned long>(pon_us));
    epd_cmd1(0x00, 0x8F);
    epd_cmd1(0x50, 0x77);
    const uint8_t tres[3] = {0x80, 0x01, 0x28};
    epd_cmd(0x61, tres, sizeof(tres));
    epd_cmd(0x10, bw_native, kFrameBytes);
    epd_cmd(0x13, ylw_native, kFrameBytes);
    epd_cmd(0x12);
    delayMicroseconds(200);
    uint32_t drf_us = wait_ready_us(35000);
    ESP_LOGI(kTag, "OTP DRF done in %lu us (BUSY=%d)", static_cast<unsigned long>(drf_us), gpio_get_level(static_cast<gpio_num_t>(t5_hw::kPinBusy)));
  } else {
    const uint8_t pwr[5] = {0x03, 0x00, 0x2B, 0x2B, 0x13};
    epd_cmd(0x01, pwr, sizeof(pwr));
    const uint8_t btst[3] = {0x17, 0x17, 0x17};
    epd_cmd(0x06, btst, sizeof(btst));
    epd_cmd(0x04);
    wait_ready_us(3000);

    epd_cmd1(0x00, 0xAF);
    epd_cmd1(0x30, 0x3A);
    const uint8_t tres[3] = {0x80, 0x01, 0x28};
    epd_cmd(0x61, tres, sizeof(tres));
    epd_cmd1(0x60, 0x22);
    epd_cmd1(0x50, 0x77);
    epd_cmd1(0x82, 0x12);

    uint8_t vcom[44] = {0}, lut_w[42] = {0}, lut_b[42] = {0}, lut_y[42] = {0}, lut_dummy[42] = {0};
    vcom[0] = 0x00; vcom[1] = 20; vcom[2] = 20; vcom[5] = 1;
    vcom[6] = 0x00; vcom[7] = 30; vcom[11] = 1;
    vcom[12] = 0x00; vcom[13] = 45; vcom[14] = 45; vcom[17] = 1;

    lut_w[0] = 0x60; lut_w[1] = 20; lut_w[2] = 20; lut_w[5] = 1;
    lut_w[6] = 0x80; lut_w[7] = 30; lut_w[11] = 1;
    lut_w[12] = 0x00; lut_w[13] = 45; lut_w[14] = 45; lut_w[17] = 1;

    lut_b[0] = 0x90; lut_b[1] = 20; lut_b[2] = 20; lut_b[5] = 1;
    lut_b[6] = 0x40; lut_b[7] = 30; lut_b[11] = 1;
    lut_b[12] = 0x00; lut_b[13] = 45; lut_b[14] = 45; lut_b[17] = 1;

    lut_y[0] = 0x60; lut_y[1] = 20; lut_y[2] = 20; lut_y[5] = 1;
    lut_y[6] = 0x80; lut_y[7] = 30; lut_y[11] = 1;
    lut_y[12] = 0xF0; lut_y[13] = 45; lut_y[14] = 45; lut_y[17] = 1;

    epd_cmd(0x20, vcom, sizeof(vcom));
    epd_cmd(0x21, lut_w, sizeof(lut_w));
    epd_cmd(0x22, lut_b, sizeof(lut_b));
    epd_cmd(0x23, lut_y, sizeof(lut_y));
    epd_cmd(0x24, lut_dummy, sizeof(lut_dummy));

    epd_cmd(0x10, bw_native, kFrameBytes);
    epd_cmd(0x13, ylw_native, kFrameBytes);
    epd_cmd(0x12);
    delayMicroseconds(100);
    wait_ready_us(6000);
  }

  g_panel_powered = true;
  memset(g_row_active, 0, sizeof(g_row_active));
  memset(g_row_dirty_ram, 0, sizeof(g_row_dirty_ram));
  uint32_t *st32 = reinterpret_cast<uint32_t *>(g_state_buf);
  for (size_t i = 0; i < kFrameBytes; ++i) {
    g_prev_frame[i] = bw_native[i];
    st32[i] = g_settled_state_lut[bw_native[i]];
  }
  g_config_dirty = true;
  power_off_panel();
}

void mark_changed_rows(const uint8_t *frame, uint16_t start_y, uint16_t end_y, uint8_t passes) {
  if (passes < 1U) passes = 1U;
  for (uint16_t y = start_y; y <= end_y; ++y) {
    const size_t off = static_cast<size_t>(y) * kPitch;
    const uint32_t *a = reinterpret_cast<const uint32_t *>(frame + off);
    uint32_t *b = reinterpret_cast<uint32_t *>(g_prev_frame + off);
    if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2] || a[3] != b[3]) {
      b[0] = a[0]; b[1] = a[1]; b[2] = a[2]; b[3] = a[3];
      g_row_active[y] = passes;
    }
  }
}

struct PreparedTransfer {
  bool has_drive;
  bool is_partial;
  bool single_plane_only;  // When bb_hold==ww_hold==lut_frames, skip 0x10 OLD plane (2x faster SPI!)
  uint8_t ptl[7];
  const uint8_t *tx_old;
  const uint8_t *tx_new;
  uint32_t tx_len_per_plane;
  uint32_t active_rows;
  uint32_t continuing_rows;
};

// Fast single-plane direct-drive packer (~40us CPU, 50% SPI DMA bytes!)
// Used automatically whenever bb_hold >= lut_frames && ww_hold >= lut_frames (WW==BW and BB==WB).
PreparedTransfer prepare_direct_drive_transfer(
    const uint8_t *frame,
    uint8_t settle_passes,
    bool use_partial_window) {
  PreparedTransfer out = {};
  out.single_plane_only = true;
  uint16_t min_y = kH;
  uint16_t max_y = 0;

  for (uint16_t y = 0; y < kH; ++y) {
    if (g_row_active[y] == 0U) continue;
    ++out.active_rows;
    out.has_drive = true;
    if (y < min_y) min_y = y;
    if (y > max_y) max_y = y;

    // Count down per-row settle passes (g_row_active stores remaining passes in direct mode!)
    if (g_row_active[y] > 1U) {
      --g_row_active[y];
      ++out.continuing_rows;
    } else {
      g_row_active[y] = 0U;
    }
  }
  (void)settle_passes;

  if (!out.has_drive) return out;

  // Stage ONLY the NEW plane (0x13)!
  const uint16_t win_rows = static_cast<uint16_t>(max_y - min_y + 1U);
  const uint32_t win_bytes = static_cast<uint32_t>(win_rows) * kPitch;
  if (use_partial_window && win_bytes < (kFrameBytes * 88U / 100U)) {
    out.is_partial = true;
    out.ptl[0] = 0;
    out.ptl[1] = kW - 1;
    out.ptl[2] = static_cast<uint8_t>(min_y >> 8);
    out.ptl[3] = static_cast<uint8_t>(min_y & 0xFFU);
    out.ptl[4] = static_cast<uint8_t>(max_y >> 8);
    out.ptl[5] = static_cast<uint8_t>(max_y & 0xFFU);
    out.ptl[6] = 0x00;
    memcpy(g_dma_new + static_cast<size_t>(min_y) * kPitch,
           frame + static_cast<size_t>(min_y) * kPitch,
           win_bytes);
    out.tx_new = g_dma_new + static_cast<size_t>(min_y) * kPitch;
    out.tx_len_per_plane = win_bytes;
  } else {
    out.is_partial = false;
    memcpy(g_dma_new, frame, kFrameBytes);
    out.tx_new = g_dma_new;
    out.tx_len_per_plane = kFrameBytes;
  }
  return out;
}

// Ultra-fast 32-bit-accelerated T5S3-GameBoy per-pixel multi-pass packer +
// pre-staged DMA layout (runs completely in parallel while IL0373 is BUSY!)
PreparedTransfer prepare_multipass_transfer(
    const uint8_t *frame,
    uint8_t black_passes,
    uint8_t white_passes,
    bool use_partial_window) {
  PreparedTransfer out = {};
  uint16_t min_y = kH;
  uint16_t max_y = 0;
  uint8_t min_bx = kPitch;
  uint8_t max_bx = 0;

  if (black_passes < 1U) black_passes = 1U;
  if (black_passes > 7U) black_passes = 7U;
  if (white_passes < 1U) white_passes = 1U;
  if (white_passes > 7U) white_passes = 7U;

  for (uint16_t y = 0; y < kH; ++y) {
    if (g_row_active[y] == 0U) {
      continue;
    }

    const size_t row_off = static_cast<size_t>(y) * kPitch;
    const uint8_t *src = frame + row_off;
    uint8_t *dst_old = g_dma_old + row_off;
    uint8_t *dst_new = g_dma_new + row_off;
    uint32_t *st32_row = reinterpret_cast<uint32_t *>(g_state_buf + static_cast<size_t>(y) * kStateRowBytes);

    ++out.active_rows;
    bool row_drove_any = false;
    bool row_needs_more = false;

    for (uint8_t bx = 0; bx < kPitch; ++bx) {
      const uint8_t new_byte = src[bx];
      // Fast-path: 8 pixels already settled at this exact target byte -> 3-cycle skip!
      if (st32_row[bx] == g_settled_state_lut[new_byte]) {
        dst_old[bx] = new_byte;
        dst_new[bx] = new_byte;
        continue;
      }

      uint8_t *st = reinterpret_cast<uint8_t *>(&st32_row[bx]);
      uint8_t tgt_byte = new_byte;
      uint8_t drive_mask = 0;

      for (uint8_t pair = 0; pair < 4U; ++pair) {
        uint8_t s = st[pair];
        const uint8_t tgt_hi = (tgt_byte >> 7) & 1U;
        uint8_t dir_hi = (s >> 7) & 1U;
        uint8_t rem_hi = (s >> 4) & 0x07U;
        if (dir_hi != tgt_hi) {
          dir_hi = tgt_hi;
          rem_hi = tgt_hi ? white_passes : black_passes;
        }
        uint8_t dbit_hi = 0;
        if (rem_hi > 0U) {
          dbit_hi = 1U;
          --rem_hi;
          if (rem_hi > 0U) row_needs_more = true;
        }

        const uint8_t tgt_lo = (tgt_byte >> 6) & 1U;
        uint8_t dir_lo = (s >> 3) & 1U;
        uint8_t rem_lo = s & 0x07U;
        if (dir_lo != tgt_lo) {
          dir_lo = tgt_lo;
          rem_lo = tgt_lo ? white_passes : black_passes;
        }
        uint8_t dbit_lo = 0;
        if (rem_lo > 0U) {
          dbit_lo = 1U;
          --rem_lo;
          if (rem_lo > 0U) row_needs_more = true;
        }

        st[pair] = static_cast<uint8_t>(
            (dir_hi << 7) | (rem_hi << 4) | (dir_lo << 3) | rem_lo);
        drive_mask = static_cast<uint8_t>((drive_mask << 2) | (dbit_hi << 1) | dbit_lo);
        tgt_byte <<= 2;
      }

      dst_old[bx] = static_cast<uint8_t>(new_byte ^ drive_mask);
      dst_new[bx] = new_byte;

      if (drive_mask != 0U) {
        row_drove_any = true;
        if (bx < min_bx) min_bx = bx;
        if (bx > max_bx) max_bx = bx;
      }
    }

    if (row_drove_any) {
      out.has_drive = true;
      g_row_dirty_ram[y] = 1U;
      if (y < min_y) min_y = y;
      if (y > max_y) max_y = y;
    }

    g_row_active[y] = row_needs_more ? 1U : 0U;
    if (row_needs_more) {
      ++out.continuing_rows;
    }
  }

  if (!out.has_drive) {
    return out;
  }

  // Decide partial vs full AND pre-stage compact DMA buffers NOW (while BUSY is still low!)
  const uint16_t win_rows = static_cast<uint16_t>(max_y - min_y + 1U);
  const uint8_t win_cols = static_cast<uint8_t>(max_bx - min_bx + 1U);
  const uint32_t win_bytes = static_cast<uint32_t>(win_rows) * win_cols;

  if (use_partial_window && win_bytes < (kFrameBytes * 88U / 100U)) {
    // Sync any idle rows that happen to fall inside [min_y..max_y]
    for (uint16_t y = min_y; y <= max_y; ++y) {
      if (g_row_active[y] == 0U && g_row_dirty_ram[y] != 0U) {
        const size_t off = static_cast<size_t>(y) * kPitch;
        memcpy(g_dma_old + off, frame + off, kPitch);
        memcpy(g_dma_new + off, frame + off, kPitch);
        if (win_cols == kPitch) g_row_dirty_ram[y] = 0U;
      }
    }

    out.is_partial = true;
    out.ptl[0] = static_cast<uint8_t>(min_bx * 8U);
    out.ptl[1] = static_cast<uint8_t>(max_bx * 8U + 7U);
    out.ptl[2] = static_cast<uint8_t>(min_y >> 8);
    out.ptl[3] = static_cast<uint8_t>(min_y & 0xFFU);
    out.ptl[4] = static_cast<uint8_t>(max_y >> 8);
    out.ptl[5] = static_cast<uint8_t>(max_y & 0xFFU);
    out.ptl[6] = 0x00;  // PT_SCAN=0: gates only scan inside partial window
    out.tx_len_per_plane = win_bytes;

    if (win_cols == kPitch) {
      const size_t off = static_cast<size_t>(min_y) * kPitch;
      out.tx_old = g_dma_old + off;
      out.tx_new = g_dma_new + off;
    } else {
      uint8_t *dst_o = g_stage_old;
      uint8_t *dst_n = g_stage_new;
      for (uint16_t y = min_y; y <= max_y; ++y) {
        const size_t src_off = static_cast<size_t>(y) * kPitch + min_bx;
        memcpy(dst_o, g_dma_old + src_off, win_cols);
        memcpy(dst_n, g_dma_new + src_off, win_cols);
        dst_o += win_cols;
        dst_n += win_cols;
      }
      out.tx_old = g_stage_old;
      out.tx_new = g_stage_new;
    }
  } else {
    // Full frame: sync any idle dirty rows across whole panel
    for (uint16_t y = 0; y < kH; ++y) {
      if (g_row_active[y] == 0U && g_row_dirty_ram[y] != 0U) {
        const size_t off = static_cast<size_t>(y) * kPitch;
        memcpy(g_dma_old + off, frame + off, kPitch);
        memcpy(g_dma_new + off, frame + off, kPitch);
        g_row_dirty_ram[y] = 0U;
      }
    }
    out.is_partial = false;
    out.tx_old = g_dma_old;
    out.tx_new = g_dma_new;
    out.tx_len_per_plane = kFrameBytes;
  }

  return out;
}

// Pure zero-copy SPI DMA burst — runs immediately after BUSY rises!
uint32_t fire_prepared_transfer(const PreparedTransfer &tx) {
  const int64_t t0 = esp_timer_get_time();
  if (tx.is_partial) {
    epd_cmd(0x91);  // PTIN
    epd_cmd(0x90, tx.ptl, sizeof(tx.ptl));
  } else {
    epd_cmd(0x92);  // PTOU
  }
  if (!tx.single_plane_only) {
    epd_cmd(0x10, tx.tx_old, tx.tx_len_per_plane);
  }
  epd_cmd(0x13, tx.tx_new, tx.tx_len_per_plane);
  epd_cmd(0x12);  // DRF
  return static_cast<uint32_t>(esp_timer_get_time() - t0);
}

void run_silicon_probe_impl() {
  wait_ready_us(3000);
  ensure_panel_powered(g_cfg);

  Serial.println("\n================ HOLY GRAIL LIVE-STREAM TEST ================");
  // Test VCOM_VG=0x04 (VGH/VGL = +-16V -> +-31V!) vs VCOM_VD=0x00
  const uint8_t pwr_vg[5] = {0x03, 0x04, 0x3F, 0x3F, 0x03};
  epd_cmd(0x01, pwr_vg, 5);
  epd_cmd1(0x30, 0x31);  // 167.8 Hz (5.96 ms/frame)
  epd_cmd1(0x60, 0x00);
  epd_cmd1(0x82, 0x24);
  epd_cmd(0x92);

  // Build an ~8-second continuous VCOM-2x loop: 3 groups x 255 repeats x 3F = 2295 frames (~13.7s!)
  // Wait: let's make it ~7.5 seconds: 2 groups x 210 repeats x 3F = 1260 frames (~7.5s!)
  uint8_t vcom[44] = {0}, ww[42] = {0}, bw[42] = {0}, wb[42] = {0}, bb[42] = {0};
  for (uint8_t g = 0; g < 2; ++g) {
    set_lut_grp(vcom, g, 0x60, 2, 1, 0, 0, 210);
    set_lut_grp(ww,   g, 0xA0, 2, 1, 0, 0, 210);
    set_lut_grp(bw,   g, 0xA0, 2, 1, 0, 0, 210);
    set_lut_grp(wb,   g, 0x50, 2, 1, 0, 0, 210);
    set_lut_grp(bb,   g, 0x50, 2, 1, 0, 0, 210);
  }
  epd_cmd(0x20, vcom, sizeof(vcom));
  epd_cmd(0x21, ww, sizeof(ww));
  epd_cmd(0x22, bw, sizeof(bw));
  epd_cmd(0x23, wb, sizeof(wb));
  epd_cmd(0x24, bb, sizeof(bb));

  // Initial frame before 0x12: ALL WHITE
  memset(g_dma_new, 0xFF, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  epd_cmd(0x12);
  int64_t t0 = esp_timer_get_time();
  while (!is_busy() && (esp_timer_get_time() - t0) < 500) {}
  Serial.printf("[STREAM] 0x12 started! busy=%d\n", is_busy() ? 1 : 0);

  // Pattern 0 (t=0.8s): TOP HALF BLACK, BOTTOM HALF WHITE
  vTaskDelay(pdMS_TO_TICKS(800));
  memset(g_dma_new, 0x00, kFrameBytes / 2);
  memset(g_dma_new + kFrameBytes / 2, 0xFF, kFrameBytes / 2);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  Serial.printf("[STREAM] t=0.8s TOP-BLACK busy=%d\n", is_busy() ? 1 : 0);

  // Pattern 1 (t=2.2s): BOTTOM HALF BLACK, TOP HALF WHITE
  vTaskDelay(pdMS_TO_TICKS(1400));
  memset(g_dma_new, 0xFF, kFrameBytes / 2);
  memset(g_dma_new + kFrameBytes / 2, 0x00, kFrameBytes / 2);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  Serial.printf("[STREAM] t=2.2s BOT-BLACK busy=%d\n", is_busy() ? 1 : 0);

  // Pattern 2 (t=3.6s): BIG 32x32 CHECKERBOARD
  vTaskDelay(pdMS_TO_TICKS(1400));
  for (uint16_t y = 0; y < kH; ++y) {
    bool cy = ((y / 32U) & 1U) != 0U;
    for (uint8_t bx = 0; bx < kPitch; ++bx) {
      bool cx = ((bx / 4U) & 1U) != 0U;
      g_dma_new[y * kPitch + bx] = (cx ^ cy) ? 0x00 : 0xFF;
    }
  }
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  Serial.printf("[STREAM] t=3.6s CHECKER busy=%d\n", is_busy() ? 1 : 0);

  // Pattern 3 (t=5.0s): SOLID BLACK
  vTaskDelay(pdMS_TO_TICKS(1400));
  memset(g_dma_new, 0x00, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  Serial.printf("[STREAM] t=5.0s ALL-BLACK busy=%d\n", is_busy() ? 1 : 0);

  // Pattern 4 (t=6.2s): SOLID WHITE
  vTaskDelay(pdMS_TO_TICKS(1200));
  memset(g_dma_new, 0xFF, kFrameBytes);
  epd_cmd(0x13, g_dma_new, kFrameBytes);
  Serial.printf("[STREAM] t=6.2s ALL-WHITE busy=%d\n", is_busy() ? 1 : 0);

  uint32_t rem = wait_ready_us(10000);
  Serial.printf("[STREAM] DONE! rem=%luus total=%lums\n",
                (unsigned long)rem, (unsigned long)((esp_timer_get_time() - t0) / 1000LL));
  apply_fast_config(g_cfg, true);
  Serial.println("================ PROBE COMPLETE ================\n");
}

void scan_task(void *unused) {
  (void)unused;
  ESP_LOGI(kTag, "IL0373 fast scan task started on core %d", xPortGetCoreID());

  EpdTuneConfig cfg;
  portENTER_CRITICAL(&g_lock);
  cfg = g_cfg;
  g_config_dirty = false;
  portEXIT_CRITICAL(&g_lock);

  apply_fast_config(cfg, true);
  run_panel_clean(cfg, g_buffers[0]);
  g_last_activity_us = esp_timer_get_time();

  int64_t win_start_us = esp_timer_get_time();
  uint32_t win_scans = 0;
  uint32_t win_submits_base = 0;
  uint64_t win_busy_us = 0;
  uint64_t win_spi_us = 0;
  uint64_t win_pack_us = 0;
  uint64_t win_frame_us = 0;
  bool refresh_in_flight = false;
  int64_t refresh_launch_us = 0;
  uint32_t last_spi_us = 0;
  uint32_t last_pack_us = 0;

  while (g_running) {
    // 1. Check blocking control requests (clean / 3-color / ladder / config change)
    bool do_clean = false;
    bool do_crisp_bw = false;
    bool do_weather_diff = false;
    bool do_3c = false;
    bool do_3c_otp = false;
    bool do_ladder = false;
    bool do_probe = false;
    const uint8_t *crisp_frame = nullptr;
    const uint8_t *bw_3c = nullptr;
    const uint8_t *ylw_3c = nullptr;
    bool cfg_changed = false;
    TaskHandle_t sync_waiter = nullptr;

    portENTER_CRITICAL(&g_lock);
    if (g_config_dirty) {
      cfg = g_cfg;
      g_config_dirty = false;
      cfg_changed = true;
    }
    if (g_clean_req) {
      do_clean = true;
      g_clean_req = false;
      sync_waiter = g_sync_waiter;
      g_sync_waiter = nullptr;
    } else if (g_crisp_bw_req) {
      do_crisp_bw = true;
      crisp_frame = g_crisp_bw_frame;
      g_crisp_bw_req = false;
      sync_waiter = g_sync_waiter;
      g_sync_waiter = nullptr;
    } else if (g_weather_diff_req) {
      do_weather_diff = true;
      crisp_frame = g_crisp_bw_frame;
      g_weather_diff_req = false;
      sync_waiter = g_sync_waiter;
      g_sync_waiter = nullptr;
    } else if (g_ladder_req) {
      do_ladder = true;
      g_ladder_req = false;
      sync_waiter = g_sync_waiter;
      g_sync_waiter = nullptr;
    } else if (g_probe_req) {
      do_probe = true;
      g_probe_req = false;
      sync_waiter = g_sync_waiter;
      g_sync_waiter = nullptr;
    } else if (g_three_color_req) {
      do_3c = true;
      do_3c_otp = g_three_color_otp;
      bw_3c = g_three_color_bw;
      ylw_3c = g_three_color_ylw;
      g_three_color_req = false;
      sync_waiter = g_sync_waiter;
      g_sync_waiter = nullptr;
    }
    portEXIT_CRITICAL(&g_lock);

    if (do_clean || do_crisp_bw || do_weather_diff || do_3c || do_ladder || do_probe || cfg_changed) {
      if (refresh_in_flight) {
        wait_ready_us(2000);
        refresh_in_flight = false;
      }
      if (cfg_changed) {
        apply_fast_config(cfg, false);
      }
      if (do_clean) {
        uint8_t front_idx;
        portENTER_CRITICAL(&g_lock);
        front_idx = g_front_index;
        portEXIT_CRITICAL(&g_lock);
        run_panel_clean(cfg, g_buffers[front_idx]);
        g_last_activity_us = esp_timer_get_time();
      } else if (do_crisp_bw && crisp_frame) {
        run_crisp_bw_present(cfg, crisp_frame);
        g_last_activity_us = esp_timer_get_time();
      } else if (do_weather_diff && crisp_frame) {
        run_weather_diff_present(cfg, crisp_frame);
        g_last_activity_us = esp_timer_get_time();
      } else if (do_ladder) {
        run_visual_ladder_impl();
        g_last_activity_us = esp_timer_get_time();
      } else if (do_probe) {
        run_silicon_probe_impl();
        g_last_activity_us = esp_timer_get_time();
      } else if (do_3c && bw_3c && ylw_3c) {
        run_3color_present(cfg, bw_3c, ylw_3c, do_3c_otp);
        g_last_activity_us = esp_timer_get_time();
      }
      if (sync_waiter != nullptr) {
        xTaskNotifyGive(sync_waiter);
      }
      continue;
    }

    // 2. Accept pending double-buffer flip (overlapped with BUSY!)
    bool applied_flip = false;
    uint8_t front_idx = 0;
    uint16_t dirty_s = 0;
    uint16_t dirty_e = kH - 1;
    TaskHandle_t flip_waiter = nullptr;

    portENTER_CRITICAL(&g_lock);
    if (g_flip_req) {
      g_front_index ^= 1U;
      g_flip_req = false;
      ++g_submit_count;
      dirty_s = g_pending_dirty_start;
      dirty_e = g_pending_dirty_end;
      applied_flip = true;
      flip_waiter = g_flip_waiter;
      g_flip_waiter = nullptr;
    }
    front_idx = g_front_index;
    portEXIT_CRITICAL(&g_lock);

    const bool direct_drive =
        (cfg.lut_mode == 4U) || (cfg.lut_mode == 8U) || (cfg.lut_mode == 9U) ||
        (cfg.lut_mode == 0U && cfg.wb_frames == 0U && cfg.bw_frames == 0U &&
         cfg.bb_hold >= cfg.lut_frames && cfg.ww_hold >= cfg.lut_frames);
    const uint8_t row_passes =
        (cfg.black_passes > cfg.white_passes) ? cfg.black_passes : cfg.white_passes;

    const uint8_t *frame = g_buffers[front_idx];
    if (applied_flip) {
      mark_changed_rows(frame, dirty_s, dirty_e, direct_drive ? row_passes : 1U);
    }
    if (flip_waiter != nullptr) {
      xTaskNotifyGive(flip_waiter);
    }

    // 3. Pack + pre-stage next transfer completely in parallel with in-flight BUSY!
    const int64_t pack_t0 = esp_timer_get_time();
    PreparedTransfer tx = direct_drive
        ? prepare_direct_drive_transfer(frame, row_passes, cfg.partial_window)
        : prepare_multipass_transfer(frame, cfg.black_passes, cfg.white_passes, cfg.partial_window);
    const uint32_t pack_us = static_cast<uint32_t>(esp_timer_get_time() - pack_t0);

    // 4. Wait via hardware ISR for previous DRF to finish
    if (refresh_in_flight) {
      wait_ready_us(2000);
      const uint32_t busy_us =
          static_cast<uint32_t>(esp_timer_get_time() - refresh_launch_us);
      refresh_in_flight = false;

      ++win_scans;
      win_busy_us += busy_us;
      win_spi_us += last_spi_us;
      win_pack_us += last_pack_us;
      win_frame_us += (busy_us + last_spi_us);

      portENTER_CRITICAL(&g_lock);
      ++g_vsync_count;
      g_stats.total_scans = g_vsync_count;
      portEXIT_CRITICAL(&g_lock);
    }

    // 5. Fire pre-staged DMA transfer immediately!
    if (tx.has_drive) {
      ensure_panel_powered(cfg);
      last_spi_us = fire_prepared_transfer(tx);
      last_pack_us = pack_us;
      refresh_launch_us = esp_timer_get_time();
      refresh_in_flight = true;
      g_last_activity_us = refresh_launch_us;

      // Wait briefly (typically 5-20us!) for BUSY pin to assert LOW after 0x12
      const int64_t assert_deadline = refresh_launch_us + 200LL;
      while (!is_busy() && esp_timer_get_time() < assert_deadline) {
      }

      portENTER_CRITICAL(&g_lock);
      g_drive_pending = (tx.continuing_rows != 0U) || g_flip_req;
      g_stats.last_dirty_rows = tx.active_rows;
      g_stats.last_dirty_bytes = tx.single_plane_only ? tx.tx_len_per_plane : (tx.tx_len_per_plane * 2U);
      g_stats.powered_on = g_panel_powered;
      portEXIT_CRITICAL(&g_lock);
    } else {
      portENTER_CRITICAL(&g_lock);
      g_drive_pending = g_flip_req;
      g_stats.powered_on = g_panel_powered;
      portEXIT_CRITICAL(&g_lock);

      if (g_panel_powered && (esp_timer_get_time() - g_last_activity_us) > kIdlePowerOffUs) {
        power_off_panel();
        portENTER_CRITICAL(&g_lock);
        g_stats.powered_on = false;
        portEXIT_CRITICAL(&g_lock);
      }
      vTaskDelay(1);
    }

    // 6. Update 1-second rolling telemetry
    const int64_t now_us = esp_timer_get_time();
    if ((now_us - win_start_us) >= 1000000LL) {
      const float elapsed_s = static_cast<float>(now_us - win_start_us) / 1000000.0f;
      uint32_t cur_submits = 0;
      portENTER_CRITICAL(&g_lock);
      cur_submits = g_submit_count;
      g_stats.scan_fps = static_cast<float>(win_scans) / elapsed_s;
      g_stats.submit_fps = static_cast<float>(cur_submits - win_submits_base) / elapsed_s;
      g_stats.total_submits = cur_submits;
      if (win_scans > 0U) {
        g_stats.avg_busy_us = static_cast<uint32_t>(win_busy_us / win_scans);
        g_stats.avg_spi_us = static_cast<uint32_t>(win_spi_us / win_scans);
        g_stats.avg_pack_us = static_cast<uint32_t>(win_pack_us / win_scans);
        g_stats.avg_frame_us = static_cast<uint32_t>(win_frame_us / win_scans);
      }
      g_stats.powered_on = g_panel_powered;
      portEXIT_CRITICAL(&g_lock);

      win_submits_base = cur_submits;
      win_scans = 0;
      win_busy_us = 0;
      win_spi_us = 0;
      win_pack_us = 0;
      win_frame_us = 0;
      win_start_us = now_us;
    }
  }

  if (refresh_in_flight) {
    wait_ready_us(2000);
  }
  power_off_panel();
  g_scan_task = nullptr;
  vTaskDelete(nullptr);
}

void sanitize_dirty(uint16_t y, uint16_t h, uint16_t &start, uint16_t &end) {
  if (h == 0U) {
    start = 0;
    end = kH - 1;
    return;
  }
  start = (y >= kH) ? (kH - 1) : y;
  uint32_t last = static_cast<uint32_t>(y) + h - 1U;
  end = (last >= kH) ? (kH - 1) : static_cast<uint16_t>(last);
}

}  // namespace

bool epd_video_init() {
  if (g_initialized) return true;
  build_settled_state_lut();

  // Enable V2.4/V2.4.1 EPD power rail (GPIO 12) and auxiliary 3.3V LDO (GPIO 19)
  gpio_config_t pwr_cfg = {};
  pwr_cfg.mode = GPIO_MODE_OUTPUT;
  pwr_cfg.pin_bit_mask = (1ULL << 12) | (1ULL << 19);
  gpio_config(&pwr_cfg);
  gpio_set_level(GPIO_NUM_12, 1);
  gpio_set_level(GPIO_NUM_19, 1);
  vTaskDelay(pdMS_TO_TICKS(50));

  gpio_config_t out_cfg = {};
  out_cfg.mode = GPIO_MODE_OUTPUT;
  out_cfg.pin_bit_mask = (1ULL << t5_hw::kPinCs) |
                         (1ULL << t5_hw::kPinDc) |
                         (1ULL << t5_hw::kPinRst);
  gpio_config(&out_cfg);
  cs_high();
  dc_data();
  gpio_set_level(static_cast<gpio_num_t>(t5_hw::kPinRst), 1);

  gpio_config_t in_cfg = {};
  in_cfg.mode = GPIO_MODE_INPUT;
  in_cfg.intr_type = GPIO_INTR_POSEDGE;  // Rising edge = BUSY -> READY!
  in_cfg.pin_bit_mask = (1ULL << t5_hw::kPinBusy);
  gpio_config(&in_cfg);

  gpio_install_isr_service(0);
  gpio_isr_handler_add(static_cast<gpio_num_t>(t5_hw::kPinBusy), busy_rising_isr, nullptr);

  g_buffers[0] = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  g_buffers[1] = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  g_prev_frame = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  g_state_buf  = static_cast<uint8_t *>(heap_caps_malloc(kStateBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  g_dma_old    = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_DMA));
  g_dma_new    = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_DMA));
  g_stage_old  = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_DMA));
  g_stage_new  = static_cast<uint8_t *>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_DMA));

  if (!g_buffers[0] || !g_buffers[1] || !g_prev_frame || !g_state_buf ||
      !g_dma_old || !g_dma_new || !g_stage_old || !g_stage_new) {
    ESP_LOGE(kTag, "buffer allocation failed");
    return false;
  }

  memset(g_buffers[0], 0xFF, kFrameBytes);
  memset(g_buffers[1], 0xFF, kFrameBytes);
  memset(g_prev_frame, 0xFF, kFrameBytes);
  memset(g_state_buf, 0x88, kStateBytes);
  memset(g_dma_old, 0xFF, kFrameBytes);
  memset(g_dma_new, 0xFF, kFrameBytes);
  memset(g_row_active, 0, sizeof(g_row_active));
  memset(g_row_dirty_ram, 0, sizeof(g_row_dirty_ram));

  probe_il0373_boot_registers();

  if (!init_spi_bus(g_cfg.spi_hz)) {
    ESP_LOGE(kTag, "SPI init failed");
    return false;
  }

  g_initialized = true;
  return true;
}

bool epd_video_start() {
  if (!g_initialized && !epd_video_init()) return false;
  if (g_running) return true;

  g_running = true;
  // Pin dedicated EPD DMA/ISR scan engine to Core 0 while Arduino loopTask / Game Boy
  // runs completely uncontested at 240MHz on Core 1!
  BaseType_t rc = xTaskCreatePinnedToCore(
      scan_task,
      "epd_scan",
      4096,
      nullptr,
      5,
      &g_scan_task,
      0);
  if (rc != pdPASS) {
    g_running = false;
    return false;
  }
  return true;
}

void epd_video_shutdown() {
  g_running = false;
  while (g_scan_task != nullptr) {
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

uint8_t *epd_video_get_backbuffer() {
  portENTER_CRITICAL(&g_lock);
  uint8_t idx = g_front_index ^ 1U;
  portEXIT_CRITICAL(&g_lock);
  return g_buffers[idx];
}

size_t epd_video_get_backbuffer_size() {
  return kFrameBytes;
}

bool epd_video_submit(uint16_t dirty_y, uint16_t dirty_height) {
  if (!g_running) return false;
  uint16_t s, e;
  sanitize_dirty(dirty_y, dirty_height, s, e);

  bool accepted = false;
  portENTER_CRITICAL(&g_lock);
  if (!g_flip_req) {
    g_pending_dirty_start = s;
    g_pending_dirty_end = e;
    g_flip_waiter = nullptr;
    g_flip_req = true;
    g_drive_pending = true;
    accepted = true;
  }
  portEXIT_CRITICAL(&g_lock);
  return accepted;
}

void epd_video_flip(uint16_t dirty_y, uint16_t dirty_height) {
  if (!g_running) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);
  uint16_t s, e;
  sanitize_dirty(dirty_y, dirty_height, s, e);

  portENTER_CRITICAL(&g_lock);
  g_pending_dirty_start = s;
  g_pending_dirty_end = e;
  g_flip_waiter = self;
  g_flip_req = true;
  g_drive_pending = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

bool epd_video_can_submit() {
  portENTER_CRITICAL(&g_lock);
  bool ok = g_running && !g_flip_req;
  portEXIT_CRITICAL(&g_lock);
  return ok;
}

bool epd_video_is_driving() {
  portENTER_CRITICAL(&g_lock);
  bool d = g_drive_pending;
  portEXIT_CRITICAL(&g_lock);
  return d;
}

uint32_t epd_video_get_vsync_count() {
  return g_vsync_count;
}

void epd_video_clean() {
  if (!g_running) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);

  portENTER_CRITICAL(&g_lock);
  g_sync_waiter = self;
  g_clean_req = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void epd_video_present_crisp_bw(const uint8_t *native_128x296) {
  if (!g_running || !native_128x296) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);

  portENTER_CRITICAL(&g_lock);
  g_crisp_bw_frame = native_128x296;
  g_sync_waiter = self;
  g_crisp_bw_req = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void epd_video_present_weather_diff(const uint8_t *native_128x296) {
  if (!g_running || !native_128x296) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);

  portENTER_CRITICAL(&g_lock);
  g_crisp_bw_frame = native_128x296;
  g_sync_waiter = self;
  g_weather_diff_req = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void epd_video_present_3color(
    const uint8_t *bw_native_128x296,
    const uint8_t *yellow_native_128x296,
    bool use_otp) {
  if (!g_running || !bw_native_128x296 || !yellow_native_128x296) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);

  portENTER_CRITICAL(&g_lock);
  g_three_color_bw = bw_native_128x296;
  g_three_color_ylw = yellow_native_128x296;
  g_three_color_otp = use_otp;
  g_sync_waiter = self;
  g_three_color_req = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void epd_video_run_visual_ladder() {
  if (!g_running) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);

  portENTER_CRITICAL(&g_lock);
  g_sync_waiter = self;
  g_ladder_req = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void epd_video_run_silicon_probe() {
  if (!g_running) return;
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  (void)ulTaskNotifyTake(pdTRUE, 0);

  portENTER_CRITICAL(&g_lock);
  g_sync_waiter = self;
  g_probe_req = true;
  portEXIT_CRITICAL(&g_lock);

  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void epd_video_set_profile(EpdSpeedProfile profile) {
  uint8_t idx = static_cast<uint8_t>(profile);
  if (idx >= static_cast<uint8_t>(EpdSpeedProfile::Count)) {
    idx = static_cast<uint8_t>(EpdSpeedProfile::Turbo);
  }
  portENTER_CRITICAL(&g_lock);
  g_profile = static_cast<EpdSpeedProfile>(idx);
  g_cfg = kProfiles[idx];
  g_config_dirty = true;
  portEXIT_CRITICAL(&g_lock);
}

EpdSpeedProfile epd_video_get_profile() {
  portENTER_CRITICAL(&g_lock);
  EpdSpeedProfile p = g_profile;
  portEXIT_CRITICAL(&g_lock);
  return p;
}

EpdTuneConfig epd_video_get_config() {
  portENTER_CRITICAL(&g_lock);
  EpdTuneConfig c = g_cfg;
  portEXIT_CRITICAL(&g_lock);
  return c;
}

void epd_video_set_custom(const EpdTuneConfig &cfg) {
  portENTER_CRITICAL(&g_lock);
  g_cfg = cfg;
  g_config_dirty = true;
  portEXIT_CRITICAL(&g_lock);
}

EpdVideoStats epd_video_get_stats() {
  portENTER_CRITICAL(&g_lock);
  EpdVideoStats s = g_stats;
  portEXIT_CRITICAL(&g_lock);
  return s;
}

const char *epd_video_profile_name(EpdSpeedProfile profile) {
  uint8_t idx = static_cast<uint8_t>(profile);
  if (idx >= static_cast<uint8_t>(EpdSpeedProfile::Count)) return "CUSTOM";
  return kProfiles[idx].name;
}

const char *epd_video_chip_info() {
  return g_chip_info_str;
}
