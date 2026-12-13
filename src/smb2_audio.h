#pragma once

#include <stdint.h>

enum Smb2Sfx : uint8_t {
  SMB2_SFX_NONE = 0,
  SMB2_SFX_JUMP,
  SMB2_SFX_PLUCK,
  SMB2_SFX_THROW,
  SMB2_SFX_CHERRY,
  SMB2_SFX_ENEMY_KO,
  SMB2_SFX_POW,
  SMB2_SFX_STAR_1UP,
  SMB2_SFX_HURT,
  SMB2_SFX_CHECKPOINT,
};

// Audio mode: 0 = muted, 1 = authentic SMB2 SFX only (default), 2 = SFX + SMB2 Overworld chiptune
void smb2_audio_init();
void smb2_audio_set_mode(uint8_t mode);
uint8_t smb2_audio_get_mode();
void smb2_audio_play_sfx(Smb2Sfx sfx);
