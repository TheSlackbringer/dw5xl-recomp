// dw5xl_player_speed.cpp against stand-ins for the game's functions (PAL addresses; the region helper converts
// nothing until a program is loaded). The stand-ins do what the override relies on:
//   start move (id, record): +0x50 id, +0x80 the move's entry, +0x5C step = +0x60, +0x60 = 1.0
//   advance (record): starts +0x52, or the entry's follow-on when +0x52 is 0x1FF, through the (replaced) start move
//   move (record): x += speed at +0x278
#include "game_overrides.h"
#include "ps2_runtime.h"
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x18A000;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x198000;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = (0x198000 - 0x18A000) / 4;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[(0x198000 - 0x18A000) / 4] = {};

namespace {
constexpr uint32_t kStartMove = 0x197860, kAdvance = 0x1945A0, kMove = 0x18AC60;
constexpr uint32_t kRecordTable = 0x35AB88, kModeFlags = 0x35B2BC, kPlayers = 0x4F4D40;
constexpr uint32_t kRecords = 0x4BAB50, kRecordSize = 0x2B0;
constexpr uint32_t kEntries = 0x200000;   // fake move entries: 16 bytes per id, +0 flags, +8 follow-on id
unsigned checks = 0, failures = 0;
void check(bool good, const std::string &text)
{
    ++checks;
    if (!good) { ++failures; std::cerr << "FAIL " << text << '\n'; }
}
void put(uint8_t *ram, uint32_t a, uint32_t v) { std::memcpy(ram + a, &v, 4); }
void putHalf(uint8_t *ram, uint32_t a, int16_t v) { std::memcpy(ram + a, &v, 2); }
void putFloat(uint8_t *ram, uint32_t a, float v) { std::memcpy(ram + a, &v, 4); }
uint32_t word(const uint8_t *ram, uint32_t a) { uint32_t v; std::memcpy(&v, ram + a, 4); return v; }
int16_t half(const uint8_t *ram, uint32_t a) { int16_t v; std::memcpy(&v, ram + a, 2); return v; }
float real(const uint8_t *ram, uint32_t a) { float v; std::memcpy(&v, ram + a, 4); return v; }
void set(R5900Context &c, unsigned r, uint32_t v) { c.r[r] = _mm_cvtsi32_si128(int(v)); }
uint32_t reg(const R5900Context &c, unsigned r) { return uint32_t(_mm_cvtsi128_si32(c.r[r])); }
void table(uint32_t a, PS2Runtime::RecompiledFunction f) { g_ps2RecompiledFunctionTable[(a - 0x18A000) / 4] = f; }
uint32_t record(int i) { return kRecords + uint32_t(i) * kRecordSize; }

void fakeStartMove(uint8_t *ram, R5900Context *c, PS2Runtime *)
{
    const uint32_t id = reg(*c, 4), r = reg(*c, 5);
    putHalf(ram, r + 0x50, int16_t(id));
    put(ram, r + 0x80, kEntries + id * 16);
    putFloat(ram, r + 0x5C, real(ram, r + 0x60));
    putFloat(ram, r + 0x60, 1.0f);
    putHalf(ram, r + 0x52, 0x1FF);
    set(*c, 4, 0xDEAD);                       // clobbered like the real code would
    set(*c, 5, 0xBEEF);
}
void fakeAdvance(uint8_t *ram, R5900Context *c, PS2Runtime *rt)
{
    const uint32_t r = reg(*c, 4);
    const int16_t queued = half(ram, r + 0x52);
    const uint32_t next = queued != 0x1FF ? uint32_t(queued) : ram[word(ram, r + 0x80) + 8];
    R5900Context inner{};
    set(inner, 4, next);
    set(inner, 5, r);
    rt->lookupFunction(kStartMove)(ram, &inner, rt);
}
void fakeMove(uint8_t *ram, R5900Context *c, PS2Runtime *)
{
    const uint32_t r = reg(*c, 4);
    putFloat(ram, r + 0xA0, real(ram, r + 0xA0) + real(ram, r + 0x278));
}

struct Env
{
    PS2Runtime runtime;
    uint8_t *ram;
    Env(bool twoPlayers)
    {
        if (!runtime.memory().initialize()) throw std::runtime_error("memory initialization");
        ram = runtime.memory().getRDRAM();
        table(kStartMove, fakeStartMove);
        table(kAdvance, fakeAdvance);
        table(kMove, fakeMove);
        // the first words the override checks
        for (auto [a, w] : {std::pair{kStartMove, 0x27BDFF20u}, {kStartMove + 4, 0xFFBF0030u}, {kStartMove + 8, 0x7FB10020u},
                            {kAdvance, 0x27BDFFC0u}, {kAdvance + 4, 0xFFBF0030u}, {kAdvance + 8, 0x44800800u},
                            {kMove, 0x27BDFE10u}, {kMove + 4, 0xFFBF0030u}, {kMove + 8, 0x7FB10020u}})
            put(ram, a, w);
        put(ram, kRecordTable, kRecords);
        put(ram, kModeFlags, twoPlayers ? 0x100u : 0u);
        ram[kPlayers + 0] = 0; ram[kPlayers + 5] = 1;               // player 1: record 0
        ram[kPlayers + 0x28] = 1; ram[kPlayers + 0x28 + 5] = 1;     // player 2's entry: record 1 (used with two players)
        put(ram, kEntries + 0x25 * 16, 0x400);                      // move 0x25: airborne
        ram[kEntries + 160 * 16 + 8] = 161;                         // C1 (160) continues into 161, then back to 0
        ram[kEntries + 161 * 16 + 8] = 0;
        for (int i = 0; i < 4; ++i) {
            putFloat(ram, record(i) + 0x60, 1.0f);
            putFloat(ram, record(i) + 0x278, 10.0f);
            putHalf(ram, record(i) + 0x52, 0x1FF);
            put(ram, record(i) + 0x80, kEntries);
        }
        ps2_game_overrides::applyMatching(runtime, "SLES_538.60", 0, 0, false);
    }
    void start(int i, uint32_t id, uint32_t commands)
    {
        put(ram, record(i) + 0x2A0, commands);
        R5900Context c{};
        set(c, 4, id);
        set(c, 5, record(i));
        runtime.lookupFunction(kStartMove)(ram, &c, &runtime);
    }
    void advance(int i)
    {
        R5900Context c{};
        set(c, 4, record(i));
        runtime.lookupFunction(kAdvance)(ram, &c, &runtime);
    }
    float step(int i) const { return real(ram, record(i) + 0x5C); }
    float run(int i)
    {
        putFloat(ram, record(i) + 0xA0, 0.0f);
        R5900Context c{};
        set(c, 4, record(i));
        runtime.lookupFunction(kMove)(ram, &c, &runtime);
        check(real(ram, record(i) + 0x278) == 10.0f, "the speed value is restored after the call");
        return real(ram, record(i) + 0xA0);
    }
};
bool near(float a, float b) { return a > b - 1e-4f && a < b + 1e-4f; }
} // namespace

int main()
{
    try {
        {
            Env e(false);
            check(e.runtime.lookupFunction(kStartMove) != fakeStartMove, "the override is installed");
            e.start(0, 0, 0);                                     // standing
            e.start(0, 160, 0x2);                                 // charge pressed from standing: C1
            check(near(e.step(0), 1.25f), "player 1's C1 plays at 1.25x");
            e.advance(0);                                         // C1's follow-on part
            check(half(e.ram, record(0) + 0x50) == 161 && near(e.step(0), 1.25f), "C1's follow-on keeps the speed");
            e.advance(0);                                         // back to standing
            check(near(e.step(0), 1.0f), "standing again: normal speed");

            e.start(0, 0, 0);
            e.start(0, 150, 0x1);                                 // attack pressed: a normal attack
            check(near(e.step(0), 1.0f), "a normal attack keeps its speed");
            e.start(0, 160, 0x2);                                 // charge during an attack: a later charge attack
            check(near(e.step(0), 1.0f), "a charge from an attack (C2-C6) keeps its speed");
            putHalf(e.ram, record(0) + 0x52, 165);                // queued by a button at the end of the move
            e.advance(0);
            check(near(e.step(0), 1.0f), "a queued move is not a follow-on");

            e.start(0, 0x25, 0);                                  // in the air
            e.start(0, 160, 0x2);
            check(near(e.step(0), 1.0f), "a jump charge keeps its speed");

            e.start(1, 0, 0);
            e.start(1, 160, 0x2);
            check(near(e.step(1), 1.0f), "one player: record 1 is not a player");
            check(near(e.run(0), 12.0f), "player 1 runs 20% faster");
            check(near(e.run(1), 10.0f), "others run at the game's speed");
            put(e.ram, record(0) + 0x1F0, 0x20000);               // Speed Up: the game's fixed 20.0 is left alone
            check(near(e.run(0), 10.0f), "Speed Up: speed value untouched");
        }
        {
            Env e(true);
            e.start(1, 0, 0);
            e.start(1, 160, 0x2);
            check(near(e.step(1), 1.25f), "two players: player 2's C1 is faster");
            check(near(e.run(1), 12.0f), "two players: player 2 runs faster");
            check(near(e.run(2), 10.0f), "two players: record 2 is not a player");
        }
    } catch (const std::exception &ex) {
        std::cerr << "FAIL exception: " << ex.what() << '\n';
        return 1;
    }
    std::cout << checks - failures << "/" << checks << " checks passed\n";
    return failures ? 1 : 0;
}
