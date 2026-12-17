#include "weather_noaa.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "board_pins.h"
#include "mono_canvas.h"
#include "weather_font.h"

#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"
#else
#define TTGO_WIFI_SSID "YOUR_WIFI_SSID"
#define TTGO_WIFI_PASS "YOUR_WIFI_PASSWORD"
#endif

namespace {

constexpr uint16_t kW = t5_hw::kLogicalWidth;   // 296
constexpr uint16_t kH = t5_hw::kLogicalHeight;  // 128
constexpr uint16_t kPitch = t5_hw::kLogicalPitch;
constexpr size_t kBufBytes = t5_hw::kLogicalBufBytes;

// WiFi credentials & Official NOAA/NWS endpoints for ZIP 94086 (Sunnyvale, CA -> MTR/95,85)
constexpr const char *kWifiSsid = TTGO_WIFI_SSID;
constexpr const char *kWifiPass = TTGO_WIFI_PASS;
constexpr const char *kUserAgent = "ttgo-t5-weather/1.0 (samccone@github)";
constexpr const char *kNoaaHourlyUrl = "https://api.weather.gov/gridpoints/MTR/95,85/forecast/hourly";
constexpr const char *kNoaaForecastUrl = "https://api.weather.gov/gridpoints/MTR/95,85/forecast";
constexpr const char *kNoaaStationUrl = "https://api.weather.gov/stations/KSJC/observations/latest";
constexpr uint32_t kRefreshIntervalMs = 10U * 60U * 1000U;  // Refresh every 10 minutes

enum WxScene : uint8_t {
  WX_SUNNY = 0,
  WX_CLEAR_NIGHT = 1,
  WX_PARTLY_CLOUDY_DAY = 2,
  WX_PARTLY_CLOUDY_NIGHT = 3,
  WX_CLOUDY = 4,
  WX_FOG = 5,
  WX_RAIN = 6,
  WX_STORM = 7,
  WX_SNOW = 8,
  WX_COUNT = 9,
};

struct ForecastPeriod {
  char name[14];       // e.g. "TONIGHT", "MON", "MON NT"
  int16_t temp_f;
  char short_lbl[10];  // e.g. "CLEAR", "SUNNY", "FOG", "RAIN"
  bool is_day;
  bool valid;
};

struct WeatherData {
  bool valid;
  bool wifi_connected;
  bool fetching;
  int8_t rssi;
  char status_msg[28];

  int16_t temp_f;
  int16_t hi_f;
  int16_t lo_f;
  int16_t humidity;
  int16_t pop;          // % precipitation probability
  char wind_str[16];    // e.g. "2MPH W"
  char cond_str[32];    // e.g. "MOSTLY CLEAR"
  bool is_daytime;
  bool has_frost;
  WxScene scene;
  uint32_t last_update_ms;
  char updated_hm[10];  // e.g. "8:05PM"
  ForecastPeriod periods[3];
};

portMUX_TYPE g_wx_lock = portMUX_INITIALIZER_UNLOCKED;
WeatherData g_wx = {};
volatile bool g_force_refresh = false;
volatile int8_t g_preview_scene = -1;
volatile uint32_t g_wx_rev = 0;
bool g_net_started = false;

// =========================================================================
// LIGHTWEIGHT STREAMING JSON PARSING HELPERS (ZERO HEAP BLOAT!)
// =========================================================================

// Read up to max_bytes from an HTTPS URL (stops early cleanly for huge hourly JSON!)
bool https_fetch_prefix(const char *url, char *out_buf, size_t max_bytes, size_t &out_len) {
  out_len = 0;
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(12);

  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(12000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  if (!http.begin(client, url)) {
    return false;
  }
  http.addHeader("User-Agent", kUserAgent);
  http.addHeader("Accept", "application/geo+json");

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[WX] HTTP %d for %s\n", code, url);
    http.end();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  const uint32_t deadline = millis() + 10000U;
  while (out_len + 1 < max_bytes && millis() < deadline) {
    int avail = stream->available();
    if (avail > 0) {
      size_t want = max_bytes - 1 - out_len;
      if (static_cast<size_t>(avail) < want) want = static_cast<size_t>(avail);
      int n = stream->readBytes(reinterpret_cast<uint8_t *>(out_buf + out_len), want);
      if (n > 0) out_len += static_cast<size_t>(n);
    } else if (!stream->connected()) {
      break;
    } else {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  out_buf[out_len] = '\0';
  http.end();
  return out_len > 128U;
}

const char *find_key(const char *hay, const char *key, const char *limit = nullptr) {
  if (!hay || !key) return nullptr;
  char pat[48];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(hay, pat);
  if (!p || (limit && p >= limit)) return nullptr;
  p += strlen(pat);
  while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':')) ++p;
  if (limit && p >= limit) return nullptr;
  return p;
}

bool json_get_int(const char *obj, const char *key, int16_t &out, const char *limit = nullptr) {
  const char *p = find_key(obj, key, limit);
  if (!p) return false;
  if (strncmp(p, "null", 4) == 0) return false;
  if (*p == '{') {
    // Nested NOAA quantitative value: { "unitCode": ..., "value": 58 }
    p = find_key(p, "value", limit);
    if (!p || strncmp(p, "null", 4) == 0) return false;
  }
  char *endp = nullptr;
  float fv = strtof(p, &endp);
  if (endp == p) return false;
  out = static_cast<int16_t>(lroundf(fv));
  return true;
}

bool json_get_float(const char *obj, const char *key, float &out, const char *limit = nullptr) {
  const char *p = find_key(obj, key, limit);
  if (!p) return false;
  if (strncmp(p, "null", 4) == 0) return false;
  if (*p == '{') {
    p = find_key(p, "value", limit);
    if (!p || strncmp(p, "null", 4) == 0) return false;
  }
  char *endp = nullptr;
  float fv = strtof(p, &endp);
  if (endp == p) return false;
  out = fv;
  return true;
}

bool json_get_bool(const char *obj, const char *key, bool &out, const char *limit = nullptr) {
  const char *p = find_key(obj, key, limit);
  if (!p) return false;
  if (strncmp(p, "true", 4) == 0) { out = true; return true; }
  if (strncmp(p, "false", 5) == 0) { out = false; return true; }
  return false;
}

bool json_get_str(const char *obj, const char *key, char *dst, size_t dst_sz, const char *limit = nullptr) {
  const char *p = find_key(obj, key, limit);
  if (!p || *p != '"') return false;
  ++p;
  size_t i = 0;
  while (*p && *p != '"' && (!limit || p < limit) && i + 1 < dst_sz) {
    if (*p == '\\' && *(p + 1)) ++p;
    dst[i++] = *p++;
  }
  dst[i] = '\0';
  return true;
}

bool ci_contains(const char *hay, const char *needle) {
  if (!hay || !needle) return false;
  const size_t nlen = strlen(needle);
  for (const char *p = hay; *p; ++p) {
    size_t k = 0;
    while (k < nlen && p[k] && tolower(static_cast<unsigned char>(p[k])) == tolower(static_cast<unsigned char>(needle[k]))) {
      ++k;
    }
    if (k == nlen) return true;
  }
  return false;
}

WxScene classify_scene(const char *cond, bool is_day) {
  if (ci_contains(cond, "thunder") || ci_contains(cond, "storm") || ci_contains(cond, "t-storm")) {
    return WX_STORM;
  }
  if (ci_contains(cond, "snow") || ci_contains(cond, "flurr") || ci_contains(cond, "sleet") || ci_contains(cond, "blizzard")) {
    return WX_SNOW;
  }
  if (ci_contains(cond, "rain") || ci_contains(cond, "shower") || ci_contains(cond, "drizzle")) {
    return WX_RAIN;
  }
  if (ci_contains(cond, "fog") || ci_contains(cond, "mist") || ci_contains(cond, "haze") || ci_contains(cond, "smoke")) {
    return WX_FOG;
  }
  if (ci_contains(cond, "overcast") || ci_contains(cond, "mostly cloudy") ||
      (ci_contains(cond, "cloudy") && !ci_contains(cond, "partly"))) {
    return WX_CLOUDY;
  }
  if (ci_contains(cond, "partly") || ci_contains(cond, "few") || ci_contains(cond, "scattered")) {
    return is_day ? WX_PARTLY_CLOUDY_DAY : WX_PARTLY_CLOUDY_NIGHT;
  }
  return is_day ? WX_SUNNY : WX_CLEAR_NIGHT;
}

void abbreviate_cond(const char *full, char *dst, size_t sz) {
  if (ci_contains(full, "thunder")) snprintf(dst, sz, "STORM");
  else if (ci_contains(full, "snow")) snprintf(dst, sz, "SNOW");
  else if (ci_contains(full, "rain") || ci_contains(full, "shower")) snprintf(dst, sz, "RAIN");
  else if (ci_contains(full, "fog")) snprintf(dst, sz, "FOG");
  else if (ci_contains(full, "frost")) snprintf(dst, sz, "FROST");
  else if (ci_contains(full, "partly")) snprintf(dst, sz, "PT CLD");
  else if (ci_contains(full, "cloudy")) snprintf(dst, sz, "CLOUDY");
  else if (ci_contains(full, "sunny")) snprintf(dst, sz, "SUNNY");
  else if (ci_contains(full, "clear")) snprintf(dst, sz, "CLEAR");
  else {
    size_t i = 0;
    while (full[i] && i + 1 < sz && i < 6) {
      dst[i] = static_cast<char>(toupper(static_cast<unsigned char>(full[i])));
      ++i;
    }
    dst[i] = '\0';
  }
}

void abbreviate_period_name(const char *raw, char *dst, size_t sz) {
  if (ci_contains(raw, "Tonight")) snprintf(dst, sz, "TONIGHT");
  else if (ci_contains(raw, "Today") || ci_contains(raw, "Afternoon")) snprintf(dst, sz, "TODAY");
  else if (ci_contains(raw, "Overnight")) snprintf(dst, sz, "OVRNGHT");
  else {
    // e.g. "Monday Night" -> "MON NT", "Tuesday" -> "TUE"
    char d3[4] = {0};
    for (int i = 0; i < 3 && raw[i]; ++i) {
      d3[i] = static_cast<char>(toupper(static_cast<unsigned char>(raw[i])));
    }
    if (ci_contains(raw, "Night")) snprintf(dst, sz, "%s NT", d3);
    else snprintf(dst, sz, "%s", d3);
  }
}

void format_local_hm(char *dst, size_t sz) {
  struct tm ti;
  if (getLocalTime(&ti, 50)) {
    int hr = ti.tm_hour;
    const char *ampm = (hr >= 12) ? "PM" : "AM";
    hr = hr % 12;
    if (hr == 0) hr = 12;
    snprintf(dst, sz, "%d:%02d%s", hr, ti.tm_min, ampm);
  } else {
    dst[0] = '\0';
  }
}

// Parse NOAA period objects out of a JSON buffer (starting at "periods")
bool fetch_all_noaa_94086(WeatherData &dst) {
  // Single reusable 8KB static buffer (never fragments heap!)
  static char s_buf[8192];
  size_t len = 0;
  bool got_hourly = false;
  bool got_forecast = false;

  // 1. Fetch hyper-local 94086 current-hour NOAA gridpoint MTR/95,85 (first ~3.8KB has periods[0..1]!)
  if (https_fetch_prefix(kNoaaHourlyUrl, s_buf, 3800, len)) {
    const char *per = strstr(s_buf, "\"periods\"");
    if (per) {
      const char *p1 = strstr(per, "\"number\"");
      const char *p2 = p1 ? strstr(p1 + 8, "\"number\"") : nullptr;
      if (p1) {
        int16_t tf = 0, rh = 0, pop = 0;
        bool day = true;
        char ws[20] = "", wd[8] = "", sf[32] = "";
        if (json_get_int(p1, "temperature", tf, p2)) {
          dst.temp_f = tf;
          got_hourly = true;
        }
        if (json_get_bool(p1, "isDaytime", day, p2)) dst.is_daytime = day;
        if (json_get_int(p1, "relativeHumidity", rh, p2)) dst.humidity = rh;
        if (json_get_int(p1, "probabilityOfPrecipitation", pop, p2)) dst.pop = pop;
        json_get_str(p1, "windSpeed", ws, sizeof(ws), p2);
        json_get_str(p1, "windDirection", wd, sizeof(wd), p2);
        if (ws[0]) {
          // Compact "2 mph" -> "2MPH"
          int mph = atoi(ws);
          snprintf(dst.wind_str, sizeof(dst.wind_str), "%dMPH %s", mph, wd);
        }
        if (json_get_str(p1, "shortForecast", sf, sizeof(sf), p2) && sf[0]) {
          snprintf(dst.cond_str, sizeof(dst.cond_str), "%s", sf);
        }
        Serial.printf("[WX] NOAA 94086 hourly: %dF day=%d rh=%d%% pop=%d%% wind=%s cond=%s\n",
                      dst.temp_f, dst.is_daytime ? 1 : 0, dst.humidity, dst.pop, dst.wind_str, dst.cond_str);
      }
    }
  }

  // 2. Fetch 94086 7-day forecast (first 7.8KB covers periods 1..4 = Tonight/Today + Next 3!)
  if (https_fetch_prefix(kNoaaForecastUrl, s_buf, sizeof(s_buf), len)) {
    const char *per = strstr(s_buf, "\"periods\"");
    if (per) {
      const char *cur = per;
      int16_t hi = -999, lo = 999;
      int slot = 0;
      for (int idx = 0; idx < 4; ++idx) {
        const char *p = strstr(cur, "\"number\"");
        if (!p) break;
        const char *nxt = strstr(p + 8, "\"number\"");
        char nm[24] = "", sf[40] = "";
        int16_t tf = 0;
        bool day = true;
        json_get_str(p, "name", nm, sizeof(nm), nxt);
        json_get_int(p, "temperature", tf, nxt);
        json_get_bool(p, "isDaytime", day, nxt);
        json_get_str(p, "shortForecast", sf, sizeof(sf), nxt);

        if (idx < 2) {
          if (day && tf > hi) hi = tf;
          if (!day && tf < lo) lo = tf;
          if (idx == 0 && ci_contains(sf, "frost")) dst.has_frost = true;
          if (!got_hourly && idx == 0) {
            dst.temp_f = tf;
            dst.is_daytime = day;
            snprintf(dst.cond_str, sizeof(dst.cond_str), "%s", sf);
          }
        }
        if (slot < 3) {
          abbreviate_period_name(nm, dst.periods[slot].name, sizeof(dst.periods[slot].name));
          dst.periods[slot].temp_f = tf;
          dst.periods[slot].is_day = day;
          abbreviate_cond(sf, dst.periods[slot].short_lbl, sizeof(dst.periods[slot].short_lbl));
          dst.periods[slot].valid = true;
          ++slot;
        }
        got_forecast = true;
        if (!nxt) break;
        cur = nxt;
      }
      if (hi > -900) dst.hi_f = hi;
      if (lo < 900) dst.lo_f = lo;
      Serial.printf("[WX] NOAA 94086 forecast: HI=%dF LO=%dF (%s:%d, %s:%d, %s:%d)\n",
                    dst.hi_f, dst.lo_f,
                    dst.periods[0].name, dst.periods[0].temp_f,
                    dst.periods[1].name, dst.periods[1].temp_f,
                    dst.periods[2].name, dst.periods[2].temp_f);
    }
  }

  // 3. Fallback to KSJC ASOS if hourly failed
  if (!got_hourly && https_fetch_prefix(kNoaaStationUrl, s_buf, 4600, len)) {
    float tc = 0.0f, rh = 0.0f, wkmh = 0.0f;
    char desc[32] = "";
    if (json_get_float(s_buf, "temperature", tc)) {
      dst.temp_f = static_cast<int16_t>(lroundf(tc * 9.0f / 5.0f + 32.0f));
      got_hourly = true;
    }
    if (json_get_float(s_buf, "relativeHumidity", rh)) dst.humidity = static_cast<int16_t>(lroundf(rh));
    if (json_get_float(s_buf, "windSpeed", wkmh)) {
      snprintf(dst.wind_str, sizeof(dst.wind_str), "%dMPH", static_cast<int>(lroundf(wkmh * 0.62137f)));
    }
    if (json_get_str(s_buf, "textDescription", desc, sizeof(desc)) && desc[0]) {
      snprintf(dst.cond_str, sizeof(dst.cond_str), "%s", desc);
    }
  }

  if (got_hourly || got_forecast) {
    dst.valid = true;
    dst.scene = classify_scene(dst.cond_str, dst.is_daytime);
    dst.last_update_ms = millis();
    format_local_hm(dst.updated_hm, sizeof(dst.updated_hm));
    return true;
  }
  return false;
}

void weather_net_task(void *unused) {
  (void)unused;
  Serial.printf("[WX] Connecting WiFi SSID='%s'...\n", kWifiSsid);

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(kWifiSsid, kWifiPass);

  bool ntp_configured = false;
  uint32_t last_fetch_ms = 0;

  while (true) {
    const wl_status_t st = WiFi.status();
    if (st != WL_CONNECTED) {
      portENTER_CRITICAL(&g_wx_lock);
      g_wx.wifi_connected = false;
      snprintf(g_wx.status_msg, sizeof(g_wx.status_msg), "JOINING WIFI...");
      portEXIT_CRITICAL(&g_wx_lock);

      // Re-trigger connect every 12 seconds if needed
      static uint32_t last_retry = 0;
      if (millis() - last_retry > 12000U) {
        last_retry = millis();
        WiFi.disconnect(false);
        WiFi.begin(kWifiSsid, kWifiPass);
      }
      vTaskDelay(pdMS_TO_TICKS(400));
      continue;
    }

    if (!ntp_configured) {
      ntp_configured = true;
      // Pacific Time (PST8PDT) for Sunnyvale 94086!
      configTzTime("PST8PDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
      Serial.printf("[WX] WiFi connected! IP=%s RSSI=%d dBm\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }

    const int8_t cur_rssi = static_cast<int8_t>(WiFi.RSSI());
    portENTER_CRITICAL(&g_wx_lock);
    g_wx.wifi_connected = true;
    g_wx.rssi = cur_rssi;
    portEXIT_CRITICAL(&g_wx_lock);

    const bool due = (!g_wx.valid) || g_force_refresh ||
                     ((millis() - last_fetch_ms) >= kRefreshIntervalMs);
    if (due) {
      g_force_refresh = false;
      portENTER_CRITICAL(&g_wx_lock);
      g_wx.fetching = true;
      snprintf(g_wx.status_msg, sizeof(g_wx.status_msg), "FETCH NOAA 94086");
      portEXIT_CRITICAL(&g_wx_lock);

      WeatherData next_wx;
      portENTER_CRITICAL(&g_wx_lock);
      next_wx = g_wx;
      portEXIT_CRITICAL(&g_wx_lock);
      next_wx.has_frost = false;

      if (fetch_all_noaa_94086(next_wx)) {
        last_fetch_ms = millis();
        const int8_t post_rssi = static_cast<int8_t>(WiFi.RSSI());
        portENTER_CRITICAL(&g_wx_lock);
        g_wx = next_wx;
        g_wx.fetching = false;
        g_wx.wifi_connected = true;
        g_wx.rssi = post_rssi;
        snprintf(g_wx.status_msg, sizeof(g_wx.status_msg), "NOAA MTR/95,85");
        ++g_wx_rev;
        portEXIT_CRITICAL(&g_wx_lock);
      } else {
        portENTER_CRITICAL(&g_wx_lock);
        g_wx.fetching = false;
        snprintf(g_wx.status_msg, sizeof(g_wx.status_msg), "NOAA RETRY...");
        portEXIT_CRITICAL(&g_wx_lock);
        vTaskDelay(pdMS_TO_TICKS(8000));
        continue;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// =========================================================================
// CLASSIC 1997 TAMAGOTCHI LCD WEATHER PET (x=3..98, y=17..124)
// Authentic chunky 3x3 LCD pixel blocks (16x16 -> 48x48px) reacting to NOAA!
// =========================================================================

inline void clip_px(uint8_t *buf, int x, int y, bool white) {
  if (x < 7 || x > 98 || y < 7 || y > 120) return;
  mono_put_pixel(buf, kPitch, kW, kH, x, y, white);
}

// Draw a chunky Tamagotchi LCD pixel-block sprite (scale=2 or 3, '#' = black, '.' = white, ' ' = transparent)
void draw_tama_sprite(
    uint8_t *buf, int x0, int y0, int w, int h, int scale,
    const char *const *rows, bool flip_x = false) {
  for (int r = 0; r < h; ++r) {
    for (int c = 0; c < w; ++c) {
      const char ch = rows[r][flip_x ? (w - 1 - c) : c];
      if (ch == ' ') continue;
      const bool white = (ch == '.');
      const int px = x0 + c * scale;
      const int py = y0 + r * scale;
      for (int dy = 0; dy < scale; ++dy) {
        for (int dx = 0; dx < scale; ++dx) {
          clip_px(buf, px + dx, py + dy, white);
        }
      }
    }
  }
}

// =========================================================================
// AUTHENTIC 1996/1997 BANDAI TAMAGOTCHI (P1 / P2) 16x16 PIXEL SPRITES
// Pixel-exact recreations of the original 1996 Gen 1 & 1997 Gen 2 LCD cast
// from Tamagotchi_(1996_Pet)/Character_list:
//   Sunny -> Mametchi (P1)       Clear Night -> Kuchipatchi (P1)
//   Pt Cld Day -> Ginjirotchi    Pt Cld Night -> Maskutchi (P1 nocturnal!)
//   Cloudy -> Pochitchi (P2)     Fog -> Marutchi (P1)
//   Rain -> Nyorotchi (P1)       Storm -> Tarakotchi (P1)
//   Snow -> Mimitchi (P2)
// =========================================================================

// 1. Mametchi (1996 Gen 1 #1 Hero — Sunny!)
static const char *const kTamaMametchi0[16] = {
    "   ##     ##    ",
    "  ####   ####   ",
    "  ###########   ",
    "  ##       ##   ",
    "  #  #   #  #   ",
    " #           #  ",
    " #    ###    #  ",
    "  #         #   ",
    " #  #     # #   ",
    "  ##      ###   ",
    "  #         #   ",
    "   #       #    ",
    "    # ### #     ",
    "    # #  #      ",
    "     #          ",
    "                ",
};

static const char *const kTamaMametchi1[16] = {
    "   ##     ##    ",
    "  ####   ####   ",
    "  ###########   ",
    "  ##       ##   ",
    "  #  #   #  #   ",
    " #           #  ",
    " #    ###    #  ",
    "  #         #   ",
    "  # #     #  #  ",
    "  ###      ##   ",
    "  #         #   ",
    "   #       #    ",
    "    # ### #     ",
    "     #  # #     ",
    "         #      ",
    "                ",
};

// 2. Kuchipatchi (1996 Gen 1 Beloved Sleepy Foodie — Clear Night!)
static const char *const kTamaKuchipatchi0[16] = {
    "                ",
    "      #####     ",
    "     #     #    ",
    "  ### #   # #   ",
    " #           #  ",
    "  ###        #  ",
    " #           #  ",
    "  ###        #  ",
    "    #    # #  # ",
    "    #    # #  # ",
    "    #     #   # ",
    "     #       #  ",
    "      # ### #   ",
    "      # # # #   ",
    "       #   #    ",
    "                ",
};

static const char *const kTamaKuchipatchi1[16] = {
    "                ",
    "  #  ######     ",
    " # ## #    #    ",
    " #       #  #   ",
    "  ###        #  ",
    " #           #  ",
    " # ##        #  ",
    "  # #        #  ",
    "    #    # #  # ",
    "    #     #   # ",
    "    #         # ",
    "    #        #  ",
    "     # ## ###   ",
    "     # ## #     ",
    "      #  #      ",
    "                ",
};

// 3. Ginjirotchi (1996 Gen 1 Cheerful Grin — Partly Cloudy Day!)
static const char *const kTamaGinjirotchi0[16] = {
    "                ",
    "     #######    ",
    "    #  ###  #   ",
    "   # #     # #  ",
    "   #         #  ",
    "   # #     # #  ",
    "   #  #####  #  ",
    "   #         #  ",
    "  #  #     # #  ",
    "   ##      ###  ",
    "   #         #  ",
    "    #       #   ",
    "     # ### #    ",
    "     # #  #     ",
    "      #         ",
    "                ",
};

static const char *const kTamaGinjirotchi1[16] = {
    "                ",
    "    #######     ",
    "   #########    ",
    "  # ####### #   ",
    "  #  ###### #   ",
    "  #   ####  #   ",
    "  #    ##   #   ",
    "  #         #   ",
    "  #          #  ",
    "  #   #  #  #   ",
    "  #   ###   #   ",
    "   #       #    ",
    "    # ### #     ",
    "     #  # #     ",
    "         #      ",
    "                ",
};

// 4. Maskutchi (1996 Gen 1 Nocturnal Night-Owl — Partly Cloudy Night!)
static const char *const kTamaMaskutchi0[16] = {
    "       ####     ",
    "   ########     ",
    "  ##########    ",
    " ############   ",
    " #  #########   ",
    " ## #   #####   ",
    "##  #      ##   ",
    "####        #   ",
    "  #          #  ",
    "  #          #  ",
    "   #        #   ",
    "    #      # ## ",
    "  ## ######   # ",
    " #           #  ",
    "###         ### ",
    "                ",
};

static const char *const kTamaMaskutchi1[16] = {
    "        ####    ",
    "    ########    ",
    "   ##########   ",
    "  ############  ",
    "  #  #########  ",
    "  ## #   #####  ",
    " ##  #      ##  ",
    " ####        #  ",
    "  #          #  ",
    "   ##      ##   ",
    "  #  ###### #   ",
    "  #         #   ",
    "   #         #  ",
    "    #        #  ",
    "   ###      ### ",
    "                ",
};

// 5. Pochitchi (1997 Gen 2 Floppy-Eared Pup — Cloudy!)
static const char *const kTamaPochitchi0[16] = {
    "                ",
    "    #######     ",
    "   #       #    ",
    "  #      # ##   ",
    " #   #     ###  ",
    "#  #   ##   ### ",
    "####        ### ",
    "  #   #######   ",
    " ###        ##  ",
    " ###        ##  ",
    "  #         #   ",
    "   #      ##    ",
    "    ########    ",
    "   ###     #    ",
    "                ",
    "                ",
};

static const char *const kTamaPochitchi1[16] = {
    "                ",
    "    #######     ",
    "   #   #####    ",
    "  #    ######   ",
    " #  #   ######  ",
    "#  #    ####### ",
    "###         ### ",
    "  #         #   ",
    " ###  #     ### ",
    " ### #  #   ##  ",
    "  #  ###    #   ",
    "   ##      #    ",
    "   ########     ",
    "   #     ###    ",
    "                ",
    "                ",
};

// 6. Marutchi (1996 Gen 1 Round Child Blob — Fog!)
static const char *const kTamaMarutchi0[16] = {
    "                ",
    "                ",
    "                ",
    "     ######     ",
    "    #      #    ",
    "   #  #  #  #   ",
    "   #        #   ",
    "   #   ##   #   ",
    "   #        #   ",
    "   #        #   ",
    "    #      #    ",
    "     ######     ",
    "                ",
    "                ",
    "                ",
    "                ",
};

static const char *const kTamaMarutchi1[16] = {
    "                ",
    "                ",
    "                ",
    "     ######     ",
    "    #      #    ",
    "   # #    # #   ",
    "   #   ##   #   ",
    "   #   ##   #   ",
    "   #        #   ",
    "    #      #    ",
    "     ######     ",
    "                ",
    "                ",
    "                ",
    "                ",
    "                ",
};

// 7. Nyorotchi (1996 Gen 1 Curly Snake-Tail — Rain!)
static const char *const kTamaNyorotchi0[16] = {
    "                ",
    "      #####     ",
    "     #     #    ",
    "  ### #   # #   ",
    " #           #  ",
    "  ###        #  ",
    " #           #  ",
    "  ###        #  ",
    "    #        #  ",
    "     #      #   ",
    "      ######    ",
    "        ##      ",
    "       ##     # ",
    "      ##  ##  # ",
    "       ###  ##  ",
    "                ",
};

static const char *const kTamaNyorotchi1[16] = {
    "                ",
    " #  ######      ",
    "# ## #    #     ",
    "#       #  #    ",
    " ###        #   ",
    "#           #   ",
    "# ##        #   ",
    " # #        #   ",
    "   #        #   ",
    "    #      #    ",
    "     ######     ",
    "       ##       ",
    "       ##   #   ",
    "        ## # # #",
    "         ###  # ",
    "                ",
};

// 8. Tarakotchi (1996 Gen 1 Big-Lips Strutter — Storm!)
static const char *const kTamaTarakotchi0[16] = {
    "    #######     ",
    "   #     ###    ",
    "  #  #  # ###   ",
    "#######    ##   ",
    "#     #     #   ",
    "#######     #   ",
    "#    #      #   ",
    "######      #   ",
    "  #          #  ",
    "  #          #  ",
    "   #        #   ",
    "    #      # ## ",
    "  ## ######   # ",
    " #           #  ",
    "###         ### ",
    "                ",
};

static const char *const kTamaTarakotchi1[16] = {
    "     #######    ",
    "    #     ###   ",
    "   #  #  # ###  ",
    " #######    ##  ",
    " #     #     #  ",
    " #######     #  ",
    " #    #      #  ",
    " ######      #  ",
    " #          #   ",
    " #          #   ",
    "  #        #    ",
    "## #      #     ",
    "#   ###### ##   ",
    " #           #  ",
    "###         ### ",
    "                ",
};

// 9. Mimitchi (1997 Gen 2 Tall Bunny-Ears — Snow / Frost!)
static const char *const kTamaMimitchi0[16] = {
    "   ##     ##    ",
    "  ####   ####   ",
    "  ####   ####   ",
    "   #### ####    ",
    "   #########    ",
    "   #       #    ",
    "  # #     # #   ",
    "  #   ###   #   ",
    " ###        ##  ",
    " ###        ##  ",
    "  #         #   ",
    "   #      ##    ",
    "    ########    ",
    "   ###     #    ",
    "                ",
    "                ",
};

static const char *const kTamaMimitchi1[16] = {
    "   ##     ##    ",
    "  ####   ####   ",
    "  ####   ####   ",
    "   #### ####    ",
    "   #########    ",
    "   #       #    ",
    "  # #     # #   ",
    "  #   ###   #   ",
    " ##        ###  ",
    " ##        ###  ",
    "  #         #   ",
    "   ##      #    ",
    "   ########     ",
    "   #     ###    ",
    "                ",
    "                ",
};

// Tiny 2x2-scaled Tamagotchi Emote Icons (7x7 -> 14x14px!)
static const char *const kEmoteZ[7] = {
    "#######",
    "     ##",
    "    ## ",
    "   ##  ",
    "  ##   ",
    " ##    ",
    "#######",
};

static const char *const kEmoteNote[7] = {
    "   ####",
    "   #  #",
    "   #  #",
    "   #   ",
    " ###   ",
    "####   ",
    " ###   ",
};

static const char *const kEmoteHeart[7] = {
    " ## ## ",
    "#######",
    "#######",
    "#######",
    " ##### ",
    "  ###  ",
    "   #   ",
};

static const char *const kTamaCloud[7] = {
    "   ####   ",
    "  #....## ",
    " ##......#",
    "#........#",
    "#........#",
    " ######## ",
    "          ",
};

void draw_pixel_sun(uint8_t *buf, int cx, int cy, uint32_t tick) {
  // Chunky 2x2-style Tamagotchi pixel sun with alternating rays!
  mono_fill_circle(buf, kPitch, kW, kH, cx, cy, 8, false);
  mono_fill_circle(buf, kPitch, kW, kH, cx, cy, 5, true);
  mono_fill_circle(buf, kPitch, kW, kH, cx, cy, 2, false);
  const bool diag = (tick & 1U) != 0U;
  if (!diag) {
    mono_fill_rect(buf, kPitch, kW, kH, cx - 1, cy - 14, 3, 4, false);
    mono_fill_rect(buf, kPitch, kW, kH, cx - 1, cy + 11, 3, 4, false);
    mono_fill_rect(buf, kPitch, kW, kH, cx - 14, cy - 1, 4, 3, false);
    mono_fill_rect(buf, kPitch, kW, kH, cx + 11, cy - 1, 4, 3, false);
  } else {
    mono_fill_rect(buf, kPitch, kW, kH, cx - 11, cy - 11, 3, 3, false);
    mono_fill_rect(buf, kPitch, kW, kH, cx + 9, cy - 11, 3, 3, false);
    mono_fill_rect(buf, kPitch, kW, kH, cx - 11, cy + 9, 3, 3, false);
    mono_fill_rect(buf, kPitch, kW, kH, cx + 9, cy + 9, 3, 3, false);
  }
}

void draw_pixel_moon(uint8_t *buf, int cx, int cy) {
  mono_fill_circle(buf, kPitch, kW, kH, cx, cy, 9, false);
  mono_fill_circle(buf, kPitch, kW, kH, cx + 5, cy - 2, 7, true);
}

void draw_pixel_star(uint8_t *buf, int sx, int sy, bool big) {
  if (big) {
    mono_fill_rect(buf, kPitch, kW, kH, sx - 3, sy, 7, 2, false);
    mono_fill_rect(buf, kPitch, kW, kH, sx, sy - 3, 2, 7, false);
  } else {
    mono_fill_rect(buf, kPitch, kW, kH, sx - 1, sy - 1, 3, 3, false);
  }
}

// Crisp proportional 1-bit DIN Alternate Bold font renderer (baked in weather_font.h)
const WxGlyph *find_wx_glyph(const WxFont &font, char ch) {
  const uint8_t code = static_cast<uint8_t>(toupper(static_cast<unsigned char>(ch)));
  int lo = 0;
  int hi = static_cast<int>(font.count) - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) >> 1;
    const uint8_t mc = font.glyphs[mid].code;
    if (mc == code) return &font.glyphs[mid];
    if (mc < code) lo = mid + 1;
    else hi = mid - 1;
  }
  return nullptr;
}

int measure_wx_text(const WxFont &font, const char *text) {
  if (!text || !text[0]) return 0;
  int w = 0;
  for (size_t i = 0; text[i] != '\0'; ++i) {
    const WxGlyph *g = find_wx_glyph(font, text[i]);
    w += g ? static_cast<int>(g->advance) : 4;
  }
  return (w > 0) ? (w - 1) : 0;
}

int draw_wx_text(uint8_t *buf, int x, int y, const WxFont &font, const char *text, bool white = false) {
  if (!text) return 0;
  int cx = x;
  for (size_t i = 0; text[i] != '\0'; ++i) {
    const WxGlyph *g = find_wx_glyph(font, text[i]);
    if (!g) {
      cx += 4;
      continue;
    }
    const int gw = g->width;
    const int bpr = (gw + 7) >> 3;
    const uint8_t *src = font.bits + g->offset;
    for (int r = 0; r < font.height; ++r) {
      for (int c = 0; c < gw; ++c) {
        if ((src[r * bpr + (c >> 3)] & (0x80U >> (c & 7))) != 0U) {
          mono_put_pixel(buf, kPitch, kW, kH, cx + c, y + r, white);
        }
      }
    }
    cx += g->advance;
  }
  return cx - x;
}

void draw_deg_ring(uint8_t *buf, int cx, int cy, int r) {
  mono_draw_circle(buf, kPitch, kW, kH, cx, cy, r, false);
  if (r >= 3) mono_draw_circle(buf, kPitch, kW, kH, cx, cy, r - 1, false);
}

void draw_weather_animation(uint8_t *buf, WxScene scene, int16_t temp_f, bool frosty, uint32_t tick) {
  (void)temp_f;
  (void)frosty;
  // Classic 1996 Tamagotchi LCD full-height double-bezel frame (4..101, 4..123)
  mono_draw_frame(buf, kPitch, kW, kH, 4, 4, 98, 120, 2, false);
  mono_draw_frame(buf, kPitch, kW, kH, 7, 7, 92, 114, 1, false);

  // Classic Tamagotchi dotted LCD floor line at y=104 (just below partial stage y=32..103!)
  for (int x = 12; x < 94; x += 4) {
    mono_fill_rect(buf, kPitch, kW, kH, x, 104, 2, 2, false);
  }

  // Authentic 1996 Bandai Tamagotchi ping-pong stride across the LCD room!
  const int walk_cycle = static_cast<int>(tick % 16U);
  const bool moving_right = (walk_cycle < 8);
  const int step_pos = moving_right ? walk_cycle : (16 - walk_cycle);  // 0..8
  const int walk_x = 16 + step_pos * 3;  // 16..40 (48px sprite fits cleanly inside 12..94!)
  const bool frame_b = (tick & 1U) != 0U;
  const char *pet_name = "MAMETCHI";

  switch (scene) {
    case WX_CLEAR_NIGHT: {
      // 1996 Gen 1 KUCHIPATCHI waddling under crescent moon & stars + sleepy Zzz!
      pet_name = "KUCHIPATCHI";
      draw_pixel_moon(buf, 24, 21);
      draw_pixel_star(buf, 48, 17, true);
      draw_pixel_star(buf, 83, 18, false);
      draw_pixel_star(buf, 64, 25, false);

      const bool snooze = ((tick % 16U) >= 10U);
      if (snooze) {
        // Cozy Kuchipatchi pause with rising classic 1996 Tamagotchi Zzz (inside y=32..103)!
        draw_tama_sprite(buf, 28, 52, 16, 16, 3,
                         frame_b ? kTamaKuchipatchi1 : kTamaKuchipatchi0, false);
        const int z_phase = static_cast<int>(tick % 4U);
        draw_tama_sprite(buf, 68 + z_phase * 2, 44 - z_phase * 3, 7, 7, 2, kEmoteZ);
      } else {
        // Classic Kuchipatchi waddle facing direction of travel!
        draw_tama_sprite(buf, walk_x, 52 + (frame_b ? -2 : 0), 16, 16, 3,
                         frame_b ? kTamaKuchipatchi1 : kTamaKuchipatchi0, moving_right);
      }
      break;
    }

    case WX_SUNNY: {
      // 1996 Gen 1 MAMETCHI happily marching under classic rotating pixel sun!
      pet_name = "MAMETCHI";
      draw_pixel_sun(buf, 77, 24, tick);
      draw_tama_sprite(buf, walk_x, 49 + (frame_b ? -3 : 0), 16, 16, 3,
                       frame_b ? kTamaMametchi1 : kTamaMametchi0, moving_right);
      draw_tama_sprite(buf, 16, 18 + (frame_b ? -2 : 2), 7, 7, 2,
                       ((tick >> 2) & 1U) ? kEmoteHeart : kEmoteNote);
      break;
    }

    case WX_PARTLY_CLOUDY_DAY: {
      // 1996 Gen 1 GINJIROTCHI cheerfully bouncing under sun + drifting cloud!
      pet_name = "GINJIROTCHI";
      draw_pixel_sun(buf, 26, 23, tick);
      const int cx = 46 + static_cast<int>(sinf(static_cast<float>(tick) * 0.3f) * 8.0f);
      draw_tama_sprite(buf, cx, 15, 10, 7, 3, kTamaCloud);
      draw_tama_sprite(buf, walk_x, 49 + (frame_b ? -2 : 0), 16, 16, 3,
                       frame_b ? kTamaGinjirotchi1 : kTamaGinjirotchi0, moving_right);
      break;
    }

    case WX_PARTLY_CLOUDY_NIGHT: {
      // 1996 Gen 1 MASKUTCHI (canonical nocturnal night-owl!) tiptoeing under moon + cloud!
      pet_name = "MASKUTCHI";
      draw_pixel_moon(buf, 24, 22);
      draw_pixel_star(buf, 46, 17, frame_b);
      const int cx = 50 + static_cast<int>(sinf(static_cast<float>(tick) * 0.3f) * 6.0f);
      draw_tama_sprite(buf, cx, 15, 10, 7, 3, kTamaCloud);
      draw_tama_sprite(buf, walk_x, 49, 16, 16, 3,
                       frame_b ? kTamaMaskutchi1 : kTamaMaskutchi0, moving_right);
      break;
    }

    case WX_CLOUDY: {
      // 1997 Gen 2 POCHITCHI trotting under gliding pixel clouds!
      pet_name = "POCHITCHI";
      const int c1 = 14 + static_cast<int>(sinf(static_cast<float>(tick) * 0.25f) * 6.0f);
      const int c2 = 56 - static_cast<int>(sinf(static_cast<float>(tick) * 0.30f) * 6.0f);
      draw_tama_sprite(buf, c1, 13, 10, 7, 3, kTamaCloud);
      draw_tama_sprite(buf, c2, 23, 10, 7, 3, kTamaCloud);
      draw_tama_sprite(buf, walk_x, 51 + (frame_b ? -2 : 0), 16, 16, 3,
                       frame_b ? kTamaPochitchi1 : kTamaPochitchi0, moving_right);
      break;
    }

    case WX_FOG: {
      // 1996 Gen 1 MARUTCHI round child blob peeking with 'o' face through fog bars!
      pet_name = "MARUTCHI";
      draw_tama_sprite(buf, 28, 53 + (frame_b ? -2 : 0), 16, 16, 3,
                       frame_b ? kTamaMarutchi1 : kTamaMarutchi0);
      for (int row = 0; row < 3; ++row) {
        const int y0 = 16 + row * 12;
        const int shift = static_cast<int>(sinf(static_cast<float>(tick) * 0.4f + row * 1.5f) * 8.0f);
        mono_fill_rect(buf, kPitch, kW, kH, 18 + shift, y0, 56, 3, false);
      }
      if (frame_b) mono_draw_text(buf, kPitch, kW, kH, 78, 46, "?", 2, false);
      break;
    }

    case WX_RAIN: {
      // 1996 Gen 1 NYOROTCHI slithering through falling pixel raindrops!
      pet_name = "NYOROTCHI";
      draw_tama_sprite(buf, 26, 13, 10, 7, 3, kTamaCloud);
      draw_tama_sprite(buf, walk_x, 49, 16, 16, 3,
                       frame_b ? kTamaNyorotchi1 : kTamaNyorotchi0, moving_right);
      for (int i = 0; i < 5; ++i) {
        const int fall = static_cast<int>((tick * 9U + i * 13U) % 62U);
        const int rx = 18 + i * 17 - (fall / 5);
        const int ry = 32 + fall;
        if (ry < 94) {
          mono_fill_rect(buf, kPitch, kW, kH, rx, ry, 2, 6, false);
        } else {
          mono_fill_rect(buf, kPitch, kW, kH, rx - 3, 97, 8, 2, false);
        }
      }
      break;
    }

    case WX_STORM: {
      // 1996 Gen 1 TARAKOTCHI strutting under lightning flashes!
      pet_name = "TARAKOTCHI";
      draw_tama_sprite(buf, 22, 13, 10, 7, 3, kTamaCloud);
      const bool flash = (tick % 5U) < 2U;
      if (flash) {
        mono_draw_line(buf, kPitch, kW, kH, 76, 24, 68, 42, false);
        mono_draw_line(buf, kPitch, kW, kH, 77, 24, 69, 42, false);
        mono_fill_rect(buf, kPitch, kW, kH, 68, 40, 12, 3, false);
        mono_draw_line(buf, kPitch, kW, kH, 78, 42, 70, 60, false);
        mono_draw_line(buf, kPitch, kW, kH, 79, 42, 71, 60, false);
        mono_draw_text(buf, kPitch, kW, kH, 12, 40, "!", 2, false);
      }
      draw_tama_sprite(buf, walk_x, 49 + (flash ? -2 : 0), 16, 16, 3,
                       frame_b ? kTamaTarakotchi1 : kTamaTarakotchi0, moving_right);
      break;
    }

    case WX_SNOW:
    default: {
      // 1997 Gen 2 MIMITCHI hopping through drifting pixel snowflakes!
      pet_name = "MIMITCHI";
      draw_tama_sprite(buf, 26, 13, 10, 7, 3, kTamaCloud);
      draw_tama_sprite(buf, walk_x, 51 + (frame_b ? -3 : 0), 16, 16, 3,
                       frame_b ? kTamaMimitchi1 : kTamaMimitchi0, moving_right);
      for (int i = 0; i < 6; ++i) {
        const int fall = static_cast<int>((tick * 5U + i * 11U) % 60U);
        const int sway = static_cast<int>(sinf(static_cast<float>(tick + i * 2) * 0.5f) * 5.0f);
        draw_pixel_star(buf, 18 + i * 13 + sway, 32 + fall, (i & 1) == 0);
      }
      break;
    }
  }

  // Static centered DIN Alternate Bold 1996 Tamagotchi character name below the dotted floor!
  const int name_w = measure_wx_text(kFontDinSm, pet_name);
  const int name_x = 53 - (name_w / 2);
  draw_wx_text(buf, name_x, 109, kFontDinSm, pet_name);
}

}  // namespace

void weather_noaa_start() {
  if (g_net_started) return;
  g_net_started = true;
  portENTER_CRITICAL(&g_wx_lock);
  g_wx.valid = false;
  g_wx.temp_f = 0;
  g_wx.hi_f = 0;
  g_wx.lo_f = 0;
  g_wx.scene = WX_CLEAR_NIGHT;
  snprintf(g_wx.status_msg, sizeof(g_wx.status_msg), "BOOTING WIFI...");
  portEXIT_CRITICAL(&g_wx_lock);

  xTaskCreatePinnedToCore(
      weather_net_task,
      "wx_noaa",
      8192,
      nullptr,
      1,
      nullptr,
      1);
}

void weather_noaa_force_refresh() {
  g_force_refresh = true;
}

void weather_noaa_set_preview(int8_t preview_idx) {
  g_preview_scene = preview_idx;
}

uint32_t weather_noaa_get_revision() {
  return g_wx_rev;
}

void weather_noaa_render(uint8_t *canvas_296x128, uint32_t anim_tick) {
  WeatherData wx;
  portENTER_CRITICAL(&g_wx_lock);
  wx = g_wx;
  portEXIT_CRITICAL(&g_wx_lock);

  mono_clear(canvas_296x128, kBufBytes, true);

  // 1. Left Full-Height Authentic 1996 Tamagotchi LCD Box (4..101, 4..123)
  WxScene active_scene = wx.scene;
  if (g_preview_scene >= 0 && g_preview_scene < WX_COUNT) {
    active_scene = static_cast<WxScene>(g_preview_scene);
  }
  draw_weather_animation(canvas_296x128, active_scene, wx.temp_f, wx.has_frost, anim_tick);

  // 2. Right Full-Height Live Official NOAA 94086 Weather Panel (108..292, 4..124)
  if (!wx.valid) {
    draw_wx_text(canvas_296x128, 110, 24, kFontDinUi, "NOAA WEATHER 94086");
    draw_wx_text(canvas_296x128, 110, 48, kFontDinSm, wx.status_msg);
    draw_wx_text(canvas_296x128, 110, 66, kFontDinSm, "GRID MTR/95,85");
    return;
  }

  // Hero DIN Alternate Bold temperature readout (35px tall!)
  char tbuf[12];
  snprintf(tbuf, sizeof(tbuf), "%d", wx.temp_f);
  const int tw = draw_wx_text(canvas_296x128, 109, 6, kFontDinHero, tbuf);
  draw_deg_ring(canvas_296x128, 109 + tw + 5, 13, 4);
  draw_wx_text(canvas_296x128, 109 + tw + 13, 8, kFontDinMed, "F");

  // Condition text (bold 12px tall Arial Bold stacked cleanly!)
  const int cond_x = 109 + tw + 30;
  char c1[16] = "", c2[16] = "";
  const char *sp = strchr(wx.cond_str, ' ');
  if (sp && strlen(wx.cond_str) > 9) {
    size_t n1 = static_cast<size_t>(sp - wx.cond_str);
    if (n1 > 12) n1 = 12;
    memcpy(c1, wx.cond_str, n1);
    c1[n1] = '\0';
    snprintf(c2, sizeof(c2), "%.12s", sp + 1);
  } else {
    snprintf(c1, sizeof(c1), "%.12s", wx.cond_str);
  }
  if (c2[0]) {
    draw_wx_text(canvas_296x128, cond_x, 9, kFontDinCond, c1);
    draw_wx_text(canvas_296x128, cond_x, 26, kFontDinCond, c2);
  } else {
    draw_wx_text(canvas_296x128, cond_x, 17, kFontDinCond, c1);
  }

  // Key metrics row 1 & 2 (HI/LO, Humidity, Wind, Rain PoP) in thick-stem Arial Bold!
  mono_fill_rect(canvas_296x128, kPitch, kW, kH, 108, 46, 185, 2, false);
  char line1[40], line2[40];
  snprintf(line1, sizeof(line1), "HI %d  LO %d  RH %d%%", wx.hi_f, wx.lo_f, wx.humidity);
  snprintf(line2, sizeof(line2), "WIND %s  RAIN %d%%",
           wx.wind_str[0] ? wx.wind_str : "CALM", wx.pop);
  draw_wx_text(canvas_296x128, 109, 53, kFontDinUi, line1);
  draw_wx_text(canvas_296x128, 109, 68, kFontDinUi, line2);

  // Bottom 3-Period Official NOAA Forecast Strip (y = 83..124)
  mono_fill_rect(canvas_296x128, kPitch, kW, kH, 108, 83, 185, 2, false);
  for (int i = 0; i < 3; ++i) {
    const int bx = 108 + i * 62;
    if (i > 0) {
      mono_fill_rect(canvas_296x128, kPitch, kW, kH, bx, 85, 2, 39, false);
    }
    if (!wx.periods[i].valid) continue;
    draw_wx_text(canvas_296x128, bx + 4, 88, kFontDinSm, wx.periods[i].name);
    char pt[10];
    snprintf(pt, sizeof(pt), "%d", wx.periods[i].temp_f);
    const int pw = draw_wx_text(canvas_296x128, bx + 4, 99, kFontDinMed, pt);
    draw_deg_ring(canvas_296x128, bx + 4 + pw + 3, 102, 3);
    draw_wx_text(canvas_296x128, bx + 4, 115, kFontDinSm, wx.periods[i].short_lbl);
  }
}
