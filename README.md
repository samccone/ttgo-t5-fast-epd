# TTGO T5 V2.4.1 (IL0373 Yellow 2.9") — Ultra-Fast Zero-Ghosting EPD Engine

Pushing a stock **32.94-second** 3-color yellow SPI e-paper display (**LILYGO TTGO T5 / T5S V2.4.1**, `WFT0290CZ10` / `GDEW029Z10`, **IL0373 / UC8151**) to **25.9 FPS zero-ghosting 3D shaded graphics**, **11.7 FPS ink-on-paper generative Super Mario Bros. 2 with live NES 2A03 audio**, playable **Game Boy**, and up to **48.8 FPS** peak refresh (**~1,600× faster than factory OTP**) — inspired by [ShallowGreen123/T5S3-GameBoy](https://github.com/ShallowGreen123/T5S3-GameBoy) and tuned empirically across two identical boards in parallel with live webcam video verification.

| 25.9 FPS 3D Bayer-Shaded Cube & 22.4 FPS Physics Bench | 11.7 FPS Ink-on-Paper Infinite Generative Mario 2 + NES Audio |
| :---: | :---: |
| ![3D Cube and Benchmark running live on dual TTGO T5 V2.4.1 boards](docs/demo_3d_bench.gif) | ![Infinite Generative Super Mario Bros. 2 running on TTGO T5 V2.4.1](docs/demo_mario2.gif) |

---

## Hardware Target

- **Board**: LILYGO TTGO T5 / T5S V2.4.1 (`ESP32-D0WDQ6-V3`, Dual-Core 240 MHz, 4 MB Flash, CH9102 USB-serial)
- **Panel**: `WFT0290CZ10` / `GDEW029Z10` — 2.9" 128×296 3-color (Black / White / Yellow), **IL0373 / UC8151** SPI controller
- **Factory OTP Refresh**: **32,940 ms** (`0.030 FPS`) measured directly on the glass
- **Onboard Audio**: `U16` (`NS4150` 3W Class-D amp) powered via `U6` (`ME6211` LDO enabled by `GPIO 19`), AC-coupled to ESP32 `DAC_CHANNEL_1` (`GPIO 25`)

| Function | GPIO | Notes |
| :--- | :---: | :--- |
| EPD `MOSI` / `SCLK` / `CS` | `23` / `18` / `5` | VSPI DMA at `20.0 MHz` (verified silicon ceiling) |
| EPD `DC` / `RST` / `BUSY` | `17` / `16` / `4` | `BUSY` active LOW; rising-edge hardware ISR (`<10 µs` wakeup) |
| Speaker `DAC1` / `AMP_LDO_EN` | `25` / `19` | `GPIO 19` must be HIGH to power `VCC3V3` → `NS4150` |
| Buttons `BTN1` / `BTN2` / `BTN3` / `BOOT` | `37` / `38` / `39` / `0` | Active LOW |
| Battery ADC | `35` | Voltage divider |

---

## Measured Live Hardware Benchmarks

All measurements recorded directly on the TTGO T5 V2.4.1 (`SPI = 20.0 MHz`, `TCON = 0x00`, `VDH/VDL = 0x3F`, `BTST = 0x37`, single-plane `0x13` DMA):

| Key | Profile | Silicon PLL | Waveform (`Black / White`) | `VCOM_DC` | Full-Screen FPS | HW `BUSY` | SPI DMA | CPU Pack | Speedup vs OTP | Visual Result (Webcam-Verified) |
| :-: | :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| `1` | **HYPER** | 167.8 Hz (`0x31`) | Classic `1F` (`±15 V`) | `0x12` | **48.8 FPS** | 18.92 ms | 1.60 ms | 32 µs | **1,607×** | Max speed showcase (~50 FPS) |
| `2` | **SONIC** | 195.8 Hz (`0x39`) | VCOM-2× `1F / 2F` (`±30 V`) | `0x28` | **35.4 FPS** | 26.44 ms | 1.95 ms | 30 µs | **1,166×** | Ultra-fast 1:2 low-ghosting motion |
| `3` | **TURBO** | 195.8 Hz (`0x39`) | Fractional `1F+30V/1F+15V` vs `2F-30V` | `0x14` | **29.8 FPS** | 31.56 ms | 1.95 ms | 31 µs | **982×** | Crisp ~30 FPS full-screen jet black |
| `4` | **GAME** | 195.8 Hz (`0x39`) | Fractional `1F+30V/1F+15V` vs `3F-30V` | `0x24` | **25.9 FPS** | 36.67 ms | 1.95 ms | 29 µs | **853×** | **Zero-ghosting 3D shaded & Game Boy** |
| `5` | **CRISP** | 167.8 Hz (`0x31`) | Fractional `1F+30V/1F+15V` vs `3F-30V` | `0x20` | **22.4 FPS** | 42.78 ms | 1.95 ms | 31 µs | **738×** | Zero-ghosting ink-on-paper motion |
| `6` | **SHARP** | 97.9 Hz (`0x3A`) | VCOM-2× `2F / 4F` (`±30 V`) | `0x18` | **11.7 FPS** | 83.54 ms | 1.95 ms | 35 µs | **385×** | **Playdate/Game Boy ink-on-paper (Mario 2 default)** |
| `m4` | **YELLOW 3C** | 97.9 Hz (`0x3A`) | Custom 3-Color LUT | `0x12` | **0.57 FPS** | 1,765 ms | — | — | **18.7×** | Native Black / White / Yellow showcase |
| `o` | *Factory OTP* | *50 Hz OTP* | *Factory 3C Waveform* | *OTP* | *0.030 FPS* | *32,940 ms* | *19.0 ms* | — | *1.0×* | *Stock factory 3-color cycle* |

---

## Silicon & Physics Findings (What Actually Worked vs. What Failed)

Every claim below was measured directly on the IL0373 silicon via serial telemetry and side-by-side dual-board webcam sweeps.

### 1. The `TCON (0x60) = 0x00` Gate-Charge Wall
Default `TCON = 0x22` inserts **15.84 µs** of gate/source non-overlap dead time per row. At `195.8 Hz` (`17.26 µs/row`), that leaves **1.4 µs** of active TFT charging time — producing a completely blank screen. Dropping `TCON` to `0x00` cuts dead time to **5.28 µs**, restoring `12–19 µs` of active gate charging at `147–196 Hz` and unlocking full pixel saturation.

### 2. The 3-Color Yellow LUT Trap (`11` = `VDHR`, Not Floating)
On monochrome IL0373 panels, LUT level code `11` (`0xC0`) is commonly treated as floating/unused. On the 3-color yellow `WFT0290CZ10`, **`11` connects directly to `VDHR` (+yellow pigment drive)**. Emitting `0xC0` in `LUT_WW` or `LUT_BB` paints solid yellow/olive over every idle pixel.

### 3. Exact Silicon Refresh Timing Law (`x` Silicon Probe)
Probing `PLL (0x30)`, `TRES (0x61)`, `CDI (0x50)`, `PSR (0x00)`, `PFS (0x03)`, and SPI-during-`BUSY` on live silicon established the exact hardware timing floor:

$$T_{\text{busy}}(F) = \frac{F + 2.176}{f_{\text{pll}}}$$

- The `2.176`-frame fixed pre/post overhead (`11.12 ms` at `195.8 Hz`) is invariant across `TRES`, `CDI`, `PSR2`, and `PFS`.
- SPI `0x13` SRAM writes are hardware-gated by the IL0373 while `BUSY` is LOW (verified with a 7.4 s continuous-loop test on webcam).
- Exact measured silicon PLL clocks: `0x39` = **195.8 Hz** (`5.11 ms/F`), `0x31` = **167.8 Hz** (`5.96 ms/F`), `0x29` = **146.8 Hz** (`6.81 ms/F`), `0x21` = **111.8 Hz** (`8.94 ms/F`), `0x3A` = **97.9 Hz** (`10.22 ms/F`).

### 4. VCOM-Boosted `±30 V` Differential Drive (`LUT_VCOM 0x20`)
Holding `VCOM` fixed at `VCOM_DC (-1.0 V)` yields `+16 V` black write vs `-14 V` white erase — which over-packs black pigment and drags heavy dark comet trails across slow 3-color fluid.

Driving `LUT_VCOM (0x20)` in lockstep with pixel LUTs (`PWR` byte 1 `VCOM_HV = 0`) doubles the field across the microcapsule:
- **Phase 0 (Super White Erase)**: `VCOM = +VDH (+15 V)`, white pixels = `-VDL (-15 V)` → **`-30 V`** across pixel (black pixels sit at `+15 V` = `0 V` net).
- **Phase 1 (Super Black Write)**: `VCOM = -VDL (-15 V)`, black pixels = `+VDH (+15 V)` → **`+30 V`** across pixel (white pixels sit at `-15 V` = `0 V` net).

Because electrophoretic drift velocity scales nonlinearly above the yield threshold, doubling the pixel field accelerates switching 3–4× and snaps trailing pixels cleanly back to snow white.

### 5. Fractional Sub-Voltage `±30 V / +15 V` Drive (`lut_mode = 8`) + Analog `VCOM_DC` Trim
To reach a `1 : 2` black-to-white energy ratio without paying for `6F–9F` cycles (`2F/4F` or `3F/6F`), `lut_mode = 8` drives black pixels with **`1F` of `+30 V` (`01`)** (kicking pigment past stiction) followed by **`1F` of `+15 V` (`00` GND vs `VCOM = -15 V`)** (finishing density without over-packing), paired with **`2F–3F` of `-30 V`** white erase. Fine-tuning `VCOM_DC` (`0x14`–`0x28`) trims the exact black/white balance in `0.05 V` analog steps.

### 6. Single-Plane `0x13`-Only Full-Frame `20.0 MHz` DMA & Dual-Core Pipeline
- `20.0 MHz` (`APB 80 MHz / 4`) is the maximum reliable IL0373 SPI clock on this PCB (`26.7 MHz` drops `0x12` commands).
- In direct-drive modes (`BB == WB`, `WW == BW`), skipping `0x10` (OLD plane) halves SPI transfer size (**`1.95 ms`** full screen) and drops Core 0 packing from `~1500 µs` to **`29–35 µs`**.
- Sending full-frame `0x13` (`partial_window = false`) on asymmetric VCOM-2× profiles eliminates floating-pixel fade on static HUD areas at only `~0.4 FPS` overhead.
- **Core 0** (`epd_scan`, priority 5) runs the `GPIO 4` rising-edge `BUSY` ISR and DMA staging; **Core 1** (`loopTask`) renders 3D/games/emulation in parallel; idle auto-powers off (`0x02`) after 8 s.

### 7. Onboard `NS4150` Speaker Audio (`GPIO 19` + `GPIO 25`)
Per the `T5_V2.4` schematic, `GPIO 19` drives the `EN` pin of `U6` (`ME6211`) supplying `VCC3V3` to the `U16` (`NS4150`) Class-D amplifier, with `GPIO 25` (`DAC_CHANNEL_1`) AC-coupled through `C68 (100 nF)`. A 16 kHz IRAM hardware-timer ISR synthesizes NES 2A03 waveforms (25%/50% Pulse, Triangle, LFSR Noise) directly to `RTCIO.pad_dac[0].dac` with zero SPI/DMA contention and mid-rail (`128`) pop-free idle.

---

## On-Device Modes & Features

| Mode | Serial | Description |
| :--- | :---: | :--- |
| **Benchmark** | `m0` | Bouncing solid physics balls + live sine wave + 4-shade Bayer grayscale bar + big live FPS/timing HUD |
| **3D Shaded Cube** | `m1` | Real-time backface-culled Lambert-lit **4×4 Bayer-shaded solid 3D cube** with 2px edges (`25.9 FPS` zero-ghosting) |
| **Full Sweep** | `m2` | Worst-case 100% full-screen dynamic throughput stress test |
| **Game Boy** | `m3` | Live **Peanut-GB** DMG emulator running bundled `maxpirateeb.gb` with 2×2 Bayer dithering + live serial controls |
| **Yellow 3-Color** | `m4` | Native Black/White/Yellow showcase using a custom `1.77 s` 3C LUT (or `o` for factory `32.94 s` OTP) |
| **Infinite Mario 2** | `m5` | 100% on-device procedural **Super Mario Bros. 2** runner (`src/mario2_runner.cpp`) with 3 cycling Subcon biomes (`SUBC`/`DSRT`/`SKY`), 18×28 tall Mario, Shy Guys, flying Beezos, Birdo mini-boss spitting oval eggs, pluckable/throwable Turnips, Twin Cherries, POW Blocks, Ceramic Vases, Hawk Checkpoint Arches, autonomous AI + instant manual takeover, and **9 real NES 2A03 SMB2 sound effects** + optional Overworld ragtime chiptune (`src/smb2_audio.cpp`) |

---

## Project Layout

```text
├── platformio.ini         # ESP32 PlatformIO config (-O3, 115200 upload baud for CH9102)
├── docs/                  # Live hardware webcam captures (3D/Bench & Mario 2)
└── src/
    ├── board_pins.h       # TTGO T5 V2.4.1 schematic-verified pinout & geometry
    ├── epd_video.h/.cpp   # Dual-core async IL0373 engine, BUSY ISR, 10 LUT modes, silicon probe
    ├── mono_canvas.h/.cpp # 1bpp canvas, 2x2/4x4 Bayer dithering, fast 8x8 transpose rotation
    ├── mario2_runner.*    # On-device generative Infinite Super Mario Bros. 2 engine
    ├── smb2_audio.h/.cpp  # 16 kHz IRAM NES 2A03 DAC1 synthesizer (GPIO 25 + GPIO 19 LDO)
    ├── gb_runner.h/.cpp   # Peanut-GB wrapper + bundled maxpirateeb.gb ROM
    ├── peanut_gb.h        # Single-header MIT Game Boy emulator core
    ├── maxpirate_rom.h    # Bundled homebrew DMG ROM
    └── main.cpp           # Modes, 3D rasterizer, buttons, auto-benchmark, live serial register lab
```

---

## Build, Flash & Controls

```bash
pio run -t upload
pio device monitor -b 115200
```

> Note: CH9102 USB-serial bridges on these boards flash most reliably at `115200` baud (already set in `platformio.ini`).

### Onboard Buttons
- **`BTN1` (GPIO 37)**: Cycle speed profile (`HYPER` → `SONIC` → `TURBO` → `GAME` → `CRISP` → `SHARP`)
- **`BTN2` (GPIO 38)**: Cycle mode (`BENCH` → `3DCUBE` → `SWEEP` → `GAMEBOY` → `YELLOW3C` → `MARIO2`)
- **`BTN3` (GPIO 39)** / **`BOOT` (GPIO 0)**: Charge-balanced panel clean (~1.37 s) — or **Jump** / **Pluck & Throw Turnip** in `MARIO2`

### Serial Console (`115200` baud)
- `1`..`6`: Switch speed profile (`1=HYPER`, `2=SONIC`, `3=TURBO`, `4=GAME`, `5=CRISP`, `6=SHARP`)
- `m0`..`m5`: Switch mode (`m0=Bench`, `m1=3D Cube`, `m2=Sweep`, `m3=Game Boy`, `m4=Yellow 3C`, `m5=Mario 2`)
- `z <0|1|2>`: Onboard speaker audio (`0=Mute`, `1=SMB2 SFX`, `2=SMB2 SFX + Overworld Ragtime Music`)
- `k <0..9>`: Select LUT architecture (`0=classic`, `1..3=VCOM-2x diff`, `4=VCOM-2x direct`, `5=biphasic`, `6=4-state overdrive`, `7=4-state+free biphasic`, `8=fractional ±30V/+15V`, `9=fractional black-first`)
- `e <wbF> <bwF>`, `a <bbH> <wwH>`, `d <vdh_hex> [vdl_hex]`, `v <vcom_hex>`, `r <pll_hex>`, `t <tcon_hex>`, `s <4..20>`, `w <0|1>`: Live register tuning
- `c`: Panel clean | `l`: Contrast Lab ladder | `o`: Factory 32.9 s OTP 3-color | `b`: Full 6-profile benchmark | `x`: Silicon probe
- Game Boy (`m3`): `w/a/s/d` = D-pad, `j` = A, `k` = B, `u` = SELECT, `i` = START
- Mario 2 (`m5`): `j`/`w` = Jump, `k`/`f` = Pluck / Throw Turnip (AI resumes automatically after 4 s idle)
