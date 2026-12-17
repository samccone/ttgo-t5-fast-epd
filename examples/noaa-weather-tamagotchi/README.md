# NOAA Weather + 1996 Tamagotchi Dashboard (TTGO T5 V2.4.1 / IL0373)

Standalone PlatformIO firmware for the **LILYGO TTGO T5 V2.4.1** 2.9" 3-color Black/White/Yellow e-paper board (`WFT0290CZ10` / `IL0373` / `UC8151`).

Displays live official **NOAA/NWS (`api.weather.gov`)** hourly conditions and 3-period forecast in open-counter proportional **DIN Alternate Bold** typography alongside an authentic 1996/1997 `16×16` **Tamagotchi** pixel character that reacts to the current weather scene—updating **only** the character animation every 3.5 seconds without fading the static weather text or waking yellow pigment.

## Setup

1. Copy the WiFi credentials template:
   ```bash
   cp src/wifi_secrets.h.example src/wifi_secrets.h
   ```
2. Edit `src/wifi_secrets.h` (gitignored) with your local WiFi SSID and password:
   ```cpp
   #define TTGO_WIFI_SSID "YOUR_WIFI_SSID"
   #define TTGO_WIFI_PASS "YOUR_WIFI_PASSWORD"
   ```
3. *(Optional)* Change the NOAA/NWS gridpoint URLs in `src/weather_noaa.cpp` (`kNoaaHourlyUrl`, `kNoaaForecastUrl`, `kNoaaStationUrl`) to match your location from `https://api.weather.gov/points/<lat>,<lon>`.
4. Build and flash with PlatformIO:
   ```bash
   pio run -t upload
   ```

## How Zero-Fade Partial Animation Works on 3-Color IL0373 Glass

- **Hard `a-Si` TFT Cutoff (`±11.0 V` vs `±16.0 V`)**: Drives `VDH = 0x2B (+11.0 V)` and `VDL = 0x2B (-11.0 V)` against `VGH/VGL = ±16.0 V`, giving unselected NMOS TFTs on shared horizontal source lines `V_gs(off) = -5.0 V` (eliminating the subthreshold negative rectification that bleaches static text in the same horizontal band).
- **Full-SRAM Differential (`0x92` `PTOU`)**: Writes both `OLD` (`0x10`) and `NEW` (`0x13`) framebuffers with `LUT_VCOM = 0x00`, `LUT_WW = 0x00 (GND)`, and `LUT_BB = 0x00 (GND)`. Visually only the changing Tamagotchi pixels move, while all 296 gates actively re-clamp static pixels to `0.00 V` on every frame.
- **Zero-Yellow Microcapsule Separation**: `LUT_WB` pulses `+11.0 V` in four short `61 ms` bursts separated by `20 ms` `0 V` rests (`245 ms` total—fast enough for black particles, below slow yellow's threshold), while `LUT_BW` applies continuous `-11.0 V` (`387 ms`) to clear old pixels cleanly back to white.
- **Initial Full Crisp Print**: On each 10-minute NOAA refresh, a 50 Hz full-panel wipe + Black-Only saturation pass + gentle white-edge trim prints the static dashboard at full contrast.

## Serial Commands (`115200` baud)

- `n <-1..8>`: Preview any of the 9 Tamagotchi weather scenes (`-1` = live NOAA)
- `y <1..200>`: Run `N` back-to-back differential steps as a stress test
- `v <hex>`: Tune `VCOM_DC` (default `0x08` = `-0.50 V`)
- `r`: Force an immediate NOAA weather fetch + crisp redraw
- `c`: Charge-balanced panel clean
- `h`: Print silicon die info (`REV`, `FLG`, `TEMP`, `VV`) and help
