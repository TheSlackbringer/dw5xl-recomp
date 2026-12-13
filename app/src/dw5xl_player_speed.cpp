// Player-only speed changes: a faster C1 (charge attack 1) and a faster run, for the characters the players control.
// Enemies and allies keep the game's speeds. Settings: PC SETTINGS -> GAMEPLAY, saved in dw5xl.ini:
//   player_c1_speed  = 1.25   C1's animation speed, so its hits come out sooner too (1.00 = the game's)
//   player_run_speed = 1.20   running speed (1.00 = the game's)
//
// How the game does it (US addresses; PAL ones below):
//   - Characters are 0x2B0-byte records; the table of the running mode is at [gp-0x7DE8] and FUN_001A9910 returns
//     record N. Players: a 0x28-byte entry each at 0x4F3440 (+0 record index, +5 active); two players when
//     [gp-0x76B4] & 0x100. (Published cheat codes for SLUS-21299 put player 1 at 0x4B9250 and player 2 at
//     0x4B9500: records 0 and 1 of the battle table.)
//   - FUN_00197110 (move id a0, record a1, start frame f12) starts a move: +0x50 move id, +0x80 the move's entry
//     (first word: flags; 0x400/0x40 airborne), +0x5C frame step taken from +0x60, which is reset to 1.0.
//     FUN_00192560 adds +0x5C to the frame at +0x54 every frame; at the end it starts +0x52 (a move queued by a
//     button) or, when that is 0x1FF, the move's own follow-on (entry +8).
//   - Commands from the pad (or the AI) are at +0x2A0: a press sets bit (button word >> 12); the default buttons
//     (0x330C80) give Triangle 0x2000, so a charge press is bit 0x2 whatever button the player assigned.
//   - Command moves (the character's attacks) have ids from 150; lower ids are the shared states (stand, run,
//     jump, guard, hit ...). So C1 = a command move started by a charge press from a grounded, non-attack state.
//     Its follow-on parts (started at the end of the animation with nothing queued) keep the speed.
//   - FUN_001889E0 moves a grounded character: running moves (entry flag 0x80) go speed * heading per frame, the
//     speed read from +0x278 (+0x27C in the other case), or 20.0 while Speed Up is active (+0x1F0 & 0x20000).
//     The override raises +0x278/+0x27C for that call only, so nothing else ever sees the changed value.
//
// PS2X_PLAYER_SPEED_TRACE=1 logs each move a player starts (DW5XL-DEBUG), to check which move C1 is.
#include "dw5xl_player_speed.h"
#include "dw5xl_region.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_settings.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
using dw5xl::region::Addr;
// PAL addresses; dw5xl_region.h gives the running release's (US in the comments).
constexpr Addr kStartMove{0x00197860u};       // US 0x197110
constexpr Addr kAdvance{0x001945A0u};         // US 0x192560: per-frame animation step and follow-on
constexpr Addr kMove{0x0018AC60u};            // US 0x1889E0: grounded movement
constexpr Addr kRecordTable{0x0035AB88u};     // gp-0x7DE8: the character records of the running mode
constexpr Addr kModeFlags{0x0035B2BCu};       // gp-0x76B4: 0x100 = two players
constexpr Addr kPlayers{0x004F4D40u};         // US 0x4F3440: 0x28 per player

constexpr uint32_t kRecordSize = 0x2B0u, kPlayerSize = 0x28u;
constexpr int kFirstCommandMove = 150, kNothingQueued = 0x1FF;
constexpr uint32_t kAirborne = 0x440u, kChargePress = 0x2u, kSpeedUp = 0x20000u;

PS2Runtime::RecompiledFunction originalStartMove, originalAdvance, originalMove;
std::atomic<float> g_c1{1.25f}, g_run{1.20f};       // set by PC SETTINGS on the window thread
bool g_trace = false;
// The record whose animation FUN_00192560 is advancing, and what was queued: its own follow-on when nothing was.
uint32_t g_advancing = 0;
int g_queued = kNothingQueued;
uint32_t g_inC1[2] = {0, 0};                  // per player: the record playing a sped-up C1, 0 if none

uint32_t word(const uint8_t *ram, uint32_t a) { uint32_t v; std::memcpy(&v, ram + (a & 0x1FFFFFFu), 4); return v; }
int16_t half(const uint8_t *ram, uint32_t a) { int16_t v; std::memcpy(&v, ram + (a & 0x1FFFFFFu), 2); return v; }
float real(const uint8_t *ram, uint32_t a) { float v; std::memcpy(&v, ram + (a & 0x1FFFFFFu), 4); return v; }
void setReal(uint8_t *ram, uint32_t a, float v) { std::memcpy(ram + (a & 0x1FFFFFFu), &v, 4); }

// The player (0/1) who controls a record, -1 for everyone else.
int playerOf(const uint8_t *ram, uint32_t record)
{
    const uint32_t table = word(ram, kRecordTable);
    if (record < table || (record - table) % kRecordSize != 0) return -1;
    const uint32_t index = (record - table) / kRecordSize;
    const int players = (word(ram, kModeFlags) & 0x100u) ? 2 : 1;
    for (int p = 0; p < players; ++p) {
        const uint8_t *entry = ram + ((uint32_t(kPlayers) + uint32_t(p) * kPlayerSize) & 0x1FFFFFFu);
        if (entry[5] != 0 && entry[0] == index) return p;
    }
    return -1;
}

void startMove(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const int id = int(getRegU32(ctx, 4));
    const uint32_t record = getRegU32(ctx, 5);
    const int player = record ? playerOf(ram, record) : -1;
    const int before = player >= 0 ? half(ram, record + 0x50u) : 0;
    const uint32_t beforeFlags = player >= 0 && word(ram, record + 0x80u) ? word(ram, word(ram, record + 0x80u)) : 0u;
    const bool followOn = g_advancing == record && g_queued == kNothingQueued;
    originalStartMove(ram, ctx, runtime);
    if (player < 0) return;
    const uint32_t commands = word(ram, record + 0x2A0u);
    bool c1 = false;
    if (id >= kFirstCommandMove) {
        if (followOn && g_inC1[player] == record) c1 = true;            // the rest of the same C1
        else c1 = before < kFirstCommandMove && !(beforeFlags & kAirborne) && (commands & kChargePress);
    }
    g_inC1[player] = c1 ? record : 0u;
    const float c1Speed = g_c1.load(std::memory_order_relaxed);
    if (c1 && c1Speed != 1.0f) setReal(ram, record + 0x5Cu, real(ram, record + 0x5Cu) * c1Speed);
    if (g_trace)
        std::fprintf(stderr, "[player-speed] P%d move %d -> %d%s commands=%08X step=%.3f%s\n", player + 1, before, id,
                     followOn ? " (follow-on)" : "", commands, real(ram, record + 0x5Cu), c1 ? " C1" : "");
}

void advance(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t record = getRegU32(ctx, 4);
    const uint32_t outerRecord = g_advancing;
    const int outerQueued = g_queued;
    g_advancing = record;
    g_queued = half(ram, record + 0x52u);
    originalAdvance(ram, ctx, runtime);
    g_advancing = outerRecord;
    g_queued = outerQueued;
}

void move(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t record = getRegU32(ctx, 4);
    const float runSpeed = g_run.load(std::memory_order_relaxed);
    if (runSpeed == 1.0f || playerOf(ram, record) < 0 || (word(ram, record + 0x1F0u) & kSpeedUp)) {
        originalMove(ram, ctx, runtime);
        return;
    }
    const float run = real(ram, record + 0x278u), other = real(ram, record + 0x27Cu);
    setReal(ram, record + 0x278u, run * runSpeed);
    setReal(ram, record + 0x27Cu, other * runSpeed);
    originalMove(ram, ctx, runtime);
    setReal(ram, record + 0x278u, run);                                   // the game never sees the raised value
    setReal(ram, record + 0x27Cu, other);
}

float setting(const char *key, float fallback, float lo, float hi)
{
    std::string text;
    if (!ps2x::settings::loadText(key, text)) return fallback;
    char *end = nullptr;
    const float v = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(v)) return fallback;
    return v < lo ? lo : v > hi ? hi : v;
}

void install(PS2Runtime &runtime)
{
    // The first words of each function (no addresses in them: the same in both releases).
    const struct { uint32_t pal, word; } expected[] = {
        {kStartMove.pal, 0x27BDFF20u}, {kStartMove.pal + 4, 0xFFBF0030u}, {kStartMove.pal + 8, 0x7FB10020u},
        {kAdvance.pal, 0x27BDFFC0u},   {kAdvance.pal + 4, 0xFFBF0030u},   {kAdvance.pal + 8, 0x44800800u},
        {kMove.pal, 0x27BDFE10u},      {kMove.pal + 4, 0xFFBF0030u},      {kMove.pal + 8, 0x7FB10020u}};
    for (const auto &e : expected)
        if (!dw5xl::region::expect(runtime, e.pal, e.word)) {
            std::fprintf(stderr, "[player-speed] declined: unexpected code at 0x%X\n", dw5xl::region::at(e.pal));
            return;
        }
    if (!runtime.hasFunction(kStartMove) || !runtime.hasFunction(kAdvance) || !runtime.hasFunction(kMove)) {
        std::fprintf(stderr, "[player-speed] declined: functions not found\n");
        return;
    }
    g_c1 = setting("player_c1_speed", 1.25f, 0.5f, 3.0f);
    g_run = setting("player_run_speed", 1.20f, 0.5f, 3.0f);
    g_trace = [] { const char *v = std::getenv("PS2X_PLAYER_SPEED_TRACE"); return v && *v && *v != '0'; }();
    originalStartMove = runtime.lookupFunction(kStartMove);
    originalAdvance = runtime.lookupFunction(kAdvance);
    originalMove = runtime.lookupFunction(kMove);
    runtime.replaceFunction(kStartMove, &startMove);
    runtime.replaceFunction(kAdvance, &advance);
    runtime.replaceFunction(kMove, &move);
    std::fprintf(stderr, "[player-speed] installed: C1 x%.2f, run x%.2f (players only)\n", double(g_c1.load()), double(g_run.load()));
}
float clampSpeed(float v) { return !std::isfinite(v) ? 1.0f : v < 0.5f ? 0.5f : v > 3.0f ? 3.0f : v; }
void save(const char *key, float v)
{
    char text[16];
    std::snprintf(text, sizeof(text), "%.2f", double(v));
    ps2x::settings::saveText(key, text);
}
} // namespace

namespace dw5xl::playerspeed {
float c1() { return g_c1.load(std::memory_order_relaxed); }
float run() { return g_run.load(std::memory_order_relaxed); }
void setC1(float speed)
{
    speed = clampSpeed(speed);
    if (speed == g_c1.exchange(speed)) return;
    save("player_c1_speed", speed);
}
void setRun(float speed)
{
    speed = clampSpeed(speed);
    if (speed == g_run.exchange(speed)) return;
    save("player_run_speed", speed);
}
}

PS2_REGISTER_GAME_OVERRIDE("DW5XL player speed", "SLES_538.60", 0u, 0u, &install)
PS2_REGISTER_GAME_OVERRIDE("DW5XL player speed", "SLUS_212.99", 0u, 0u, &install)
