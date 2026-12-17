#include <Arduino.h>
#include <esp_timer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_pins.h"
#include "epd_video.h"
#include "mono_canvas.h"
#include "weather_noaa.h"

namespace {

constexpr uint16_t kLW = t5_hw::kLogicalWidth;      // 296
constexpr uint16_t kLH = t5_hw::kLogicalHeight;     // 128
constexpr size_t kLBytes = t5_hw::kLogicalBufBytes; // 4736

uint8_t g_canvas[kLBytes];
uint32_t g_wx_fast_burst_steps = 0;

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

void apply_weather_partial_epd_config() {
  epd_video_set_profile(EpdSpeedProfile::Sharp);
  EpdTuneConfig cfg = epd_video_get_config();
  // Datasheet-spec IL0373 / GxEPD2_290_T5 +-11.0V (0x2B) B/W differential configuration:
  //   - VDH=0x2B (+11.0V) / VDL=0x2B (-11.0V) against VGH/VGL=+-16.0V gives unselected
  //     n-channel TFTs V_gs = -16V - (-11V) = -5.0V hard cutoff (eliminates subthreshold
  //     half-wave negative rectification on shared horizontal source lines).
  //   - 100 Hz (0x3A) + TCON=0x22 + VCOM_DC=0x08 (-0.50V) + full-SRAM 0x92 active 0V clamp
  //     keeps static text pitch-black while animating ONLY changing Tamagotchi pixels.
  cfg.name = "WX-DIFF";
  cfg.pll = 0x3A;          // 100 Hz (10.2ms/frame)
  cfg.tcon = 0x22;         // Factory 12-clk non-overlap TCON
  cfg.lut_mode = 0;        // Flat VCOM=VCOM_DC (0V swing) differential
  cfg.wb_frames = 6;
  cfg.bw_frames = 8;
  cfg.lut_frames = 8;
  cfg.black_passes = 4;
  cfg.white_passes = 4;
  cfg.bb_hold = 0;
  cfg.ww_hold = 0;
  cfg.vdh = 0x2B;          // +11.0V datasheet spec (V_gs_off = -5.0V cutoff)
  cfg.vdl = 0x2B;          // -11.0V datasheet spec (V_gs_off = -5.0V cutoff)
  cfg.btst = 0x17;         // Datasheet strength 3 / 6.58us min-off for 47uH inductor
  cfg.cdi = 0xD7;          // Floating border
  cfg.vcom_dc = 0x08;      // -0.50V kickback-matched VCOM_DC
  cfg.spi_hz = 10000000;   // Rock-solid 10 MHz SPI
  cfg.partial_window = false;
  epd_video_set_custom(cfg);
}

void print_help() {
  EpdTuneConfig cfg = epd_video_get_config();
  EpdVideoStats st = epd_video_get_stats();
  Serial.println("\n--- TTGO T5 V2.4.1 NOAA Weather + 1996 Tamagotchi ---");
  Serial.printf("Silicon: %s\n", epd_video_chip_info());
  Serial.printf("Profile=%s  PLL=0x%02X  VDH/VDL=0x%02X/0x%02X  VCOM=0x%02X  SPI=%.1fMHz\n",
                cfg.name, cfg.pll, cfg.vdh, cfg.vdl,
                static_cast<unsigned>(cfg.vcom_dc & 0xFF),
                cfg.spi_hz / 1000000.0f);
  Serial.printf("Last step: busy=%.2fms  spi=%.2fms  changed_bytes=%lu\n",
                st.avg_busy_us / 1000.0f, st.avg_spi_us / 1000.0f,
                static_cast<unsigned long>(st.last_dirty_bytes));
  Serial.println("Commands:");
  Serial.println("  n <-1..8> : Preview Tamagotchi weather scene (-1=live NOAA, 0=Sun 1=Night 2=PtCldDay 3=PtCldNight 4=Cloudy 5=Fog 6=Rain 7=Storm 8=Snow)");
  Serial.println("  y <1..200>: Run N rapid differential steps as a stress test");
  Serial.println("  v <hex>   : Set VCOM_DC register (default 0x08 = -0.50V)");
  Serial.println("  r         : Force immediate NOAA weather fetch + crisp full redraw");
  Serial.println("  c         : Charge-balanced panel clean");
  Serial.println("  h / ?     : Show this help");
}

void handle_serial_line(char *line) {
  while (*line == ' ' || *line == '\r' || *line == '\n') ++line;
  if (*line == '\0') return;

  if (line[0] == 'h' || line[0] == '?') {
    print_help();
    return;
  }
  if (line[0] == 'r' && line[1] == '\0') {
    Serial.println("[WX] Forcing NOAA refresh...");
    weather_noaa_force_refresh();
    return;
  }
  if (line[0] == 'c' && line[1] == '\0') {
    Serial.println("[EPD] Cleaning panel...");
    epd_video_clean();
    return;
  }
  if (line[1] != ' ') return;

  if (line[0] == 'n') {
    int pv = atoi(line + 2);
    weather_noaa_set_preview(static_cast<int8_t>(pv));
    Serial.printf("Weather preview -> %d (-1=live NOAA)\n", pv);
    return;
  }
  if (line[0] == 'y') {
    int steps = atoi(line + 2);
    if (steps > 0 && steps <= 200) {
      g_wx_fast_burst_steps = static_cast<uint32_t>(steps);
      Serial.printf("Queued %d fast differential steps\n", steps);
    }
    return;
  }
  if (line[0] == 'v') {
    int val = strtol(line + 2, nullptr, 0);
    EpdTuneConfig cfg = epd_video_get_config();
    cfg.vcom_dc = static_cast<int16_t>(val);
    epd_video_set_custom(cfg);
    Serial.printf("Set VCOM_DC = 0x%02X\n", val & 0xFF);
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
      if (i == 2 || i == 3) {
        Serial.println("[BTN] Refreshing NOAA weather...");
        weather_noaa_force_refresh();
      }
    }
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== TTGO T5 V2.4.1 NOAA Weather + Tamagotchi ===");

  pinMode(t5_hw::kPinBtn1, INPUT);
  pinMode(t5_hw::kPinBtn2, INPUT);
  pinMode(t5_hw::kPinBtn3, INPUT);
  pinMode(t5_hw::kPinBtnBoot, INPUT_PULLUP);

  if (!epd_video_init() || !epd_video_start()) {
    Serial.println("FATAL: epd_video startup failed!");
    while (true) delay(1000);
  }

  apply_weather_partial_epd_config();
  epd_video_clean();
  weather_noaa_start();
  print_help();
}

void loop() {
  poll_serial();
  poll_buttons();

  static uint32_t last_wx_anim_ms = 0;
  static uint32_t wx_anim_tick = 0;
  static uint32_t last_crisp_rev = 0;

  const uint32_t cur_rev = weather_noaa_get_revision();
  if (cur_rev == 0U) {
    // Keep EPD DMA & HV booster quiet during initial WiFi connect + NOAA TLS fetch
    vTaskDelay(pdMS_TO_TICKS(100));
    return;
  }

  if (cur_rev != last_crisp_rev) {
    // Fresh official NOAA data arrived -> ONE deep 50 Hz full-panel snow-white wipe
    // + 10-pass jet-black print so all static weather info is razor sharp.
    last_crisp_rev = cur_rev;
    weather_noaa_render(g_canvas, wx_anim_tick);
    uint8_t *back = epd_video_get_backbuffer();
    mono_rotate_landscape_to_native(g_canvas, back);
    epd_video_present_crisp_bw(back);
    last_wx_anim_ms = millis();
    return;
  }

  const uint32_t now_ms = millis();
  const uint32_t step_interval_ms = (g_wx_fast_burst_steps > 0U) ? 80U : 3500U;
  if (now_ms - last_wx_anim_ms < step_interval_ms) {
    vTaskDelay(pdMS_TO_TICKS(10));
    return;
  }
  if (g_wx_fast_burst_steps > 0U) {
    --g_wx_fast_burst_steps;
  }

  weather_noaa_render(g_canvas, ++wx_anim_tick);
  uint8_t *back = epd_video_get_backbuffer();
  mono_rotate_landscape_to_native(g_canvas, back);
  epd_video_present_weather_diff(back);
  last_wx_anim_ms = millis();
}
