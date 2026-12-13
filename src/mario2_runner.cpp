#include "mario2_runner.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "mono_canvas.h"
#include "smb2_audio.h"

namespace {

constexpr uint16_t kW = t5_hw::kLogicalWidth;   // 296
constexpr uint16_t kH = t5_hw::kLogicalHeight;  // 128
constexpr uint16_t kPitch = t5_hw::kLogicalPitch;
constexpr size_t kBufBytes = t5_hw::kLogicalBufBytes;

constexpr int kHudH = 14;
constexpr int kGroundBaseY = 104;  // 104..127 = 24px rich chunky SMB2 ground
constexpr int kMaxSegs = 24;
constexpr int kMaxPlats = 20;
constexpr int kMaxEnemies = 16;
constexpr int kMaxItems = 24;
constexpr int kMaxProps = 20;
constexpr int kMaxProjs = 10;
constexpr int kMaxPuffs = 16;

enum Biome : uint8_t {
  BIOME_GRASS = 0,
  BIOME_DESERT = 1,
  BIOME_SKY = 2,
};

struct GroundSeg {
  bool active;
  int x, w, y;
  uint8_t biome;
};

struct Platform {
  bool active;
  int x, y, w;
  uint8_t style;  // 0=log bridge, 1=mushroom blocks, 2=cloud platform
};

struct Enemy {
  bool active;
  uint8_t kind;   // 0=ShyGuy, 1=Beezo (flying), 2=Birdo mini-boss!
  float x, y;
  float vx, vy;
  float base_y;
  float phase;
  uint8_t spit_cd;
  bool defeated;
};

struct Item {
  bool active;
  uint8_t kind;   // 0=Cherry, 1=Pluckable Turnip tuft, 2=POW block!
  float x, y;
  float phase;
};

struct Prop {
  bool active;
  uint8_t kind;   // 0=SMB2 Ceramic Vase, 1=Subcon Palm/Fern, 2=Hawk Checkpoint Arch
  int x, y, h;
};

struct Projectile {
  bool active;
  uint8_t kind;   // 0=Hero's thrown Turnip, 1=Birdo's white Egg!
  float x, y;
  float vx, vy;
  uint8_t spin;
};

struct Puff {
  bool active;
  float x, y;
  float vx, vy;
  uint8_t life;
  uint8_t kind;   // 0=dust, 1=star burst, 2=POW flash
};

struct Mario2State {
  uint32_t rng;
  uint32_t tick;

  float cam_x;
  int gen_x;
  int chunk_idx;
  uint8_t biome;
  uint32_t next_checkpoint_m;
  uint8_t shake_timer;

  // Hero (Tall Super Mario 2!)
  float px, py;
  float vx, vy;
  bool on_ground;
  bool holding_turnip;
  uint8_t hurt_timer;
  uint8_t star_timer;
  uint8_t run_frame;
  uint8_t hearts;
  uint8_t cherries;
  uint32_t score;
  uint16_t manual_cooldown;
  uint8_t jump_hold;

  GroundSeg segs[kMaxSegs];
  Platform plats[kMaxPlats];
  Enemy enemies[kMaxEnemies];
  Item items[kMaxItems];
  Prop props[kMaxProps];
  Projectile projs[kMaxProjs];
  Puff puffs[kMaxPuffs];
};

Mario2State g_m2;

inline uint32_t rng_next() {
  uint32_t x = g_m2.rng;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  g_m2.rng = x;
  return x;
}

inline int rng_range(int lo, int hi) {
  if (hi <= lo) return lo;
  return lo + static_cast<int>(rng_next() % static_cast<uint32_t>(hi - lo + 1));
}

inline void px_set(uint8_t *buf, int x, int y, bool white) {
  if (x < 0 || x >= kW || y < kHudH || y >= kH) return;
  mono_put_pixel(buf, kPitch, kW, kH, x, y, white);
}

// Draw bold sprite with crisp 1px white halo so foreground pops like ink-on-paper!
// '#' = jet black, '.' = crisp white interior, ' ' = transparent
void draw_sprite_halo(
    uint8_t *buf, int sx, int sy, int w, int h,
    const char *const *rows, bool flip_x = false) {
  // Pass 1: 1px white halo
  for (int r = 0; r < h; ++r) {
    const int dy = sy + r;
    if (dy < kHudH - 1 || dy > kH) continue;
    for (int c = 0; c < w; ++c) {
      const char ch = rows[r][flip_x ? (w - 1 - c) : c];
      if (ch == ' ') continue;
      const int dx = sx + c;
      px_set(buf, dx - 1, dy, true);
      px_set(buf, dx + 1, dy, true);
      px_set(buf, dx, dy - 1, true);
      px_set(buf, dx, dy + 1, true);
    }
  }
  // Pass 2: crisp sprite bitmap
  for (int r = 0; r < h; ++r) {
    const int dy = sy + r;
    if (dy < kHudH || dy >= kH) continue;
    for (int c = 0; c < w; ++c) {
      const char ch = rows[r][flip_x ? (w - 1 - c) : c];
      if (ch == '#') px_set(buf, sx + c, dy, false);
      else if (ch == '.') px_set(buf, sx + c, dy, true);
    }
  }
}

// =========================================================================
// BIG, BOLD, UNMISTAKABLY NES SUPER MARIO BROS. 2 PIXEL ART SPRITES!
// =========================================================================

// Tall Super Mario 2 — Run Frame 0 (18x28: iconic cap+visor, nose, stache, buttons, big stride!)
static const char *const kMarioRun0[28] = {
    "     ########     ",
    "   ############   ",
    "  #####..#######  ",
    "  ############### ",
    "  ############### ",
    "  ####......####  ",
    "  ###...##...###  ",
    "  ###...##....### ",
    "  ###.........### ",
    "   ###...#######  ",
    "   ####..######   ",
    "     #########    ",
    "   ####.....####  ",
    "  #####..#..##### ",
    " ###..#######..###",
    " ###..##.#.##..###",
    "  ##..#######..## ",
    "   ##.#######.##  ",
    "     #########    ",
    "    ###########   ",
    "   #####   #####  ",
    "  #####     ##### ",
    "  ####       #### ",
    "  ####       #### ",
    " #####       #####",
    " ######      #####",
    " ######      #####",
    "                  ",
};

// Tall Super Mario 2 — Run Frame 1 (mid-stride!)
static const char *const kMarioRun1[28] = {
    "                  ",
    "     ########     ",
    "   ############   ",
    "  #####..#######  ",
    "  ############### ",
    "  ############### ",
    "  ####......####  ",
    "  ###...##...###  ",
    "  ###...##....### ",
    "  ###.........### ",
    "   ###...#######  ",
    "   ####..######   ",
    "     #########    ",
    "    ###.....###   ",
    "   ####..#..####  ",
    "   ###.#####.###  ",
    "   ###.##.##.###  ",
    "    ##.#####.##   ",
    "     #########    ",
    "     #########    ",
    "     #### ####    ",
    "     #### ####    ",
    "     #### ####    ",
    "     ###   ###    ",
    "    ##### #####   ",
    "    ##### #####   ",
    "                  ",
    "                  ",
};

// Tall Super Mario 2 — Iconic Fist-Up Jump Pose (18x28!)
static const char *const kMarioJump[28] = {
    "             #### ",
    "     ########.### ",
    "   ############.# ",
    "  #####..#######  ",
    "  ##############  ",
    "  ####......####  ",
    "  ###...##...###  ",
    "  ###...##....### ",
    "  ###.........### ",
    "   ###...#######  ",
    "   ####..######   ",
    "  ##############  ",
    " ###..##.#.####   ",
    " ###..#########   ",
    "  ##..##.#.####   ",
    "   ##.########    ",
    "     #########    ",
    "    ###########   ",
    "   #####   #####  ",
    "  #####     ##### ",
    "  #####     ####  ",
    "  ####      ####  ",
    "  ####            ",
    "                  ",
    "                  ",
    "                  ",
    "                  ",
    "                  ",
};

// Tall Super Mario 2 — Carrying Giant Turnip Overhead (18x28!)
static const char *const kMarioCarry[28] = {
    "  ###        ###  ",
    "  ### ###### ###  ",
    "  ##############  ",
    "  #####..#######  ",
    "  ############### ",
    "  ####......####  ",
    "  ###...##...###  ",
    "  ###...##....### ",
    "  ###.........### ",
    "   ###...#######  ",
    "   ####..######   ",
    "     #########    ",
    "    ####.#.####   ",
    "    ###########   ",
    "    ###..#..###   ",
    "    ###########   ",
    "    ###.###.###   ",
    "    ###########   ",
    "     #########    ",
    "    ###########   ",
    "   #####   #####  ",
    "  #####     ##### ",
    "  ####       #### ",
    " #####       #####",
    " ######     ######",
    " ######     ######",
    "                  ",
    "                  ",
};

// BIG ICONIC SMB2 SHY GUY (18x18: hooded cloak + HUGE bright white oval mask + 2 big eyeholes!)
static const char *const kShyGuy0[18] = {
    "     ########     ",
    "   ############   ",
    "  ##############  ",
    " #####......##### ",
    " ####........#### ",
    " ###..##..##..### ",
    " ###..##..##..### ",
    " ###..##..##..### ",
    " ###..........### ",
    " ####...##...#### ",
    " #####......##### ",
    " ################ ",
    " ####.######.#### ",
    " ################ ",
    "  ##############  ",
    "   ####    ####   ",
    "  #####    #####  ",
    "                  ",
};

static const char *const kShyGuy1[18] = {
    "                  ",
    "     ########     ",
    "   ############   ",
    "  ##############  ",
    " #####......##### ",
    " ####........#### ",
    " ###..##..##..### ",
    " ###..##..##..### ",
    " ###..##..##..### ",
    " ###..........### ",
    " ####...##...#### ",
    " #####......##### ",
    " ################ ",
    " ####.######.#### ",
    "  ##############  ",
    "     ###  ###     ",
    "    ####  ####    ",
    "                  ",
};

// BIG ICONIC SMB2 FLYING BEEZO (20x16: big flapping wings + mask + forward spear!)
static const char *const kBeezo0[16] = {
    "     ####   ####    ",
    "    #....# #....#   ",
    "    ##...###...##   ",
    "      #########     ",
    "    #############   ",
    "  #####..###..##### ",
    "######...###...#####",
    "######.........#####",
    "   #####.....###### ",
    "    ##############  ",
    "     ############   ",
    "      ###    ###    ",
    "                    ",
    "                    ",
    "                    ",
    "                    ",
};

static const char *const kBeezo1[16] = {
    "                    ",
    "                    ",
    "      #########     ",
    "    #############   ",
    "  #####..###..##### ",
    "######...###...#####",
    "######.........#####",
    "   ###############  ",
    "  #...#########...# ",
    "  ####  #####  #### ",
    "      ###    ###    ",
    "                    ",
    "                    ",
    "                    ",
    "                    ",
    "                    ",
};

// ICONIC SMB2 BIRDO MINI-BOSS (22x26: head ribbon bow, eye, round egg-spitting snout, belly, boots!)
static const char *const kBirdo[26] = {
    "        ####  ####    ",
    "       #....##....#   ",
    "        ##########    ",
    "       ############   ",
    "      ####.....#####  ",
    "   #######..##..####  ",
    "  ##.....#..##..##### ",
    " ##......#......##### ",
    " ##..###.#......##### ",
    " ##......############ ",
    "  ##....############  ",
    "   ################   ",
    "      ###########     ",
    "     ####.....####    ",
    "    ####.......####   ",
    "    ###.........###   ",
    "    ###.........###   ",
    "    ####.......####   ",
    "     #############    ",
    "      ###########     ",
    "      ####   ####     ",
    "     #####   #####    ",
    "    ######   ######   ",
    "    ######   ######   ",
    "                      ",
    "                      ",
};

// GIANT SMB2 TURNIP / RADISH (16x16: big leafy crown + bright white bulb + cute eyes!)
static const char *const kTurnip[16] = {
    "  ###  ##  ###  ",
    "   ##########   ",
    "    ########    ",
    "   ##......##   ",
    "  ##........##  ",
    " ##..##..##..## ",
    " ##..##..##..## ",
    " ##..........## ",
    " ##....##....## ",
    " ##..........## ",
    "  ##........##  ",
    "   ##......##   ",
    "    ##....##    ",
    "     ######     ",
    "      ####      ",
    "       ##       ",
};

// Lush Swaying Subcon Grass Tuft (16x10)
static const char *const kGrassTuft0[10] = {
    "  ###  ##  ###  ",
    "  #### ## ####  ",
    "   ##########   ",
    "  #####..#####  ",
    "   ##########   ",
    "    ########    ",
    "   ##########   ",
    "  ############  ",
    " ############## ",
    "                ",
};

static const char *const kGrassTuft1[10] = {
    "   ###  ##  ### ",
    "  #### ## ####  ",
    "   ##########   ",
    "  #####..#####  ",
    "   ##########   ",
    "    ########    ",
    "   ##########   ",
    "  ############  ",
    " ############## ",
    "                ",
};

// BIG BOLD SMB2 TWIN CHERRIES (16x16!)
static const char *const kCherry[16] = {
    "       ######   ",
    "      ###  ###  ",
    "     ##      ## ",
    "    ##       ## ",
    "    ##       ## ",
    "   ####     ####",
    "  ######   #####",
    " ###..### ###..#",
    " ##....## ##...#",
    " ######## ######",
    " ######## ######",
    "  ######   #####",
    "   ####     ####",
    "                ",
    "                ",
    "                ",
};

// Iconic SMB2 POW BLOCK (16x16!)
static const char *const kPowBlock[16] = {
    "################",
    "################",
    "##............##",
    "##............##",
    "##.##..##.#.#.##",
    "##.#.#.#.##.#.##",
    "##.##..#.##.#.##",
    "##.#...#.##.#.##",
    "##.#...##..#..##",
    "##............##",
    "##............##",
    "################",
    "##.##########.##",
    "################",
    "################",
    "                ",
};

// Birdo White Oval Egg (12x10!)
static const char *const kBirdoEgg[10] = {
    "   ######   ",
    "  ##....##  ",
    " ##......## ",
    "##..#.....##",
    "##........##",
    "##........##",
    " ##......## ",
    "  ##....##  ",
    "   ######   ",
    "            ",
};

// HUD Hearts (8x7)
static const uint8_t kHeartFull[7] = {
    0b01101100, 0b11111110, 0b11111110, 0b11111110,
    0b01111100, 0b00111000, 0b00010000,
};
static const uint8_t kHeartEmpty[7] = {
    0b01101100, 0b10010010, 0b10000010, 0b10000010,
    0b01000100, 0b00101000, 0b00010000,
};

// =========================================================================
// PROCEDURAL LEVEL GENERATOR (RICH, ICONIC, ALWAYS-SOLVABLE SUBCON CHUNKS!)
// =========================================================================

void spawn_puff(float x, float y, float vx, float vy, uint8_t life, uint8_t kind) {
  for (auto &p : g_m2.puffs) {
    if (!p.active) {
      p.active = true;
      p.x = x; p.y = y; p.vx = vx; p.vy = vy;
      p.life = life; p.kind = kind;
      return;
    }
  }
}

void spawn_seg(int x, int w, int y, uint8_t biome) {
  for (auto &s : g_m2.segs) {
    if (!s.active) {
      s.active = true;
      s.x = x; s.w = w; s.y = y; s.biome = biome;
      return;
    }
  }
}

void spawn_plat(int x, int y, int w, uint8_t style) {
  for (auto &p : g_m2.plats) {
    if (!p.active) {
      p.active = true;
      p.x = x; p.y = y; p.w = w; p.style = style;
      return;
    }
  }
}

void spawn_enemy(uint8_t kind, float x, float y) {
  for (auto &e : g_m2.enemies) {
    if (!e.active) {
      e.active = true;
      e.kind = kind;
      e.x = x; e.y = y; e.base_y = y;
      e.vx = (kind == 1) ? -1.4f : ((kind == 2) ? 0.0f : -0.7f);
      e.vy = 0.0f;
      e.phase = static_cast<float>(rng_range(0, 62)) * 0.1f;
      e.spit_cd = 18;
      e.defeated = false;
      return;
    }
  }
}

void spawn_item(uint8_t kind, float x, float y) {
  for (auto &it : g_m2.items) {
    if (!it.active) {
      it.active = true;
      it.kind = kind;
      it.x = x; it.y = y;
      it.phase = static_cast<float>(rng_range(0, 62)) * 0.1f;
      return;
    }
  }
}

void spawn_prop(uint8_t kind, int x, int y, int h) {
  for (auto &pr : g_m2.props) {
    if (!pr.active) {
      pr.active = true;
      pr.kind = kind;
      pr.x = x; pr.y = y; pr.h = h;
      return;
    }
  }
}

void spawn_proj(uint8_t kind, float x, float y, float vx, float vy) {
  for (auto &j : g_m2.projs) {
    if (!j.active) {
      j.active = true;
      j.kind = kind;
      j.x = x; j.y = y; j.vx = vx; j.vy = vy;
      j.spin = 0;
      return;
    }
  }
}

void generate_next_chunk() {
  const uint8_t b = static_cast<uint8_t>((g_m2.chunk_idx / 5) % 3);
  g_m2.biome = b;
  const int x0 = g_m2.gen_x;

  // Cycle through 6 super-rich SMB2 setpieces (including Birdo boss encounter & POW block!)
  const int arch = (g_m2.chunk_idx < 1) ? 0
                   : ((g_m2.chunk_idx % 5) == 4) ? 5
                   : rng_range(0, 4);

  if (arch == 0) {
    // Classic Subcon World 1-1 Meadow: Turnip + Mushroom Bridge + Cherries + Shy Guy + Vase
    const int seg_w = 216;
    const int gy = kGroundBaseY;
    spawn_seg(x0, seg_w, gy, b);
    spawn_item(1, static_cast<float>(x0 + 30), static_cast<float>(gy - 10));
    spawn_plat(x0 + 62, gy - 38, 64, 1);  // Mushroom blocks!
    spawn_item(0, static_cast<float>(x0 + 70), static_cast<float>(gy - 56));
    spawn_item(0, static_cast<float>(x0 + 98), static_cast<float>(gy - 56));
    spawn_enemy(0, static_cast<float>(x0 + 148), static_cast<float>(gy - 18));
    spawn_prop(0, x0 + 184, gy - 26, 26);  // Iconic ceramic vase!
    spawn_item(0, static_cast<float>(x0 + 230), static_cast<float>(gy - 34));
    g_m2.gen_x = x0 + seg_w + 42;

  } else if (arch == 1) {
    // Cloud Sky Bridge over Subcon Chasm + Swooping Beezo!
    spawn_seg(x0, 76, kGroundBaseY, b);
    spawn_item(1, static_cast<float>(x0 + 24), static_cast<float>(kGroundBaseY - 10));

    const int p1x = x0 + 104;
    const int p1y = kGroundBaseY - 24;
    spawn_plat(p1x, p1y, 58, 2);
    spawn_item(0, static_cast<float>(p1x + 20), static_cast<float>(p1y - 18));

    const int p2x = p1x + 86;
    const int p2y = kGroundBaseY - 40;
    spawn_plat(p2x, p2y, 64, 0);
    spawn_item(0, static_cast<float>(p2x + 12), static_cast<float>(p2y - 18));
    spawn_item(0, static_cast<float>(p2x + 40), static_cast<float>(p2y - 18));
    spawn_enemy(1, static_cast<float>(p2x + 58), static_cast<float>(p2y - 20));

    const int l2x = p2x + 92;
    spawn_seg(l2x, 88, kGroundBaseY, b);
    spawn_enemy(0, static_cast<float>(l2x + 46), static_cast<float>(kGroundBaseY - 18));
    g_m2.gen_x = l2x + 88 + 38;

  } else if (arch == 2) {
    // SMB2 Vase & POW Block Alley (hit POW to quake-KO Shy Guys!)
    const int seg_w = 228;
    const int gy = kGroundBaseY;
    spawn_seg(x0, seg_w, gy, b);
    spawn_item(2, static_cast<float>(x0 + 46), static_cast<float>(gy - 16));  // POW BLOCK!
    spawn_prop(0, x0 + 88, gy - 26, 26);
    spawn_item(0, static_cast<float>(x0 + 91), static_cast<float>(gy - 46));
    spawn_enemy(0, static_cast<float>(x0 + 144), static_cast<float>(gy - 18));
    spawn_enemy(0, static_cast<float>(x0 + 188), static_cast<float>(gy - 18));
    spawn_plat(x0 + 126, gy - 46, 56, 2);
    spawn_item(0, static_cast<float>(x0 + 146), static_cast<float>(gy - 64));
    g_m2.gen_x = x0 + seg_w + 42;

  } else if (arch == 3) {
    // Stepped Subcon Mesa Ascent + High Leap!
    spawn_seg(x0, 78, kGroundBaseY, b);
    spawn_item(1, static_cast<float>(x0 + 28), static_cast<float>(kGroundBaseY - 10));

    spawn_seg(x0 + 78, 120, kGroundBaseY - 22, b);
    spawn_item(0, static_cast<float>(x0 + 102), static_cast<float>(kGroundBaseY - 42));
    spawn_item(0, static_cast<float>(x0 + 128), static_cast<float>(kGroundBaseY - 46));
    spawn_enemy(0, static_cast<float>(x0 + 160), static_cast<float>(kGroundBaseY - 40));

    spawn_seg(x0 + 240, 92, kGroundBaseY, b);
    spawn_enemy(1, static_cast<float>(x0 + 276), static_cast<float>(kGroundBaseY - 48));
    g_m2.gen_x = x0 + 240 + 92 + 38;

  } else if (arch == 4) {
    // Double Turnip Gallery + Shy Guy Rush!
    const int seg_w = 216;
    const int gy = kGroundBaseY;
    spawn_seg(x0, seg_w, gy, b);
    spawn_item(1, static_cast<float>(x0 + 24), static_cast<float>(gy - 10));
    spawn_plat(x0 + 54, gy - 36, 54, 0);
    spawn_item(0, static_cast<float>(x0 + 72), static_cast<float>(gy - 54));
    spawn_enemy(0, static_cast<float>(x0 + 118), static_cast<float>(gy - 18));
    spawn_item(1, static_cast<float>(x0 + 146), static_cast<float>(gy - 10));
    spawn_enemy(0, static_cast<float>(x0 + 186), static_cast<float>(gy - 18));
    g_m2.gen_x = x0 + seg_w + 40;

  } else {
    // ICONIC BIRDO MINI-BOSS ARENA + SUBCON HAWK CHECKPOINT ARCH!
    const int seg_w = 256;
    const int gy = kGroundBaseY;
    spawn_seg(x0, seg_w, gy, b);
    // Two turnips so Mario can pluck & blast Birdo!
    spawn_item(1, static_cast<float>(x0 + 34), static_cast<float>(gy - 10));
    spawn_item(1, static_cast<float>(x0 + 78), static_cast<float>(gy - 10));
    spawn_plat(x0 + 56, gy - 40, 56, 1);
    spawn_item(0, static_cast<float>(x0 + 76), static_cast<float>(gy - 58));
    // BIRDO standing guard spitting white oval eggs!
    spawn_enemy(2, static_cast<float>(x0 + 168), static_cast<float>(gy - 25));
    // Iconic Subcon Arch Gate behind Birdo!
    spawn_prop(2, x0 + 216, gy - 36, 36);
    g_m2.gen_x = x0 + seg_w + 38;
  }

  ++g_m2.chunk_idx;
}

void prune_old_entities() {
  const int cutoff = static_cast<int>(g_m2.cam_x) - 64;
  for (auto &s : g_m2.segs)    if (s.active && (s.x + s.w) < cutoff) s.active = false;
  for (auto &p : g_m2.plats)   if (p.active && (p.x + p.w) < cutoff) p.active = false;
  for (auto &e : g_m2.enemies) if (e.active && (e.x < cutoff - 24 || e.y > kH + 36)) e.active = false;
  for (auto &i : g_m2.items)   if (i.active && i.x < cutoff) i.active = false;
  for (auto &r : g_m2.props)   if (r.active && (r.x + 36) < cutoff) r.active = false;
  for (auto &j : g_m2.projs)   if (j.active && (j.x < cutoff || j.x > g_m2.cam_x + kW + 40 || j.y > kH + 24)) j.active = false;
}

int find_floor_y(float x0, float x1, float prev_feet_y, float new_feet_y) {
  int best_y = 9999;
  for (const auto &s : g_m2.segs) {
    if (!s.active) continue;
    if (x1 > s.x && x0 < (s.x + s.w)) {
      if (prev_feet_y <= s.y + 8 && new_feet_y >= s.y && s.y < best_y) best_y = s.y;
    }
  }
  for (const auto &p : g_m2.plats) {
    if (!p.active) continue;
    if (x1 > p.x && x0 < (p.x + p.w)) {
      if (prev_feet_y <= p.y + 7 && new_feet_y >= p.y && p.y < best_y) best_y = p.y;
    }
  }
  for (const auto &pr : g_m2.props) {
    if (!pr.active || pr.kind != 0) continue;
    if (x1 > pr.x && x0 < (pr.x + 24)) {
      if (prev_feet_y <= pr.y + 7 && new_feet_y >= pr.y && pr.y < best_y) best_y = pr.y;
    }
  }
  return best_y;
}

bool has_solid_below(float x) {
  for (const auto &s : g_m2.segs) {
    if (s.active && x >= s.x && x <= (s.x + s.w)) return true;
  }
  for (const auto &p : g_m2.plats) {
    if (p.active && x >= p.x && x <= (p.x + p.w)) return true;
  }
  return false;
}

int ground_y_at(float x) {
  int best = 9999;
  for (const auto &s : g_m2.segs) {
    if (s.active && x >= s.x && x <= (s.x + s.w) && s.y < best) best = s.y;
  }
  return best;
}

void trigger_pow_quake() {
  g_m2.shake_timer = 8;
  smb2_audio_play_sfx(SMB2_SFX_POW);
  for (auto &e : g_m2.enemies) {
    if (!e.active || e.defeated) continue;
    if (e.x >= g_m2.cam_x - 10.0f && e.x <= g_m2.cam_x + kW + 20.0f) {
      e.defeated = true;
      e.vx = 1.5f;
      e.vy = -6.0f;
      g_m2.score += 250;
      spawn_puff(e.x + 9, e.y + 6, 0.0f, -1.5f, 10, 1);
    }
  }
}

void throw_turnip() {
  if (!g_m2.holding_turnip) return;
  g_m2.holding_turnip = false;
  spawn_proj(0, g_m2.px + 14.0f, g_m2.py - 22.0f, g_m2.vx + 5.2f, -3.4f);
  smb2_audio_play_sfx(SMB2_SFX_THROW);
  spawn_puff(g_m2.px + 16.0f, g_m2.py - 20.0f, 1.0f, -0.6f, 6, 0);
}

void decide_ai_controls(bool &want_jump, bool &want_action) {
  want_jump = false;
  want_action = false;
  const float px = g_m2.px;
  const float py = g_m2.py;

  // 1. Throw carried turnip when Shy Guy, Beezo, or Birdo is in range!
  if (g_m2.holding_turnip) {
    for (const auto &e : g_m2.enemies) {
      if (!e.active || e.defeated) continue;
      const float dx = e.x - px;
      const float dy = fabsf((e.y + 10.0f) - (py - 14.0f));
      if (dx > 20.0f && dx < 135.0f && dy < 38.0f) {
        want_action = true;
        break;
      }
    }
  }

  // 2. Pluck nearby grass tuft automatically!
  if (g_m2.on_ground && !g_m2.holding_turnip) {
    for (const auto &it : g_m2.items) {
      if (!it.active || it.kind != 1) continue;
      if (fabsf(it.x - (px + 8.0f)) < 16.0f && fabsf((it.y + 10.0f) - py) < 14.0f) {
        want_action = true;
        break;
      }
    }
  }

  if (!g_m2.on_ground) {
    if (g_m2.vy < 0.0f && !has_solid_below(px + 24.0f)) want_jump = true;
    return;
  }

  // 3. Jump right at the edge of an imminent pit!
  if (!has_solid_below(px + 13.0f) || !has_solid_below(px + 19.0f)) {
    want_jump = true;
    return;
  }

  // 4. Jump over incoming Birdo Egg!
  for (const auto &j : g_m2.projs) {
    if (!j.active || j.kind != 1) continue;
    const float dx = j.x - px;
    if (dx > 6.0f && dx < 46.0f && j.y > py - 24.0f) {
      want_jump = true;
      return;
    }
  }

  // 5. Jump onto mesa step or over ceramic vase!
  const int cur_gy = ground_y_at(px + 8.0f);
  const int ahead_gy = ground_y_at(px + 28.0f);
  if (ahead_gy < cur_gy - 6) {
    want_jump = true;
    return;
  }
  for (const auto &pr : g_m2.props) {
    if (!pr.active || pr.kind != 0) continue;
    const float dx = pr.x - px;
    if (dx > 2.0f && dx < 32.0f && pr.y < py - 4.0f) {
      want_jump = true;
      return;
    }
  }

  // 6. Jump onto/over Shy Guy, Birdo, or low Beezo!
  for (const auto &e : g_m2.enemies) {
    if (!e.active || e.defeated) continue;
    const float dx = e.x - px;
    if (dx > 4.0f && dx < 42.0f) {
      if ((e.kind == 0 || e.kind == 2) && fabsf((e.y + 18.0f) - py) < 22.0f) {
        want_jump = true;
        return;
      }
      if (e.kind == 1 && e.y > py - 26.0f && e.y < py + 4.0f) {
        want_jump = true;
        return;
      }
    }
  }

  // 7. Jump up to overhead cherry platforms!
  for (const auto &p : g_m2.plats) {
    if (!p.active) continue;
    const float dx = p.x - px;
    if (dx > -4.0f && dx < 26.0f && p.y < py - 14.0f && p.y > py - 50.0f) {
      want_jump = true;
      return;
    }
  }
}

// =========================================================================
// CRISP INK-ON-PAPER NES SMB2 RENDERING (ZERO MUDDY SCROLLING DITHER!)
// =========================================================================

void draw_cloud(uint8_t *buf, int cx, int cy, int w) {
  mono_fill_circle(buf, kPitch, kW, kH, cx + 8, cy + 9, 7, false);
  mono_fill_circle(buf, kPitch, kW, kH, cx + w / 2, cy + 6, 9, false);
  mono_fill_circle(buf, kPitch, kW, kH, cx + w - 8, cy + 9, 7, false);
  mono_fill_rect(buf, kPitch, kW, kH, cx + 8, cy + 7, w - 16, 9, false);
  mono_fill_circle(buf, kPitch, kW, kH, cx + 8, cy + 8, 4, true);
  mono_fill_circle(buf, kPitch, kW, kH, cx + w / 2, cy + 5, 6, true);
  mono_fill_circle(buf, kPitch, kW, kH, cx + w - 8, cy + 8, 4, true);
  mono_fill_rect(buf, kPitch, kW, kH, cx + 8, cy + 6, w - 16, 6, true);
  // Iconic SMB2 smiling cloud eyes!
  mono_fill_rect(buf, kPitch, kW, kH, cx + w / 2 - 4, cy + 4, 2, 3, false);
  mono_fill_rect(buf, kPitch, kW, kH, cx + w / 2 + 2, cy + 4, 2, 3, false);
}

void draw_parallax_bg(uint8_t *buf) {
  // 1. Drifting bold SMB2 smiling clouds (0.20x parallax)
  const int cloud_off = static_cast<int>(g_m2.cam_x * 0.20f);
  for (int i = 0; i < 3; ++i) {
    int cx = ((i * 114 - cloud_off) % (kW + 76) + (kW + 76)) % (kW + 76) - 48;
    int cy = 18 + (i & 1) * 11;
    draw_cloud(buf, cx, cy, (i & 1) ? 36 : 46);
  }

  // 2. Clean hollow Subcon Hills / Desert Pyramids (0.36x parallax — pure snow-white interior, zero horizontal bars!)
  const int hill_off = static_cast<int>(g_m2.cam_x * 0.36f);
  for (int i = -1; i < 4; ++i) {
    const int span = 128;
    int hx = i * span - (hill_off % span);
    if (g_m2.biome == BIOME_DESERT) {
      // Clean crisp hollow pyramid silhouette (2px diagonal edges + tiny doorway, pure snow-white inside!)
      const int peak_x = hx + 56;
      const int peak_y = 66;
      const int base_w = 34;
      mono_draw_line(buf, kPitch, kW, kH, peak_x - base_w, kGroundBaseY, peak_x, peak_y, false);
      mono_draw_line(buf, kPitch, kW, kH, peak_x - base_w + 1, kGroundBaseY, peak_x + 1, peak_y, false);
      mono_draw_line(buf, kPitch, kW, kH, peak_x, peak_y, peak_x + base_w, kGroundBaseY, false);
      mono_draw_line(buf, kPitch, kW, kH, peak_x - 1, peak_y, peak_x + base_w - 1, kGroundBaseY, false);
      // Small iconic SMB2 pyramid arch door at base
      mono_draw_frame(buf, kPitch, kW, kH, peak_x - 5, kGroundBaseY - 12, 10, 12, 2, false);
    } else {
      // Classic World 1-1 Rounded Subcon Hill with crisp 2px outline + iconic vertical windows!
      const int hill_w = 58;
      const int hill_h = (i & 1) ? 32 : 22;
      const int hy = kGroundBaseY - hill_h;
      for (int y = hy; y < kGroundBaseY; ++y) {
        int dy = y - hy;
        int inset = (dy < 8) ? (8 - dy) : 0;
        int lx = hx + 16 + inset;
        int rx = hx + 16 + hill_w - inset;
        if (dy < 2) {
          mono_fill_rect(buf, kPitch, kW, kH, lx, y, rx - lx, 2, false);
        } else {
          px_set(buf, lx, y, false); px_set(buf, lx + 1, y, false);
          px_set(buf, rx - 1, y, false); px_set(buf, rx, y, false);
        }
      }
      mono_fill_rect(buf, kPitch, kW, kH, hx + 34, hy + 7, 3, 7, false);
      mono_fill_rect(buf, kPitch, kW, kH, hx + 46, hy + 10, 3, 7, false);
    }
  }
}

void draw_ground_and_platforms(uint8_t *buf, int shake_y) {
  const int cam = static_cast<int>(g_m2.cam_x);

  for (const auto &s : g_m2.segs) {
    if (!s.active) continue;
    int sx = s.x - cam;
    if (sx + s.w < 0 || sx >= kW) continue;
    int x0 = (sx < 0) ? 0 : sx;
    int x1 = (sx + s.w > kW) ? kW : (sx + s.w);
    int sy = s.y + shake_y;

    mono_fill_rect(buf, kPitch, kW, kH, x0, sy, x1 - x0, kH - sy, true);
    // Bold 4px black grass top + 3px cliffs
    mono_fill_rect(buf, kPitch, kW, kH, x0, sy, x1 - x0, 4, false);
    if (sx >= 0 && sx < kW) mono_fill_rect(buf, kPitch, kW, kH, sx, sy, 3, kH - sy, false);
    if (sx + s.w - 3 >= 0 && sx + s.w <= kW) {
      mono_fill_rect(buf, kPitch, kW, kH, sx + s.w - 3, sy, 3, kH - sy, false);
    }

    // Lush SMB2 scalloped grass blades below top edge
    for (int x = x0; x < x1; ++x) {
      const int mod = (x + cam) & 7;
      if (mod < 5) {
        px_set(buf, x, sy + 4, false);
        px_set(buf, x, sy + 5, false);
        if (mod >= 1 && mod <= 3) px_set(buf, x, sy + 6, false);
      }
    }

    // Crisp classic NES brick masonry below turf
    for (int y = sy + 8; y < kH; ++y) {
      const int by = (y - (sy + 8));
      const int row_in_tile = by & 7;
      const int tile_row = by >> 3;
      if (row_in_tile < 2) {
        mono_fill_rect(buf, kPitch, kW, kH, x0, y, x1 - x0, 1, false);
      } else {
        const int shift = (tile_row & 1) ? 8 : 0;
        for (int x = x0; x < x1; ++x) {
          const int tx = (x + cam + shift) & 15;
          if (tx < 2 || (tx >= 5 && tx <= 10 && row_in_tile >= 3 && row_in_tile <= 5)) {
            px_set(buf, x, y, false);
          }
        }
      }
    }
  }

  for (const auto &p : g_m2.plats) {
    if (!p.active) continue;
    int sx = p.x - cam;
    if (sx + p.w < 0 || sx >= kW) continue;
    int x0 = (sx < 0) ? 0 : sx;
    int x1 = (sx + p.w > kW) ? kW : (sx + p.w);
    int w = x1 - x0;
    int py = p.y + shake_y;

    if (p.style == 2) {
      mono_fill_rect(buf, kPitch, kW, kH, x0, py, w, 10, false);
      if (w > 6) mono_fill_rect(buf, kPitch, kW, kH, x0 + 3, py + 3, w - 6, 4, true);
    } else if (p.style == 1) {
      mono_fill_rect(buf, kPitch, kW, kH, x0, py, w, 14, false);
      for (int bx = sx; bx < sx + p.w; bx += 16) {
        mono_fill_rect(buf, kPitch, kW, kH, bx + 2, py + 2, 12, 6, true);
        mono_fill_rect(buf, kPitch, kW, kH, bx + 6, py + 3, 4, 4, false);
        mono_fill_rect(buf, kPitch, kW, kH, bx + 5, py + 9, 6, 3, true);
      }
    } else {
      mono_fill_rect(buf, kPitch, kW, kH, x0, py, w, 10, false);
      for (int bx = sx + 4; bx < sx + p.w - 6; bx += 12) {
        mono_fill_rect(buf, kPitch, kW, kH, bx, py + 3, 6, 4, true);
      }
    }
  }

  // Iconic SMB2 Ceramic Vases & Subcon Hawk Checkpoint Arches!
  for (const auto &pr : g_m2.props) {
    if (!pr.active) continue;
    int sx = pr.x - cam;
    int py = pr.y + shake_y;
    if (sx + 32 < 0 || sx >= kW) continue;

    if (pr.kind == 0) {
      // Ceramic Vase with curved side handles + glossy highlight!
      mono_fill_rect(buf, kPitch, kW, kH, sx, py, 24, 6, false);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 3, py + 2, 7, 2, true);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 2, py + 6, 20, pr.h - 6, false);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 6, py + 8, 3, pr.h - 10, true);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 11, py + 8, 1, pr.h - 10, true);
    } else if (pr.kind == 2) {
      // Iconic SMB2 Subcon Goal/Checkpoint Archway!
      mono_fill_rect(buf, kPitch, kW, kH, sx, py, 28, pr.h, false);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 6, py + 10, 16, pr.h - 10, true);
      // Crown jewel + eyes on top of Hawk Arch!
      mono_fill_rect(buf, kPitch, kW, kH, sx + 5, py + 3, 4, 4, true);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 19, py + 3, 4, 4, true);
      mono_fill_rect(buf, kPitch, kW, kH, sx + 12, py + 4, 4, 3, true);
    }
  }
}

void draw_hud(uint8_t *buf, float live_fps) {
  mono_fill_rect(buf, kPitch, kW, kH, 0, 0, kW, kHudH - 1, false);
  for (uint8_t h = 0; h < 3; ++h) {
    const uint8_t *bmp = (h < g_m2.hearts) ? kHeartFull : kHeartEmpty;
    const int hx = 4 + h * 10;
    for (int r = 0; r < 7; ++r) {
      for (int c = 0; c < 7; ++c) {
        if (bmp[r] & (0x80U >> c)) {
          mono_put_pixel(buf, kPitch, kW, kH, hx + c, 3 + r, true);
        }
      }
    }
  }

  const char *bname = (g_m2.biome == BIOME_DESERT) ? "DSRT" :
                      (g_m2.biome == BIOME_SKY) ? "SKY" : "SUBC";
  char hud[64];
  const uint32_t dist_m = static_cast<uint32_t>(g_m2.px / 16.0f);
  snprintf(hud, sizeof(hud), "SMB2 %s C:%u %05lu %lum %.1fFPS",
           bname, g_m2.cherries,
           static_cast<unsigned long>(g_m2.score),
           static_cast<unsigned long>(dist_m),
           live_fps);
  mono_draw_text(buf, kPitch, kW, kH, 38, 3, hud, 1, true);
}

}  // namespace

void mario2_init(uint32_t seed) {
  memset(&g_m2, 0, sizeof(g_m2));
  g_m2.rng = (seed == 0U) ? 0x5B2CAFE1U : seed;
  g_m2.hearts = 3;
  g_m2.px = 44.0f;
  g_m2.py = static_cast<float>(kGroundBaseY);
  g_m2.vx = 2.8f;
  g_m2.on_ground = true;
  g_m2.next_checkpoint_m = 100U;

  // Iconic opening World 1-1 Subcon runway
  spawn_seg(-32, 248, kGroundBaseY, BIOME_GRASS);
  spawn_item(1, 96.0f, static_cast<float>(kGroundBaseY - 10));
  spawn_plat(118, kGroundBaseY - 38, 64, 1);
  spawn_item(0, 128.0f, static_cast<float>(kGroundBaseY - 56));
  spawn_item(0, 154.0f, static_cast<float>(kGroundBaseY - 56));
  spawn_enemy(0, 192.0f, static_cast<float>(kGroundBaseY - 18));
  g_m2.gen_x = 248;

  while (g_m2.gen_x < static_cast<int>(g_m2.cam_x) + kW + 280) {
    generate_next_chunk();
  }
}

void mario2_step_and_render(
    uint8_t *canvas_296x128,
    float live_fps,
    bool manual_jump,
    bool manual_action) {
  ++g_m2.tick;

  // Frame-rate independent physics scale (normalized around 12 FPS crisp base!)
  const float fps = (live_fps > 5.0f && live_fps < 65.0f) ? live_fps : 12.0f;
  const float dt = 12.0f / fps;  // ~1.0 at 12 FPS, ~0.5 at 24 FPS -> identical real-world speed!

  if (manual_jump || manual_action) {
    g_m2.manual_cooldown = static_cast<uint16_t>(fps * 4.0f);
  } else if (g_m2.manual_cooldown > 0) {
    --g_m2.manual_cooldown;
  }

  bool want_jump = manual_jump;
  bool want_action = manual_action;
  if (g_m2.manual_cooldown == 0) {
    decide_ai_controls(want_jump, want_action);
  }

  // Smooth classic NES Mario 2 run pace (~40 px/sec!)
  g_m2.vx = (3.35f + fminf(0.85f, g_m2.px / 18000.0f)) * dt;

  // Handle plucking / throwing turnips!
  if (want_action) {
    if (g_m2.holding_turnip) {
      throw_turnip();
    } else if (g_m2.on_ground) {
      for (auto &it : g_m2.items) {
        if (!it.active || it.kind != 1) continue;
        if (fabsf(it.x - (g_m2.px + 8.0f)) < 18.0f && fabsf((it.y + 10.0f) - g_m2.py) < 16.0f) {
          it.active = false;
          g_m2.holding_turnip = true;
          g_m2.score += 50;
          smb2_audio_play_sfx(SMB2_SFX_PLUCK);
          spawn_puff(it.x + 2, it.y, -1.0f, -2.0f, 6, 0);
          spawn_puff(it.x + 12, it.y, 1.0f, -2.0f, 6, 0);
          break;
        }
      }
    }
  }
  if (g_m2.hurt_timer > 0) --g_m2.hurt_timer;
  if (g_m2.star_timer > 0) --g_m2.star_timer;
  if (g_m2.shake_timer > 0) --g_m2.shake_timer;

  // Snappy SMB2 jump physics tuned to clear every chasm cleanly!
  if (want_jump && g_m2.on_ground) {
    g_m2.vy = -9.1f;
    g_m2.on_ground = false;
    g_m2.jump_hold = 4;
    smb2_audio_play_sfx(SMB2_SFX_JUMP);
    spawn_puff(g_m2.px + 6, g_m2.py - 2, -0.8f, -0.5f, 5, 0);
  } else if (want_jump && g_m2.jump_hold > 0 && g_m2.vy < 0.0f) {
    g_m2.vy -= 0.48f * dt;
    --g_m2.jump_hold;
  } else {
    g_m2.jump_hold = 0;
  }

  const float prev_py = g_m2.py;
  g_m2.px += g_m2.vx;
  g_m2.vy += 0.92f * dt;
  if (g_m2.vy > 10.0f) g_m2.vy = 10.0f;
  g_m2.py += g_m2.vy * dt;

  // Floor / platform collision
  g_m2.on_ground = false;
  if (g_m2.vy >= 0.0f) {
    const int fy = find_floor_y(g_m2.px + 3.0f, g_m2.px + 15.0f, prev_py, g_m2.py);
    if (fy < 9999) {
      if (g_m2.vy > 5.0f) {
        spawn_puff(g_m2.px + 9, static_cast<float>(fy - 2), -0.8f, -0.6f, 5, 0);
      }
      g_m2.py = static_cast<float>(fy);
      g_m2.vy = 0.0f;
      g_m2.on_ground = true;
    }
  }

  // Pit rescue
  if (g_m2.py > kH + 24.0f) {
    smb2_audio_play_sfx(SMB2_SFX_HURT);
    if (g_m2.hearts > 1) {
      --g_m2.hearts;
      g_m2.hurt_timer = 24;
      g_m2.py = 34.0f;
      g_m2.vy = -1.5f;
    } else {
      mario2_init(rng_next() ^ g_m2.tick);
      return;
    }
  }

  if (g_m2.on_ground && (g_m2.tick % 2U) == 0U) {
    g_m2.run_frame ^= 1U;
  }

  // 100m checkpoint fanfare!
  const uint32_t dist_m = static_cast<uint32_t>(g_m2.px / 16.0f);
  if (dist_m >= g_m2.next_checkpoint_m) {
    g_m2.next_checkpoint_m += 100U;
    g_m2.score += 1000;
    smb2_audio_play_sfx(SMB2_SFX_CHECKPOINT);
  }

  g_m2.cam_x = g_m2.px - 62.0f;
  if (g_m2.cam_x < 0.0f) g_m2.cam_x = 0.0f;

  while (g_m2.gen_x < static_cast<int>(g_m2.cam_x) + kW + 260) {
    generate_next_chunk();
  }
  prune_old_entities();

  // Update projectiles (Hero turnips + Birdo eggs!)
  for (auto &j : g_m2.projs) {
    if (!j.active) continue;
    j.x += j.vx * dt;
    if (j.kind == 0) {
      j.vy += 0.65f * dt;
      j.y += j.vy * dt;
      ++j.spin;
      for (auto &e : g_m2.enemies) {
        if (!e.active || e.defeated) continue;
        if (fabsf(j.x - (e.x + 9.0f)) < 18.0f && fabsf(j.y - (e.y + 10.0f)) < 18.0f) {
          e.defeated = true;
          e.vx = 2.4f;
          e.vy = -5.8f;
          j.vx = -1.8f;
          j.vy = -4.2f;
          g_m2.score += (e.kind == 2) ? 500 : 200;
          smb2_audio_play_sfx(SMB2_SFX_ENEMY_KO);
          spawn_puff(e.x + 9, e.y + 6, 0.0f, -1.5f, 10, 1);
          break;
        }
      }
    } else {
      // Birdo's white oval egg flies straight horizontally!
      if (fabsf(j.x - (g_m2.px + 9.0f)) < 12.0f && fabsf(j.y - (g_m2.py - 12.0f)) < 14.0f) {
        j.active = false;
        if (g_m2.hurt_timer == 0 && g_m2.star_timer == 0) {
          if (g_m2.hearts > 1) --g_m2.hearts;
          else g_m2.hearts = 3;
          g_m2.hurt_timer = 22;
          g_m2.vy = -5.0f;
          smb2_audio_play_sfx(SMB2_SFX_HURT);
        }
      }
    }
  }

  // Update enemies (Shy Guys, Beezos, and Birdo!)
  for (auto &e : g_m2.enemies) {
    if (!e.active) continue;
    if (e.defeated) {
      e.x += e.vx * dt;
      e.vy += 0.85f * dt;
      e.y += e.vy * dt;
      continue;
    }

    if (e.kind == 1) {
      e.x += e.vx * dt;
      e.phase += 0.24f * dt;
      e.y = e.base_y + sinf(e.phase) * 14.0f;
    } else if (e.kind == 2) {
      // Birdo spits an oval egg periodically when on screen!
      const float sx = e.x - g_m2.cam_x;
      if (sx > 60.0f && sx < kW - 10.0f) {
        if (e.spit_cd > 0) --e.spit_cd;
        else {
          e.spit_cd = 22;
          spawn_proj(1, e.x - 4.0f, e.y + 8.0f, -3.8f, 0.0f);
          smb2_audio_play_sfx(SMB2_SFX_THROW);
        }
      }
    } else {
      const float nx = e.x + e.vx * dt;
      if (!has_solid_below(nx + 4.0f) || !has_solid_below(nx + 14.0f)) e.vx = -e.vx;
      else e.x = nx;
    }

    const float dx = fabsf((g_m2.px + 9.0f) - (e.x + 9.0f));
    const float dy = g_m2.py - (e.y + 6.0f);
    if (dx < 14.0f) {
      if (g_m2.vy >= 0.0f && prev_py <= e.y + 10.0f && g_m2.py >= e.y - 2.0f) {
        g_m2.vy = -7.6f;
        g_m2.on_ground = false;
        e.defeated = true;
        e.vy = -4.6f;
        e.vx = 1.8f;
        g_m2.score += (e.kind == 2) ? 500 : 150;
        smb2_audio_play_sfx(SMB2_SFX_ENEMY_KO);
        spawn_puff(e.x + 9, e.y + 2, 0.0f, -1.6f, 10, 1);
      } else if (dy > 6.0f && dy < 24.0f && g_m2.hurt_timer == 0) {
        if (g_m2.star_timer > 0) {
          e.defeated = true;
          e.vy = -5.5f;
          g_m2.score += 200;
          smb2_audio_play_sfx(SMB2_SFX_ENEMY_KO);
        } else {
          if (g_m2.hearts > 1) --g_m2.hearts;
          else g_m2.hearts = 3;
          g_m2.hurt_timer = 22;
          g_m2.vy = -5.2f;
          smb2_audio_play_sfx(SMB2_SFX_HURT);
        }
      }
    }
  }

  // Collect cherries & hit POW blocks!
  for (auto &it : g_m2.items) {
    if (!it.active) continue;
    it.phase += 0.28f * dt;
    if (it.kind == 0) {
      if (fabsf((g_m2.px + 9.0f) - (it.x + 8.0f)) < 16.0f &&
          fabsf((g_m2.py - 14.0f) - (it.y + 8.0f)) < 18.0f) {
        it.active = false;
        ++g_m2.cherries;
        g_m2.score += 100;
        spawn_puff(it.x + 8, it.y + 6, 0.0f, -1.5f, 8, 1);
        if ((g_m2.cherries % 5U) == 0U) {
          if (g_m2.hearts < 3) ++g_m2.hearts;
          g_m2.star_timer = 45;
          g_m2.score += 500;
          smb2_audio_play_sfx(SMB2_SFX_STAR_1UP);
        } else {
          smb2_audio_play_sfx(SMB2_SFX_CHERRY);
        }
      }
    } else if (it.kind == 2) {
      // Touching / running through POW block triggers dramatic earthquake KO!
      if (fabsf((g_m2.px + 9.0f) - (it.x + 8.0f)) < 16.0f &&
          fabsf((g_m2.py - 12.0f) - (it.y + 8.0f)) < 18.0f) {
        it.active = false;
        trigger_pow_quake();
      }
    }
  }

  for (auto &pf : g_m2.puffs) {
    if (!pf.active) continue;
    pf.x += pf.vx * dt;
    pf.y += pf.vy * dt;
    if (pf.life > 1) --pf.life;
    else pf.active = false;
  }

  if ((g_m2.tick % 3U) == 0U) ++g_m2.score;

  // =========================================================================
  // RENDER CRISP INK-ON-PAPER SMB2 SCENE
  // =========================================================================
  mono_clear(canvas_296x128, kBufBytes, true);
  const int shake_y = (g_m2.shake_timer > 0) ? ((g_m2.shake_timer & 1U) ? -3 : 3) : 0;

  draw_parallax_bg(canvas_296x128);
  draw_ground_and_platforms(canvas_296x128, shake_y);

  const int cam = static_cast<int>(g_m2.cam_x);

  // Items (Cherries, Grass Tufts, POW Blocks!)
  for (const auto &it : g_m2.items) {
    if (!it.active) continue;
    const int sx = static_cast<int>(it.x) - cam;
    if (sx < -20 || sx > kW + 20) continue;
    if (it.kind == 0) {
      const int bob = static_cast<int>(sinf(it.phase) * 2.5f);
      draw_sprite_halo(canvas_296x128, sx, static_cast<int>(it.y) + bob + shake_y, 16, 16, kCherry);
    } else if (it.kind == 1) {
      const bool sway = ((g_m2.tick >> 2) & 1U) != 0U;
      draw_sprite_halo(canvas_296x128, sx, static_cast<int>(it.y) + shake_y, 16, 10,
                       sway ? kGrassTuft1 : kGrassTuft0);
    } else if (it.kind == 2) {
      draw_sprite_halo(canvas_296x128, sx, static_cast<int>(it.y) + shake_y, 16, 16, kPowBlock);
    }
  }

  // Enemies (Shy Guys, Beezos, and Birdo!)
  for (const auto &e : g_m2.enemies) {
    if (!e.active) continue;
    const int sx = static_cast<int>(e.x) - cam;
    const int sy = static_cast<int>(e.y) + shake_y;
    if (sx < -26 || sx > kW + 26) continue;
    const bool anim = ((g_m2.tick >> 1) & 1U) != 0U;
    if (e.kind == 2) {
      draw_sprite_halo(canvas_296x128, sx, sy, 22, 26, kBirdo);
    } else if (e.kind == 1) {
      draw_sprite_halo(canvas_296x128, sx, sy, 20, 16, anim ? kBeezo1 : kBeezo0);
    } else {
      draw_sprite_halo(canvas_296x128, sx, sy, 18, 18, anim ? kShyGuy1 : kShyGuy0, e.vx > 0.0f);
    }
  }

  // Thrown Turnips & Birdo Eggs!
  for (const auto &j : g_m2.projs) {
    if (!j.active) continue;
    const int sx = static_cast<int>(j.x) - cam;
    const int sy = static_cast<int>(j.y) + shake_y;
    if (j.kind == 1) {
      draw_sprite_halo(canvas_296x128, sx - 6, sy - 5, 12, 10, kBirdoEgg);
    } else {
      draw_sprite_halo(canvas_296x128, sx - 8, sy - 8, 16, 16, kTurnip, (j.spin & 1U) != 0U);
    }
  }

  // Tall Super Mario 2 Hero (always solid & crisp — never blink invisible!)
  {
    const int hx = static_cast<int>(g_m2.px) - cam;
    const int hy = static_cast<int>(g_m2.py) - 27 + shake_y;
    const char *const *spr = kMarioRun0;
    if (g_m2.holding_turnip) spr = kMarioCarry;
    else if (!g_m2.on_ground) spr = kMarioJump;
    else spr = (g_m2.run_frame == 0) ? kMarioRun0 : kMarioRun1;
    draw_sprite_halo(canvas_296x128, hx, hy, 18, 28, spr);

    if (g_m2.holding_turnip) {
      draw_sprite_halo(canvas_296x128, hx + 1, hy - 14, 16, 16, kTurnip);
    }
    if (g_m2.star_timer > 0 && (g_m2.tick & 1U) != 0U) {
      mono_draw_circle(canvas_296x128, kPitch, kW, kH, hx + 9, hy + 14, 15, false);
    }
  }

  // Bold dust puffs & star sparkles
  for (const auto &pf : g_m2.puffs) {
    if (!pf.active) continue;
    const int sx = static_cast<int>(pf.x) - cam;
    const int sy = static_cast<int>(pf.y) + shake_y;
    if (pf.kind == 1) {
      const int r = (pf.life > 4) ? 5 : 3;
      mono_fill_rect(canvas_296x128, kPitch, kW, kH, sx - r, sy - 1, r * 2 + 1, 2, false);
      mono_fill_rect(canvas_296x128, kPitch, kW, kH, sx - 1, sy - r, 2, r * 2 + 1, false);
    } else {
      mono_fill_circle(canvas_296x128, kPitch, kW, kH, sx, sy, (pf.life > 3) ? 3 : 2, false);
      mono_fill_circle(canvas_296x128, kPitch, kW, kH, sx, sy, 1, true);
    }
  }

  draw_hud(canvas_296x128, live_fps);
}
