#pragma once

#include <stdint.h>

namespace t5_hw {

// Native IL0373 / GDEW029Z10 (2.9" 3-color Yellow) geometry
static constexpr uint16_t kNativeWidth = 128U;
static constexpr uint16_t kNativeHeight = 296U;
static constexpr uint16_t kNativePitch = kNativeWidth / 8U;  // 16 bytes/row
static constexpr uint32_t kNativeBufBytes =
    static_cast<uint32_t>(kNativePitch) * kNativeHeight;     // 4736 bytes

// Logical landscape geometry (296 x 128)
static constexpr uint16_t kLogicalWidth = kNativeHeight;     // 296
static constexpr uint16_t kLogicalHeight = kNativeWidth;     // 128
static constexpr uint16_t kLogicalPitch = kLogicalWidth / 8U;  // 37 bytes/row
static constexpr uint32_t kLogicalBufBytes =
    static_cast<uint32_t>(kLogicalPitch) * kLogicalHeight;   // 4736 bytes

// TTGO T5 V2.4.1 pin map (verified against T5_V2.4 schematic & live hardware)
static constexpr int kPinMosi = EPD_MOSI;    // 23
static constexpr int kPinSclk = EPD_SCLK;    // 18
static constexpr int kPinCs = EPD_CS;        // 5
static constexpr int kPinDc = EPD_DC;        // 17
static constexpr int kPinRst = EPD_RST;      // 16
static constexpr int kPinBusy = EPD_BUSY;    // 4 (active LOW)

static constexpr int kPinBtn1 = BTN_1;       // 37 (active LOW)
static constexpr int kPinBtn2 = BTN_2;       // 38 (active LOW)
static constexpr int kPinBtn3 = BTN_3;       // 39 (active LOW)
static constexpr int kPinBtnBoot = BTN_BOOT; // 0  (active LOW)

static constexpr int kPinSpk = SPK_PIN;          // 25 (DAC1 -> NS4150)
static constexpr int kPinSpkPwrEn = SPK_PWR_EN;  // 19
static constexpr int kPinAdcBat = ADC_BAT_PIN;   // 35

}  // namespace t5_hw
