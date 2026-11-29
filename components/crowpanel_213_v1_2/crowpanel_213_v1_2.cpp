#include "crowpanel_213_v1_2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>

#include <driver/gpio.h>
#include <esp_rom_gpio.h>
#include <soc/gpio_periph.h>
#include <driver/spi_master.h>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

namespace esphome::crowpanel_213_v1_2 {

static const char *const TAG = "crowpanel_213_v1_2";

// The board wires the panel's SPI clock and data to GPIO12 and GPIO11, the S3's own SPI2 pins.
static constexpr gpio_num_t PANEL_CLOCK = GPIO_NUM_12, PANEL_DATA = GPIO_NUM_11;

// The supplies stay on until ACTIVE_MS passes without an update, or for at most MAX_ACTIVE_MS at a
// stretch however often updates come. Switching them on takes about 40 ms and off about 30 ms.
static constexpr uint32_t ACTIVE_MS = 5000;
static constexpr uint32_t MAX_ACTIVE_MS = 60000;

// Frame rates (0x30): 5 Hz steps from 5 Hz at 0x00 to 120 Hz at 0x17, then 10 Hz steps to 200 Hz,
// as on the 4.2". This controller's clock runs about 2.5% slow: 0x09 measured 48.8 Hz, 0x17
// 116.7 Hz and 0x1F 195 Hz.
static constexpr uint8_t FRAMES_50_HZ = 0x09;
// The seven-grey half steps' fastest: at 200 Hz this panel's ink did not move for them at all.
static constexpr float MAX_HALF_HZ = 170;
// The self-balanced waveforms start from the 4.2"'s, which were tuned at 50 Hz and 11 °C, and their
// frame rate follows the temperature from there; this panel's own four greys and half steps were
// tuned at 17 and 18 °C on that scale, where the half steps' 120 Hz is 170 Hz on the controller.
static constexpr float TUNED_CELSIUS = 11, TUNED_HZ = 50, TUNED_HALF_HZ = 120;

// A waveform as kept here is the 4.2" driver's: five tables of six groups of seven bytes, VCOM,
// then one for each pixel state, named by the pixel's NEW bit then its OLD bit, 1 white: WW, BW
// (white to black), WB (black to white), BB. A group is a repeat count, four phases (the level in
// the top two bits, frames in the rest: 0 V, VSH 0x40, VSL 0x80) and two state repeats. VSH
// (+15 V) drives a pixel black and VSL (-15 V) white. Every waveform below spends as long at one as
// at the other, so no refresh leaves a net drive on any pixel. load_waveform_ repacks it.
static constexpr size_t TABLE = 42, WAVEFORM = CrowPanel213V1_2::WAVEFORM;
static_assert(WAVEFORM == 5 * TABLE);
static constexpr uint8_t TABLE_WW = 1, TABLE_BW = 2, TABLE_WB = 3, TABLE_BB = 4;

// How many frames table t of a waveform runs.
static constexpr int frames(const uint8_t *waveform, int t) {
  int total = 0;
  for (int g = 0; g < 6; g++) {
    const uint8_t *group = waveform + t * TABLE + g * 7;
    const int ab = (group[1] & 0x3F) + (group[2] & 0x3F), cd = (group[3] & 0x3F) + (group[4] & 0x3F);
    total += group[0] * (ab * group[5] + cd * group[6]);
  }
  return total;
}

// Waveshare's four-grey waveform for their 4.2in V2 panel (their notice is in
// THIRD_PARTY_NOTICES.md), as the 5.79" driver runs it: group 1 once rather than five times.
// The grey waveforms here keep its VCOM, white and black tables and retune its dark and light
// ones.
static constexpr uint8_t GREY_LUT[WAVEFORM] = {
  // VCOM, then a table per pixel state; 6 groups each of RP, phases A to D, SR_AB, SR_CD
  0x01, 0x0A, 0x1B, 0x0F, 0x03, 0x01, 0x01,  // VCOM group 0
  0x01, 0x0A, 0x01, 0x0A, 0x01, 0x01, 0x01,  // VCOM group 1
  0x05, 0x08, 0x03, 0x02, 0x04, 0x01, 0x01,  // VCOM group 2
  0x01, 0x04, 0x04, 0x02, 0x00, 0x01, 0x01,  // VCOM group 3
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // VCOM group 4
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // VCOM group 5
  0x01, 0x0A, 0x1B, 0x0F, 0x03, 0x01, 0x01,  // WW group 0
  0x01, 0x4A, 0x01, 0x8A, 0x01, 0x01, 0x01,  // WW group 1
  0x05, 0x48, 0x03, 0x82, 0x84, 0x01, 0x01,  // WW group 2
  0x01, 0x84, 0x84, 0x82, 0x00, 0x01, 0x01,  // WW group 3
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // WW group 4
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // WW group 5
  0x01, 0x0A, 0x1B, 0x8F, 0x03, 0x01, 0x01,  // BW group 0
  0x01, 0x4A, 0x01, 0x8A, 0x01, 0x01, 0x01,  // BW group 1
  0x05, 0x48, 0x83, 0x82, 0x04, 0x01, 0x01,  // BW group 2
  0x01, 0x04, 0x04, 0x02, 0x00, 0x01, 0x01,  // BW group 3
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // BW group 4
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // BW group 5
  0x01, 0x8A, 0x1B, 0x8F, 0x03, 0x01, 0x01,  // WB group 0
  0x01, 0x4A, 0x01, 0x8A, 0x01, 0x01, 0x01,  // WB group 1
  0x05, 0x48, 0x83, 0x02, 0x04, 0x01, 0x01,  // WB group 2
  0x01, 0x04, 0x04, 0x02, 0x00, 0x01, 0x01,  // WB group 3
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // WB group 4
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // WB group 5
  0x01, 0x8A, 0x9B, 0x8F, 0x03, 0x01, 0x01,  // BB group 0
  0x01, 0x4A, 0x01, 0x8A, 0x01, 0x01, 0x01,  // BB group 1
  0x05, 0x48, 0x03, 0x42, 0x04, 0x01, 0x01,  // BB group 2
  0x01, 0x04, 0x04, 0x42, 0x00, 0x01, 0x01,  // BB group 3
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // BB group 4
  0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,  // BB group 5
};

// The cold partial refresh's waveform, for the first update after a boot or a wake, before the
// driver knows what the glass shows: a pixel turning black is pushed towards white for 25 frames,
// then towards black for 25, and one turning white the other way round. Pixels that keep their
// colour get no drive at all, so greys survive.
struct PartialWaveform {
  uint8_t bytes[WAVEFORM];
  constexpr PartialWaveform() : bytes() {
    constexpr uint8_t FRAMES = 25, NONE = FRAMES, BLACK = 0x40 | FRAMES, WHITE = 0x80 | FRAMES;
    constexpr uint8_t phases[5][2] = {{NONE, NONE}, {NONE, NONE}, {WHITE, BLACK}, {BLACK, WHITE}, {NONE, NONE}};
    for (int t = 0; t < 5; t++) {
      bytes[t * TABLE] = 1;
      bytes[t * TABLE + 1] = phases[t][0];
      bytes[t * TABLE + 2] = phases[t][1];
      bytes[t * TABLE + 5] = 1;
      bytes[t * TABLE + 6] = 1;
    }
  }
};
static constexpr PartialWaveform PARTIAL{};

// A grey waveform: Waveshare's, with groups 0 to 3 of its dark (WB) and light (BW) tables given.
// VCOM's first phase grows until its table runs exactly as long as the longest of the others: the
// refresh lasts as long as that, and a frame of VCOM at its null beyond it would change nothing.
struct GreyWaveform {
  uint8_t bytes[WAVEFORM];
  constexpr GreyWaveform(const uint8_t (&dark)[4][4], const uint8_t (&light)[4][4]) : bytes() {
    for (size_t i = 0; i < WAVEFORM; i++)
      bytes[i] = GREY_LUT[i];
    for (int g = 0; g < 4; g++) {
      for (int p = 0; p < 4; p++) {
        bytes[TABLE_WB * TABLE + g * 7 + 1 + p] = dark[g][p];
        bytes[TABLE_BW * TABLE + g * 7 + 1 + p] = light[g][p];
      }
    }
    int longest = 0;
    for (int t = 1; t < 5; t++)
      longest = frames(this->bytes, t) > longest ? frames(this->bytes, t) : longest;
    const int extra = longest - frames(this->bytes, 0);
    if (extra > 0)
      bytes[1] = static_cast<uint8_t>(bytes[1] + extra);
  }
};
// The 4.2"'s, tuned on that panel with VCOM at its null, against flat white and black frames, first
// on the camera's codes and then in perceptual lightness (CIE L*: docs/crowpanel-579.md, "Measuring
// greys"). Where a grey lands hangs on the table's last few frames: 9 of black against 3 of white
// in each of group 2's five repeats leaves dark grey at 0.22, one more of black at the very end
// 0.12. So the tables end on a short run of their own instead, which also tunes them finer than a
// frame in each repeat: for dark grey at a third (0.33 in L* as four greys), 2 frames of black and
// 2 of white; at a sixth (0.16 as seven), 2 and 1. One frame of black fewer left both 0.08 light.
// Light grey, two thirds: 7 of black against 4 of white in each repeat, then 1 more of white, 0.74
// as four greys; a frame of black before that white took it to 0.60, so it stays a touch light.
// Each is balanced by its white in group 0.
static constexpr uint8_t DARK_THIRD[4][4] = {
    {0x8F, 0x1B, 0x8F, 0x03}, {0x4A, 0x01, 0x8A, 0x01}, {0x49, 0x83, 0x02, 0x04}, {0x42, 0x82, 0x02, 0x00}};
static constexpr uint8_t DARK_SIXTH[4][4] = {
    {0x8F, 0x1B, 0x90, 0x03}, {0x4A, 0x01, 0x8A, 0x01}, {0x49, 0x83, 0x02, 0x04}, {0x42, 0x81, 0x02, 0x00}};
static constexpr uint8_t LIGHT[4][4] = {
    {0x0A, 0x1B, 0x8E, 0x03}, {0x4A, 0x01, 0x8A, 0x01}, {0x47, 0x83, 0x81, 0x04}, {0x81, 0x04, 0x02, 0x00}};
// This panel's four greys: the 4.2"'s tables landed them at 0.39 and 0.77, so dark grey ends on a
// frame of black more and light grey on a frame of black before its last white, each paid back by
// a frame of white in group 0. They read 0.30 and 0.66.
static constexpr uint8_t FOUR_DARK[4][4] = {
    {0x90, 0x1B, 0x8F, 0x03}, {0x4A, 0x01, 0x8A, 0x01}, {0x49, 0x83, 0x02, 0x04}, {0x43, 0x82, 0x02, 0x00}};
static constexpr uint8_t FOUR_LIGHT[4][4] = {
    {0x0A, 0x1B, 0x8F, 0x03}, {0x4A, 0x01, 0x8A, 0x01}, {0x47, 0x83, 0x81, 0x04}, {0x41, 0x81, 0x04, 0x01}};
// Four greys in even steps, as anti-aliased text blends them.
static constexpr GreyWaveform FOUR_GREY{FOUR_DARK, FOUR_LIGHT};
// The seven-grey refresh's middle pass: black, a sixth, two thirds and white.
static constexpr GreyWaveform EVEN_GREY{DARK_SIXTH, LIGHT};

// The seven-grey refresh's outer passes: a half step, towards black before the middle pass and
// towards white after it, so the two cancel. The pixel's two RAM bits say which: level 2 (and
// white, which a push and a pull leave white) from dark grey (WB), level 3 from dark grey (BW),
// level 5 from light grey (WW), or for levels 0, 1 and 4, a trim (BB), towards white before and
// towards black after. This ink barely moves for short frames and then all at once: at 18 °C, 3, 5
// and 4 frames moved nothing at 200 Hz and took levels 2, 3 and 5 nearly to white at 70 Hz. At
// 170 Hz, 2, 4 and 3 frames and a 2-frame trim land the seven at 0.00, 0.11, 0.32, 0.48, 0.70,
// 0.83 and 1.00 in L* (docs/crowpanel-579.md, "Measuring greys"); 1 frame took level 2 to 0.25,
// and 3 took level 3 to 0.46. They speed up with the middle pass; past MAX_HALF_HZ they run at it
// with their frames scaled to match.
struct HalfStepWaveform {
  uint8_t bytes[WAVEFORM];
  constexpr HalfStepWaveform(bool white, uint8_t level_2, uint8_t level_3, uint8_t level_5, uint8_t trim) : bytes() {
    // Phase A is level 2's length; B and C add what levels 3 and 5 need beyond it.
    const uint8_t shorter = level_3 < level_5 ? level_3 : level_5, longer = level_3 < level_5 ? level_5 : level_3;
    const uint8_t lengths[3] = {level_2, static_cast<uint8_t>(shorter - level_2),
                                static_cast<uint8_t>(longer - shorter)};
    const uint8_t phases_3 = level_3 == longer ? 0b111 : 0b011, phases_5 = level_5 == longer ? 0b111 : 0b011;
    const uint8_t phases_of_table[5] = {0, phases_5, phases_3, 0b001, 0};  // VCOM, WW, BW, WB, BB
    const uint8_t drive = white ? 0x80 : 0x40;
    for (int t = 0; t < 5; t++) {
      bytes[t * TABLE] = 1;
      for (int p = 0; p < 3; p++)
        bytes[t * TABLE + 1 + p] = (((phases_of_table[t] >> p) & 1) ? drive : 0) | lengths[p];
      bytes[t * TABLE + 4] = trim;  // phase D: the trim, driven only in BB
      bytes[t * TABLE + 5] = 1;
      bytes[t * TABLE + 6] = 1;
    }
    bytes[TABLE_BB * TABLE + 4] = (white ? 0x40 : 0x80) | trim;  // BB: towards white before, black after
  }
};
static constexpr uint8_t HALF_LENGTHS[4] = {2, 4, 3, 2};  // levels 2, 3 and 5, and the trim
static constexpr HalfStepWaveform HALF_TO_BLACK{false, HALF_LENGTHS[0], HALF_LENGTHS[1], HALF_LENGTHS[2],
                                                HALF_LENGTHS[3]};
static constexpr HalfStepWaveform HALF_TO_WHITE{true, HALF_LENGTHS[0], HALF_LENGTHS[1], HALF_LENGTHS[2],
                                                HALF_LENGTHS[3]};

// Waveforms of group 0 only, with phases A to C of the given lengths and, for each table, the level
// in each phase (0 none, 1 VSH, black, 2 VSL, white).
struct SimpleWaveform {
  uint8_t bytes[WAVEFORM];
  constexpr SimpleWaveform(const uint8_t (&lengths)[3], const uint8_t (&levels)[5][3]) : bytes() {
    for (int t = 0; t < 5; t++) {
      bytes[t * TABLE] = 1;
      for (int p = 0; p < 3; p++)
        bytes[t * TABLE + 1 + p] = levels[t][p] << 6 | lengths[p];
      bytes[t * TABLE + 5] = 1;
      bytes[t * TABLE + 6] = 1;
    }
  }
};
// The full black and white refresh, Elecrow's for the 4.2": every pixel pushed the far way for 20
// frames, rested for 10, then pushed to its colour for 20. About 1 s at 50 Hz.
static constexpr SimpleWaveform BLACK_WHITE{{20, 10, 20}, {{0, 0, 0}, {1, 0, 2}, {2, 0, 1}, {1, 0, 2}, {2, 0, 1}}};
static constexpr uint8_t FAST_FRAMES = 15;
// A fast partial pushes a changing pixel one way only: 15 frames towards its new colour, against
// the balanced partial's 50. Here, after a grey refresh at 18 °C, 12 frames took black to 0.93 of
// white and 15 to 0.95, where the grey refresh's own white over a black it had just cleared read
// 0.96; both took white fully to black. Each push leaves its pixel out of balance, which the driver
// records and later cancels.
static constexpr SimpleWaveform ONE_WAY{{FAST_FRAMES, 0, 0}, {{0}, {0}, {1}, {2}, {0}}};
// Cancelling, with OLD saying which pixels are out of balance and NEW what the glass shows: a push
// back the other way. It runs just before a full refresh, whose flash hides it.
static constexpr SimpleWaveform CORRECTION{{FAST_FRAMES, 0, 0}, {{0}, {1}, {2}, {0}, {0}}};
// The same cancelling when no full refresh follows: a push back long enough to take the pixel all
// the way over, then 25 frames of its own colour, so it ends where it was, having blinked.
static constexpr uint8_t SETTLE_RETURN = 25;
static constexpr SimpleWaveform SETTLE{
    {FAST_FRAMES + SETTLE_RETURN, SETTLE_RETURN, 0}, {{0}, {1, 2}, {2, 1}, {0}, {0}}};

// Glides. A pixel pushed one way for a few frames moves part of the way, and how far hangs on where
// it starts. This ink barely moves for the shortest frames (see the half steps), so its scans run
// at 170 Hz, not the 4.2"'s 200. At 18 °C, in L*, from a white settled by the black and white
// refresh, 0, 2, 4, 6, 8, 12, 16, 20, 28, 40 and 64 frames of black given as scans of 1, 2, 4, 8,
// 16 and 32 frames left 1.00, 0.91, 0.68, 0.53, 0.40, 0.22, 0.10, 0.03, -0.04, -0.08 and -0.12;
// from a settled black, as much white left 0.00, 0.04, 0.17, 0.34, 0.38, 0.63, 0.67, 0.78, 0.84,
// 0.86 and 0.88. A pixel loses its way between scans, so 8 frames in one went less far than 6 in
// two. Read backwards, each level sits so far along each curve, and a glide from one level to
// another started as the difference, the ends 48. Pixels fresh from a grey refresh move far less
// for black than that: from white the table's first guesses landed up to 0.38 light. Tuned on the
// camera against an exact refresh of the same picture (a 7x7 grid of every level to every other),
// each glide moved by its error over its measured slope, the next round was within 0.02 everywhere,
// 0.007 out on average, and the one after within the measurement's 0.01. Frames at 170 Hz, from
// level (row) to level (column), + black and - white.
//
// Ticks are 4-frame scans one after another. From a grey refresh's white, in L*, they left 0.85,
// 0.56, 0.38, 0.28, 0.19, 0.15, 0.08, 0.02, -0.01 and -0.04 after 4, 8, 12, 16, 20, 24, 32, 40, 48
// and 64 frames; from its black, 0.15, 0.52, 0.74, 0.81, 0.85, 0.88, 0.90, 0.91, 0.90 and 0.90.
// White ticked from black stops short of a refreshed white, so a pixel ticked to white lands at
// about 0.90 until a grey refresh settles it; glides to white reach it. Below black the curve is
// held at 0, and past its top at 0.91. Both curves flatten after about 40 frames, so ticks go as
// far as they go.
static constexpr uint8_t FRAMES_170_HZ = 0x1C;
static constexpr float GLIDE_CELSIUS = 18;
static constexpr CrowPanel213V1_2::GlideTuning GLIDES{
    {
        {0, -7, -11, -14, -16, -25, -46},
        {34, 0, -5, -6, -10, -20, -42},
        {38, 6, 0, -3, -8, -18, -41},
        {42, 12, 6, 0, -5, -14, -37},
        {45, 18, 14, 8, 0, -9, -31},
        {47, 20, 18, 13, 5, 0, -22},
        {51, 24, 21, 18, 12, 7, 0},
    },
    4,
    0,
    255,
    64,
    {{0, 1.00f}, {4, .85f}, {8, .56f}, {12, .38f}, {16, .28f}, {20, .19f}, {24, .15f}, {32, .08f}, {40, .02f},
     {48, 0}, {64, 0}},
    {{0, 0}, {4, .15f}, {8, .52f}, {12, .74f}, {16, .81f}, {20, .85f}, {24, .88f}, {32, .90f}, {40, .91f},
     {48, .91f}, {64, .91f}},
};

// One of a glide's scans, or a tick, or a scan cancelling them: with the planes as masks, black on
// BW and white on WB for `frames` frames (two phases past the 63 a phase holds), WW and BB holding.
static SimpleWaveform scan_waveform(uint8_t frames) {
  const uint8_t a = frames > 63 ? frames / 2 : frames, b = static_cast<uint8_t>(frames - a);
  return SimpleWaveform{{a, b, 0}, {{0}, {0}, {1, 1}, {2, 2}, {0}}};
}

// The net drive a waveform leaves on pixels using table t, in frames: VSH counts one way and VSL
// the other, with the group and state repeats. Returns a value far from 0 for anything this driver
// should never send: VDHR, or a VCOM table that leaves its DC level.
static constexpr int net_drive(const uint8_t *waveform, int t) {
  constexpr int INVALID = 1 << 20;
  int net = 0;
  for (int g = 0; g < 6; g++) {
    const uint8_t *group = waveform + t * TABLE + g * 7;
    for (int pair = 0; pair < 2; pair++) {
      int frames = 0;
      for (int i = 0; i < 2; i++) {
        const int level = group[1 + 2 * pair + i] >> 6, length = group[1 + 2 * pair + i] & 0x3F;
        if (level == 3 || (t == 0 && level != 0))
          return INVALID;
        frames += level == 1 ? length : level == 2 ? -length : 0;
      }
      net += frames * group[5 + pair] * group[0];
    }
  }
  return net;
}
// Whether VCOM's table runs at least as long as every pixel's. The controller runs each table on
// its own timing, the longest setting the refresh, and fills a shorter one's end with 0 V; VCOM
// should hold its DC level to the end. Each table's net drive counts the same whatever its timing.
static constexpr bool vcom_lasts(const uint8_t *waveform) {
  for (int t = 1; t < 5; t++) {
    if (frames(waveform, t) > frames(waveform, 0))
      return false;
  }
  return true;
}

// Whether the waveforms run in turn leave no net drive on any pixel.
static constexpr bool balanced(std::initializer_list<const uint8_t *> waveforms) {
  for (int t = 0; t < 5; t++) {
    int net = 0;
    for (const uint8_t *waveform : waveforms)
      net += net_drive(waveform, t);
    if (net != 0)
      return false;
  }
  return true;
}
static_assert(vcom_lasts(PARTIAL.bytes) && vcom_lasts(FOUR_GREY.bytes) && vcom_lasts(EVEN_GREY.bytes) &&
                  vcom_lasts(BLACK_WHITE.bytes) && vcom_lasts(HALF_TO_BLACK.bytes) &&
                  vcom_lasts(HALF_TO_WHITE.bytes),
              "VCOM's table must run as long as every pixel's");
static_assert(balanced({PARTIAL.bytes}), "the partial waveform must leave no net drive on a pixel");
static_assert(balanced({BLACK_WHITE.bytes}), "the black and white waveform must leave no net drive on a pixel");
static_assert(balanced({FOUR_GREY.bytes}), "the grey waveform must leave no net drive on a pixel");
static_assert(balanced({EVEN_GREY.bytes}), "the even grey waveform must leave no net drive on a pixel");
static_assert(balanced({HALF_TO_BLACK.bytes, HALF_TO_WHITE.bytes}),
              "the half steps must cancel");

// A white pixel out of balance got there by a fast partial's push towards white (WB), a black one
// by its push towards black (BW); cancelling and settling must undo exactly that, and touch
// nothing else.
static constexpr bool cancels(const uint8_t *waveform) {
  return net_drive(waveform, TABLE_WW) + net_drive(ONE_WAY.bytes, TABLE_WB) == 0 &&
         net_drive(waveform, TABLE_BW) + net_drive(ONE_WAY.bytes, TABLE_BW) == 0 &&
         net_drive(waveform, TABLE_WB) == 0 && net_drive(waveform, TABLE_BB) == 0 && net_drive(waveform, 0) == 0;
}
static_assert(net_drive(ONE_WAY.bytes, TABLE_BW) == FAST_FRAMES && net_drive(ONE_WAY.bytes, TABLE_WB) == -FAST_FRAMES &&
                  net_drive(ONE_WAY.bytes, TABLE_WW) == 0 && net_drive(ONE_WAY.bytes, TABLE_BB) == 0,
              "a fast partial pushes only the pixels that change, one push each");
static_assert(cancels(CORRECTION.bytes), "cancelling must undo a fast partial's push exactly");
static_assert(cancels(SETTLE.bytes), "settling must undo a fast partial's push exactly");
static_assert(vcom_lasts(ONE_WAY.bytes) && vcom_lasts(CORRECTION.bytes) && vcom_lasts(SETTLE.bytes),
              "VCOM's table must run as long as every pixel's");

// Packs a group from the format kept here, [repeat, A, B, C, D, AB repeat, CD repeat] with each
// phase's level in its top two bits, into the controller's: [repeat, the four levels, A, B, AB
// repeat, C, D, CD repeat].
static void pack_group(const uint8_t *kept, uint8_t *sent) {
  sent[0] = kept[0];
  sent[1] = (kept[1] & 0xC0) | (kept[2] & 0xC0) >> 2 | (kept[3] & 0xC0) >> 4 | (kept[4] & 0xC0) >> 6;
  sent[2] = kept[1] & 0x3F;
  sent[3] = kept[2] & 0x3F;
  sent[4] = kept[5];
  sent[5] = kept[3] & 0x3F;
  sent[6] = kept[4] & 0x3F;
  sent[7] = kept[6];
}

// A controller already set up needs no reset or initialisation: every refresh loads its own
// waveform and frame rate, and every plane it reads is written for it.
bool CrowPanel213V1_2::reset() {
  if (this->ready_)
    return true;
  this->swapped_ = false;
  if (!EPaperBase::reset())
    return false;  // reset is held low; the base calls back after reset_duration_
  this->next_delay_ = 10;  // give the controller time to come out of reset before BUSY is read
  return true;
}

bool CrowPanel213V1_2::initialise(bool partial) {
  if (!this->is_idle_())
    return false;
  if (!this->ready_) {
    this->send_init_();
    this->ready_ = true;
    this->supplies_on_ = false;
  }
  return true;
}

// Elecrow's settings for this panel: waveforms from the registers in black and white mode, the
// supplies and booster, the internal temperature sensor and a 128x250 RAM. The border is left
// floating (0x50's top bits), so no refresh drives it, and a NEW bit of 1 is white. The gates scan
// the other way from Elecrow's (0x00's UD bit), which leaves rows and columns turning the same way
// as ESPHome's: as Elecrow had it, the glass showed every picture mirrored.
//
// VCOM (0x82) is at its null, -1.1 V, where a frame at 0 V leaves a pixel as it is: scans and
// ticks hold every pixel they do not push at 0 V. Over seven grey bands, 1600 such frames at 100 Hz
// left black's reflectance against white's as it was (0.122) and moved the greys by 0.02 at most;
// Elecrow's -0.8 V took black from 0.120 to 0.127, -0.3 V to 0.150, and -1.9 V darkened white
// until the greys read up to 0.16 lighter.
void CrowPanel213V1_2::send_init_() {
  this->cmd_data(0x00, {0xFF, 0x8A});
  this->cmd_data(0x01, {0x03, 0x00, 0x3F, 0x3F, 0x03});
  this->cmd_data(0x03, {0x00});
  this->cmd_data(0x06, {0x27, 0x27, 0x2F});
  this->cmd_data(0x60, {0x22});
  this->cmd_data(0x82, {0x0A});
  this->cmd_data(0xE3, {0x88});
  this->cmd_data(0x41, {0x00});
  this->cmd_data(0x61, {0x80, 0x00, 0xFA});
  this->cmd_data(0x65, {0x00, 0x00, 0x00});
  this->cmd_data(0x50, {0xD7});
}

// A partial pass sends only NEW: OLD already holds the glass's reading. A scan sends both planes
// as its masks, which hold everywhere outside its window, and leaves them there until
// restore_reading_ writes the reading back.
void CrowPanel213V1_2::start_pass_(Pass pass) {
  this->plane_ = (pass == Pass::FAST || pass == Pass::PARTIAL) ? 1 : 0;
  if (is_scan(pass))
    this->stale_ = this->whole_window_();
}

// Sends planes plane_ to 1, OLD then NEW, a 10 ms slice at a time, ROWS_A_WRITE rows to a write.
// Returns true once the last is out.
bool HOT CrowPanel213V1_2::send_planes_(const Source &old_source, const Source &new_source) {
  const uint32_t start = millis();
  uint8_t data[ROWS_A_WRITE * PLANE_ROW];
  while (this->plane_ != 2) {
    const bool new_plane = this->plane_ == 1;
    if (!this->sending_) {
      this->command(new_plane ? 0x13 : 0x10);
      this->row_ = 0;
      this->sending_ = true;
    }
    const Source &source = new_plane ? new_source : old_source;
    this->start_data_();
    while (this->row_ != HEIGHT) {
      const size_t rows = std::min<size_t>(ROWS_A_WRITE, HEIGHT - this->row_);
      for (size_t r = 0; r != rows; r++)
        this->plane_bytes_(source, this->row_ + r, 0, PLANE_ROW, data + r * PLANE_ROW);
      this->write_array(data, rows * PLANE_ROW);
      this->row_ += rows;
      if (this->row_ != HEIGHT && millis() - start > epaper_spi::MAX_TRANSFER_TIME) {
        this->disable();
        return false;
      }
    }
    this->disable();
    this->sending_ = false;
    this->plane_++;
  }
  this->plane_ = 0;
  return true;
}

// A scan's planes: its masks, whole. The panel is small enough that sending all of it costs less
// than tracking which rows changed.
bool HOT CrowPanel213V1_2::send_own_planes_(Pass pass) {
  return this->send_planes_(Source{nullptr, this->masks_}, Source{nullptr, this->masks_ + BIT_PLANE});
}

// The glass's reading back into both planes after scans left their masks there.
void CrowPanel213V1_2::restore_reading_() {
  if (is_empty(this->stale_) || this->glass_ == nullptr)
    return;
  this->wait_idle_(500);
  this->plane_ = 0;
  while (!this->send_planes_(Source{nullptr, this->glass_}, Source{nullptr, this->glass_})) {
  }
  this->stale_ = EMPTY_WINDOW;
}

const CrowPanel213V1_2::GlideTuning *CrowPanel213V1_2::glide_tuning_() const { return &GLIDES; }

// The 5.79" panel's maker's curve: how long its full refresh ran at each temperature (°C, s), read
// from its OTP with the temperature faked. Linear between the points, flat beyond them.
static constexpr float CURVE[][2] = {{10, 4.5f}, {16.5f, 3.28f}, {26, 2.27f}, {35, 1.66f}};
static constexpr int CURVE_POINTS = sizeof CURVE / sizeof CURVE[0];

static constexpr float refresh_seconds(float celsius) {
  if (celsius <= CURVE[0][0])
    return CURVE[0][1];
  for (int i = 1; i < CURVE_POINTS; i++) {
    if (celsius <= CURVE[i][0]) {
      const float along = (celsius - CURVE[i - 1][0]) / (CURVE[i][0] - CURVE[i - 1][0]);
      return CURVE[i - 1][1] + along * (CURVE[i][1] - CURVE[i - 1][1]);
    }
  }
  return CURVE[CURVE_POINTS - 1][1];
}

// The controller's nearest frame rate to hz, as its 0x30 code, and back.
static uint8_t frame_rate_code(float hz) {
  if (hz <= 122.5f)
    return std::clamp<long>(std::lround(hz / 5) - 1, 0, 0x17);
  return std::min<long>(0x17 + std::lround((hz - 120) / 10), 0x1F);
}
static float frame_rate_hz(uint8_t code) { return code <= 0x17 ? 5.0f * (code + 1) : 120 + 10.0f * (code - 0x17); }

// Particles move faster in the warm and slower in the cold, so the self-balanced waveforms run at a
// frame rate for the temperature, which stretches or shrinks every frame alike and leaves their
// balance as it is. As on the 4.2", the rate follows the 5.79" panel's maker's curve, scaled to
// 50 Hz at 11 °C: about 65 Hz at 16 °C, 75 at 20, 95 at 26 and 130 from 35. The temperature is the
// one given, or else the panel's own; without either, 50 Hz.
void CrowPanel213V1_2::set_frame_rates_() {
  float celsius = this->panel_celsius_;
#ifdef USE_SENSOR
  if (this->temperature_ != nullptr && !std::isnan(this->temperature_->state))
    celsius = this->temperature_->state;
#endif
  const float hz = std::isnan(celsius) ? TUNED_HZ
                                       : TUNED_HZ * refresh_seconds(TUNED_CELSIUS) / refresh_seconds(celsius);
  this->frame_rate_ = frame_rate_code(hz);
  const float speed = frame_rate_hz(this->frame_rate_) / TUNED_HZ;
  // The half steps keep their length against the middle pass's frames: at its rate, faster, or
  // past MAX_HALF_HZ at it with fewer frames. Both are built from the same lengths, so they cancel.
  const float half_hz = TUNED_HALF_HZ * speed;
  const float scale = half_hz > MAX_HALF_HZ ? MAX_HALF_HZ / half_hz : 1;
  this->half_rate_ = frame_rate_code(half_hz * scale);
  uint8_t lengths[4];
  for (int i = 0; i < 4; i++)
    lengths[i] = std::max<long>(1, std::lround(HALF_LENGTHS[i] * scale));
  lengths[0] = std::min({lengths[0], lengths[1], lengths[2]});
  memcpy(this->half_to_black_, HalfStepWaveform(false, lengths[0], lengths[1], lengths[2], lengths[3]).bytes, WAVEFORM);
  memcpy(this->half_to_white_, HalfStepWaveform(true, lengths[0], lengths[1], lengths[2], lengths[3]).bytes, WAVEFORM);
  ESP_LOGV(TAG, "%.0f Hz for %.0f °C; half steps %u, %u, %u, trim %u at %.0f Hz", frame_rate_hz(this->frame_rate_),
           celsius, lengths[0], lengths[1], lengths[2], lengths[3], frame_rate_hz(this->half_rate_));
}

// The ink's speed against 18 °C, where the glides were tuned, along the same curve as the frame
// rates.
float CrowPanel213V1_2::speed_() const {
  float celsius = this->panel_celsius_;
#ifdef USE_SENSOR
  if (this->temperature_ != nullptr && !std::isnan(this->temperature_->state))
    celsius = this->temperature_->state;
#endif
  return std::isnan(celsius) ? 1 : refresh_seconds(GLIDE_CELSIUS) / refresh_seconds(celsius);
}

// A second device on the bus for reading: the board wires the panel's data line to the bus's MOSI
// pin alone, so reads turn that pin around (3-wire, half duplex). Only on a hardware bus.
void CrowPanel213V1_2::add_reader_() {
  const auto host = this->parent_->get_interface();
  if (host != SPI2_HOST && host != SPI3_HOST)
    return;
  spi_device_interface_config_t config = {};
  config.mode = 0;
  config.clock_speed_hz = 1000000;
  config.spics_io_num = -1;
  config.flags = SPI_DEVICE_3WIRE | SPI_DEVICE_HALFDUPLEX;
  config.queue_size = 1;
  if (spi_bus_add_device(host, &config, &this->reader_) != ESP_OK)
    this->reader_ = nullptr;
}

// The temperature the controller sensed at its last power on (0x40), in whole degrees.
void CrowPanel213V1_2::read_panel_temperature_() {
  if (this->reader_ == nullptr || this->cs_ == nullptr)
    return;
  spi_transaction_t command = {};
  command.flags = SPI_TRANS_USE_TXDATA;
  command.length = 8;
  command.tx_data[0] = 0x40;
  spi_transaction_t reply = {};
  reply.flags = SPI_TRANS_USE_RXDATA;
  reply.rxlength = 16;
  if (spi_device_acquire_bus(this->reader_, portMAX_DELAY) != ESP_OK)
    return;
  this->dc_pin_->digital_write(false);
  this->cs_->digital_write(false);
  esp_err_t err = spi_device_polling_transmit(this->reader_, &command);
  this->dc_pin_->digital_write(true);
  if (err == ESP_OK)
    err = spi_device_polling_transmit(this->reader_, &reply);
  this->cs_->digital_write(true);
  spi_device_release_bus(this->reader_);
  const int celsius = static_cast<int8_t>(reply.rx_data[0]);
  // Before a power on it reads far out of range; anything far outside the sensor's span is a
  // misread.
  if (err != ESP_OK || celsius < -30 || celsius > 60) {
    ESP_LOGW(TAG, "Could not read the panel's temperature");
    return;
  }
  this->panel_celsius_ = celsius;
  ESP_LOGD(TAG, "Panel at %d °C", celsius);
}

void CrowPanel213V1_2::power_on() {
  if (this->unchanged_ || this->supplies_on_)
    return;
  this->switch_supplies_on_();
  this->read_temperature_ = true;
}

void CrowPanel213V1_2::refresh_screen(bool partial) {
  if (this->unchanged_) {
    ESP_LOGV(TAG, "Nothing changed; no refresh");
    return;
  }
  // The controller senses the temperature as the supplies come on, so the update's frame rate is
  // settled here, once they are up.
  if (this->read_temperature_) {
    this->read_temperature_ = false;
    this->read_panel_temperature_();
  }
  if (this->pass_index_ == 0)
    this->set_frame_rates_();
  const Pass pass = this->passes_[this->pass_index_];
  switch (pass) {
    // A fast partial's push may be cancelled hours later at another temperature, so the push, its
    // cancelling and its settling always run at 50 Hz: a frame's drive has to match exactly.
    case Pass::FAST:
      this->load_waveform_(ONE_WAY.bytes, FRAMES_50_HZ);
      break;
    case Pass::CORRECT:
      this->load_waveform_(CORRECTION.bytes, FRAMES_50_HZ);
      break;
    // These balance on their own, or, the half steps, within one update.
    case Pass::PARTIAL:
      this->load_waveform_(PARTIAL.bytes, this->frame_rate_);
      break;
    case Pass::BLACK_WHITE:
      this->load_waveform_(BLACK_WHITE.bytes, this->frame_rate_);
      break;
    case Pass::GREY:
      this->load_waveform_(FOUR_GREY.bytes, this->frame_rate_);
      break;
    case Pass::HALF_TO_BLACK:
      this->load_waveform_(this->half_to_black_, this->half_rate_);
      break;
    case Pass::EVEN_GREY:
      this->load_waveform_(EVEN_GREY.bytes, this->frame_rate_);
      break;
    case Pass::HALF_TO_WHITE:
      this->load_waveform_(this->half_to_white_, this->half_rate_);
      break;
    // A glide's scans and their cancelling, always at 170 Hz, so a frame's drive matches whenever
    // it is cancelled.
    case Pass::DOSE:
    case Pass::UNDOSE:
      this->load_waveform_(scan_waveform(this->scan_frames_[this->pass_index_]).bytes, FRAMES_170_HZ);
      this->start_refresh_();
      this->next_delay_ = 2;
      this->prerender_();
      return;
    default:
      // Turbo is not offered here, so its reset is never planned.
      ESP_LOGE(TAG, "No waveform for this pass");
      this->load_waveform_(PARTIAL.bytes, this->frame_rate_);
      break;
  }
  this->start_refresh_();
  this->next_delay_ = 2;  // BUSY falls a moment after the command
}

void CrowPanel213V1_2::start_refresh_() {
  this->command(0x12);
  this->swapped_ = !this->swapped_;
}

// Loads a waveform's tables, repacked, and its frame rate. The registers in the controller's
// order: VCOM, WW, black to white (WB here), white to black (BW here), BB, the middle two the other
// way round when the banks are; each takes seven groups, and the seventh, sent empty, runs nothing.
void CrowPanel213V1_2::load_waveform_(const uint8_t *waveform, uint8_t frame_rate) {
  static constexpr uint8_t ORDER[2][5] = {{0, TABLE_WW, TABLE_WB, TABLE_BW, TABLE_BB},
                                          {0, TABLE_WW, TABLE_BW, TABLE_WB, TABLE_BB}};
  uint8_t table[7 * 8];
  for (int r = 0; r < 5; r++) {
    memset(table, 0, sizeof table);
    for (int g = 0; g < 6; g++)
      pack_group(waveform + ORDER[this->swapped_][r] * TABLE + g * 7, table + g * 8);
    this->cmd_data(0x20 + r, table, sizeof table);
  }
  this->cmd_data(0x30, {frame_rate});
}

// The base would sleep the controller after every update. Here the supplies stay on until
// ACTIVE_MS passes without another update, so the next one skips switching them on, but no longer
// than MAX_ACTIVE_MS at a stretch. The controller itself stays in standby, keeping its RAM.
void CrowPanel213V1_2::deep_sleep() {
  if (this->continue_live_())
    return;  // ticking on, the supplies with it
  if (this->supplies_on_ && millis() - this->supplies_since_ >= MAX_ACTIVE_MS) {
    this->switch_supplies_off_();
    return;
  }
  this->set_timeout("idle", ACTIVE_MS, [this]() { this->wind_down_(); });
  if (this->live_ && (this->update_waiting_ || !is_empty(this->moving_))) {
    this->update_waiting_ = false;
    this->set_timeout("tick", 0, [this]() { this->update(); });
  } else {
    this->fast_loop_.stop();
  }
}

void CrowPanel213V1_2::wind_down_() {
  if (this->state_ != epaper_spi::EPaperState::IDLE || this->copying_)
    return;
  this->switch_supplies_off_();
}

// Before a deep sleep the supplies go off, after any refresh still running; the controller stays
// in standby, keeping its RAM.
void CrowPanel213V1_2::prepare_for_sleep_(bool settled) {
  if (this->supplies_on_) {
    this->wait_idle_(3000);
    this->switch_supplies_off_();
    this->wait_idle_(500);
  }
}

void CrowPanel213V1_2::reset_controllers_() {
  this->cancel_timeout("idle");
  this->pulse_reset_();
  // Now and then, after the ESP was reflashed, the controller has held BUSY low through every
  // hardware reset; only switching its power off clears that, so a controller still busy gets that.
  if (!this->is_idle_() && this->power_pin_ != nullptr) {
    ESP_LOGW(TAG, "The panel stayed busy after a reset; switching its power off for 2 s");
    this->cut_power_(2000);
    this->pulse_reset_();
    if (!this->is_idle_())
      ESP_LOGE(TAG, "The panel is still busy; check its cable");
  }
  this->ready_ = false;
  this->swapped_ = false;
  this->supplies_on_ = false;
}

void CrowPanel213V1_2::pulse_reset_() {
  if (this->reset_pin_ != nullptr) {
    this->reset_pin_->digital_write(false);
    delay(10);
    this->reset_pin_->digital_write(true);
    delay(10);
  }
  this->wait_idle_(100);
}

// Switches the panel's power off for ms. The switch cuts the panel's ground, so a line to it held
// low hands it a ground back through its inputs' protection diodes and keeps it running: with every
// line low, 30 s off left a stuck controller as it was, and with every line floating, 2 s cleared
// it. So for the cut they all float, the SPI bus's taken from the peripheral, and after it they
// come back, the bus's to the peripheral, with reset high as at a cold start.
void CrowPanel213V1_2::cut_power_(uint32_t ms) {
  const uint32_t clock_mux = REG_READ(GPIO_PIN_MUX_REG[PANEL_CLOCK]);
  const uint32_t data_mux = REG_READ(GPIO_PIN_MUX_REG[PANEL_DATA]);
  for (const gpio_num_t pin : {PANEL_CLOCK, PANEL_DATA}) {
    esp_rom_gpio_pad_select_gpio(pin);
    gpio_set_direction(pin, GPIO_MODE_INPUT);
  }
  GPIOPin *const lines[] = {this->reset_pin_, this->cs_, this->dc_pin_};
  for (GPIOPin *pin : lines) {
    if (pin != nullptr)
      pin->pin_mode(gpio::FLAG_INPUT);
  }
  this->power_pin_->digital_write(false);
  delay(ms);
  REG_WRITE(GPIO_PIN_MUX_REG[PANEL_CLOCK], clock_mux);
  REG_WRITE(GPIO_PIN_MUX_REG[PANEL_DATA], data_mux);
  for (GPIOPin *pin : lines) {
    if (pin != nullptr) {
      pin->pin_mode(gpio::FLAG_OUTPUT);
      pin->digital_write(true);
    }
  }
  this->power_pin_->digital_write(true);
  delay(50);
}

// Settling, waiting on BUSY, for a deep sleep that cannot wait for an update: only the pixels a
// fast partial left a push out blink, and land where they were.
void CrowPanel213V1_2::settle_now_() {
  if (!this->ready_) {
    this->reset_controllers_();
    this->send_init_();
    this->ready_ = true;
  }
  this->wait_idle_(3000);
  this->plane_ = 0;
  while (!this->send_planes_(Source{nullptr, this->unsettled_}, Source{nullptr, this->glass_})) {
  }
  this->load_waveform_(SETTLE.bytes, FRAMES_50_HZ);
  if (!this->supplies_on_) {
    this->switch_supplies_on_();
    this->wait_idle_(500);
  }
  this->start_refresh_();
  this->wait_idle_(3000);
  while (!this->send_planes_(Source{nullptr, this->glass_}, Source{nullptr, this->glass_})) {
  }
  memset(this->unsettled_, 0, BIT_PLANE);
  this->unsettled_count_ = 0;
}

void CrowPanel213V1_2::switch_supplies_on_() {
  ESP_LOGV(TAG, "Supplies on");
  this->command(0x04);
  this->next_delay_ = 2;
  this->supplies_on_ = true;
  this->supplies_since_ = millis();
}

// Switches the ±15 V supplies off, without waiting: the next command waits for BUSY anyway.
void CrowPanel213V1_2::switch_supplies_off_() {
  if (!this->supplies_on_)
    return;
  ESP_LOGV(TAG, "Supplies off after %u s", (unsigned) ((millis() - this->supplies_since_) / 1000));
  this->command(0x02);
  this->supplies_on_ = false;
}

}  // namespace esphome::crowpanel_213_v1_2
