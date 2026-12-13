#include "smb2_audio.h"

#include <Arduino.h>
#include <driver/dac.h>
#include <soc/rtc_io_reg.h>
#include <soc/rtc_io_struct.h>

#include "board_pins.h"

namespace {

constexpr uint32_t kSampleRate = 16000U;
constexpr uint32_t kTimerDiv = 80U;        // 80MHz / 80 = 1MHz
constexpr uint32_t kAlarmUs = 62U;         // ~16,129 Hz

hw_timer_t *g_audio_timer = nullptr;
volatile uint8_t g_audio_mode = 1U;  // 0=mute, 1=SFX only (default), 2=SFX+BGM

// Active SFX synth state (updated in IRAM ISR)
struct SfxChannel {
  volatile uint8_t active_sfx;
  volatile uint32_t sample_idx;
  uint32_t phase;
  uint32_t phase2;
  uint16_t lfsr;
};

SfxChannel g_sfx = {0, 0, 0, 0, 0xACE1U};

// Jaunty Super Mario Bros. 2 Overworld Ragtime melody (MIDI-like Hz table, 0=rest)
// Iconic opening phrase of SMB2 Overworld theme!
struct NoteStep {
  uint16_t lead_hz;
  uint16_t bass_hz;
  uint8_t ticks;  // in 16th-note units (~95ms each)
};

static const NoteStep kSmb2Theme[] = {
    // Classic upbeat SMB2 ragtime intro riff!
    {523, 262, 1}, {659, 0, 1}, {784, 330, 2}, {988, 392, 1}, {1047, 0, 2}, {880, 349, 1},
    {784, 330, 2}, {659, 262, 1}, {523, 0, 1}, {587, 294, 2}, {659, 330, 2},
    {698, 349, 1}, {784, 0, 1}, {880, 440, 2}, {784, 392, 1}, {698, 0, 1}, {659, 330, 2},
    {587, 294, 1}, {659, 0, 1}, {587, 392, 2}, {523, 262, 2}, {0, 0, 2},
    // Second bouncy phrase!
    {659, 262, 1}, {784, 0, 1}, {880, 349, 1}, {988, 0, 1}, {1047, 523, 2}, {880, 440, 2},
    {784, 392, 1}, {880, 0, 1}, {784, 330, 1}, {659, 0, 1}, {587, 294, 2}, {523, 262, 2},
    {659, 330, 1}, {587, 0, 1}, {523, 262, 1}, {440, 220, 1}, {494, 247, 2}, {587, 294, 2},
    {523, 262, 3}, {0, 0, 1},
};
constexpr uint32_t kSmb2ThemeLen = sizeof(kSmb2Theme) / sizeof(kSmb2Theme[0]);
constexpr uint32_t kSamplesPerTick = 1550U;  // ~96ms per 16th note

uint32_t g_bgm_note = 0;
uint32_t g_bgm_sample = 0;
uint32_t g_bgm_phase1 = 0;
uint32_t g_bgm_phase2 = 0;

// Fast IRAM NES 2A03 Pulse oscillator (duty_thresh: 0x40000000 = 25%, 0x80000000 = 50%)
static inline int32_t IRAM_ATTR nes_pulse(uint32_t &phase, uint32_t hz, uint32_t duty_thresh) {
  if (hz == 0U) return 0;
  phase += hz * 268435U;  // (2^32 / 16000) = 268435
  return (phase < duty_thresh) ? 1 : -1;
}

static inline int32_t IRAM_ATTR nes_triangle(uint32_t &phase, uint32_t hz) {
  if (hz == 0U) return 0;
  phase += hz * 268435U;
  uint32_t top = phase >> 27;  // 0..31
  int32_t tri = (top < 16U) ? static_cast<int32_t>(top) : static_cast<int32_t>(31U - top);
  return (tri - 8);  // -8..+7
}

static inline int32_t IRAM_ATTR nes_noise(uint16_t &lfsr) {
  uint16_t bit = ((lfsr >> 0) ^ (lfsr >> 1)) & 1U;
  lfsr = (lfsr >> 1) | (bit << 14);
  return (lfsr & 1U) ? 1 : -1;
}

void IRAM_ATTR on_audio_timer() {
  const uint8_t mode = g_audio_mode;
  if (mode == 0U) {
    // Hold DAC cleanly at mid-rail (128) so NS4150 amp is completely silent with zero pop
    RTCIO.pad_dac[0].dac = 128;
    return;
  }

  int32_t mix = 0;

  // 1. Optional gentle SMB2 Overworld ragtime BGM (mode == 2)
  if (mode >= 2U) {
    const NoteStep &st = kSmb2Theme[g_bgm_note];
    const uint32_t dur = static_cast<uint32_t>(st.ticks) * kSamplesPerTick;
    // Slight staccato gap on last 15% of each note for crisp NES ragtime articulation!
    if (g_bgm_sample < (dur * 85U) / 100U) {
      mix += nes_pulse(g_bgm_phase1, st.lead_hz, 0x40000000U) * 7;
      mix += nes_triangle(g_bgm_phase2, st.bass_hz);  // -8..+7
    }
    ++g_bgm_sample;
    if (g_bgm_sample >= dur) {
      g_bgm_sample = 0;
      g_bgm_note = (g_bgm_note + 1U) % kSmb2ThemeLen;
    }
  }

  // 2. Authentic NES 2A03 Super Mario Bros. 2 Sound Effects!
  const uint8_t sfx = g_sfx.active_sfx;
  if (sfx != SMB2_SFX_NONE) {
    const uint32_t t = g_sfx.sample_idx++;
    int32_t s = 0;
    bool done = false;

    switch (sfx) {
      case SMB2_SFX_JUMP: {
        // Classic Mario 2 buoyant upward square sweep (210Hz -> 620Hz over 140ms)
        constexpr uint32_t kLen = 2240U;
        if (t >= kLen) { done = true; break; }
        uint32_t hz = 210U + (t * 410U) / kLen;
        int32_t env = static_cast<int32_t>(20U - (t * 14U) / kLen);
        s = nes_pulse(g_sfx.phase, hz, 0x40000000U) * env;
        break;
      }
      case SMB2_SFX_PLUCK: {
        // Iconic SMB2 turnip pluck: bouncy 2-step "bwoop-POP!" (170ms)
        if (t < 960U) {
          uint32_t hz = 240U + (t * 240U) / 960U;
          s = nes_pulse(g_sfx.phase, hz, 0x40000000U) * 20;
        } else if (t < 1280U) {
          s = 0;  // crisp gap
        } else if (t < 2560U) {
          uint32_t dt = t - 1280U;
          uint32_t hz = 520U + (dt * 420U) / 1280U;
          int32_t env = static_cast<int32_t>(22U - (dt * 16U) / 1280U);
          s = nes_pulse(g_sfx.phase, hz, 0x80000000U) * env;
        } else {
          done = true;
        }
        break;
      }
      case SMB2_SFX_THROW: {
        // Crisp throw chirp + tiny air whoosh (95ms)
        constexpr uint32_t kLen = 1520U;
        if (t >= kLen) { done = true; break; }
        uint32_t hz = 580U - (t * 320U) / kLen;
        int32_t env = static_cast<int32_t>(18U - (t * 14U) / kLen);
        s = nes_pulse(g_sfx.phase, hz, 0x40000000U) * env;
        if ((t & 3U) == 0U) s += nes_noise(g_sfx.lfsr) * (env / 3);
        break;
      }
      case SMB2_SFX_CHERRY: {
        // Classic bright SMB2 cherry pickup: B5 (988Hz) -> E6 (1319Hz) (150ms)
        if (t < 800U) {
          s = nes_pulse(g_sfx.phase, 988U, 0x80000000U) * 20;
        } else if (t < 2400U) {
          uint32_t dt = t - 800U;
          int32_t env = static_cast<int32_t>(20U - (dt * 16U) / 1600U);
          s = nes_pulse(g_sfx.phase, 1319U, 0x80000000U) * env;
        } else {
          done = true;
        }
        break;
      }
      case SMB2_SFX_ENEMY_KO: {
        // Punchy Shy Guy / Birdo hit: fast down-chirp + crisp noise smack (160ms)
        constexpr uint32_t kLen = 2560U;
        if (t >= kLen) { done = true; break; }
        uint32_t hz = (t < 700U) ? (380U + (t * 220U) / 700U) : (600U - ((t - 700U) * 460U) / (kLen - 700U));
        int32_t env = static_cast<int32_t>(22U - (t * 18U) / kLen);
        s = nes_pulse(g_sfx.phase, hz, 0x40000000U) * env;
        if (t < 1100U && (t & 1U) == 0U) {
          s += nes_noise(g_sfx.lfsr) * 8;
        }
        break;
      }
      case SMB2_SFX_POW: {
        // Dramatic POW block bass earthquake + noise blast (280ms)
        constexpr uint32_t kLen = 4480U;
        if (t >= kLen) { done = true; break; }
        int32_t env = static_cast<int32_t>(24U - (t * 22U) / kLen);
        uint32_t hz = 160U - (t * 100U) / kLen;
        s = nes_triangle(g_sfx.phase, hz) * 3;
        if ((t & 3U) == 0U) s += nes_noise(g_sfx.lfsr) * env;
        break;
      }
      case SMB2_SFX_STAR_1UP: {
        // Classic 6-note rising 5-cherry bonus fanfare (420ms)
        static const uint16_t kNotes[6] = {659, 784, 1319, 1047, 1175, 1568};
        uint32_t idx = t / 1120U;
        if (idx >= 6U) { done = true; break; }
        s = nes_pulse(g_sfx.phase, kNotes[idx], 0x40000000U) * 18;
        break;
      }
      case SMB2_SFX_HURT: {
        // Classic descending SMB2 damage wah-wah (220ms)
        constexpr uint32_t kLen = 3520U;
        if (t >= kLen) { done = true; break; }
        uint32_t hz = 420U - (t * 280U) / kLen;
        if ((t / 400U) & 1U) hz += 55U;
        int32_t env = static_cast<int32_t>(20U - (t * 16U) / kLen);
        s = nes_pulse(g_sfx.phase, hz, 0x80000000U) * env;
        break;
      }
      case SMB2_SFX_CHECKPOINT: {
        // Cheerful Subcon 100m checkpoint flourish (360ms)
        static const uint16_t kChk[5] = {523, 659, 784, 1047, 1319};
        uint32_t idx = t / 1150U;
        if (idx >= 5U) { done = true; break; }
        s = nes_pulse(g_sfx.phase, kChk[idx], 0x40000000U) * 18;
        break;
      }
      default:
        done = true;
        break;
    }

    if (done) {
      g_sfx.active_sfx = SMB2_SFX_NONE;
    } else {
      mix += s;
    }
  }

  // Clamp gently to keep NS4150 Class-D amp punchy, crisp, and distortion-free
  mix = (mix * 13) / 10;
  if (mix > 56) mix = 56;
  if (mix < -56) mix = -56;
  RTCIO.pad_dac[0].dac = static_cast<uint8_t>(128 + mix);
}

}  // namespace

void smb2_audio_init() {
  if (g_audio_timer != nullptr) return;
  // Enable U6 (ME6211) -> VCC3V3 power rail for U16 (NS4150) Class-D speaker amp!
  pinMode(t5_hw::kPinSpkPwrEn, OUTPUT);
  digitalWrite(t5_hw::kPinSpkPwrEn, HIGH);

  dac_output_enable(DAC_CHANNEL_1);  // GPIO 25 -> C68 -> NS4150 INN
  dac_output_voltage(DAC_CHANNEL_1, 128);

  g_audio_timer = timerBegin(0, kTimerDiv, true);
  timerAttachInterrupt(g_audio_timer, &on_audio_timer, true);
  timerAlarmWrite(g_audio_timer, kAlarmUs, true);
  timerAlarmEnable(g_audio_timer);
}

void smb2_audio_set_mode(uint8_t mode) {
  if (mode > 2U) mode = 0U;
  g_audio_mode = mode;
  digitalWrite(t5_hw::kPinSpkPwrEn, (mode > 0U) ? HIGH : LOW);
  if (mode == 0U) {
    g_sfx.active_sfx = SMB2_SFX_NONE;
  }
}

uint8_t smb2_audio_get_mode() {
  return g_audio_mode;
}

void smb2_audio_play_sfx(Smb2Sfx sfx) {
  if (g_audio_mode == 0U || sfx == SMB2_SFX_NONE) return;
  // Higher-priority celebratory/KO sounds don't get cut off by tiny jumps
  if (g_sfx.active_sfx == SMB2_SFX_STAR_1UP && sfx == SMB2_SFX_JUMP) return;
  g_sfx.sample_idx = 0;
  g_sfx.phase = 0;
  g_sfx.active_sfx = static_cast<uint8_t>(sfx);
}
