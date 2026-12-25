// Issue 040: whole camera steps of dw5xl_camera.cpp, with small stand-ins for the game's functions.
//
// Translated game code stops wherever it is when the scheduler has something due, and is gone on with later. Called from
// our own code it then comes back half done, with leftovers in the result registers: in the owner's play of 2026-12-25 the
// camera flew 44000 away for a picture. Here such an interrupt is due all the time, and every step must come out the same.
#include "dw5xl_camera.h"
#include "dw5xl_release.h"
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <vector>

using dw5xl::palUs;
constexpr uint32_t kTableBase = 0x00113E00u, kTableEnd = 0x001ECB00u;
extern const uint32_t g_ps2RecompiledFunctionTableBase = kTableBase;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = kTableEnd;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = (kTableEnd - kTableBase) / 4u;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[(kTableEnd - kTableBase) / 4u] = {};

namespace {
constexpr uint32_t kPlace = palUs(0x001ECA50u, 0x001EBDE0u), kCentre = palUs(0x001EB8A0u, 0x001EAC30u), kLook = palUs(0x00146F80u, 0x00146F20u);
constexpr uint32_t kViewMatrix = 0x00113EC8u, kRay = palUs(0x001BA250u, 0x001B9A50u), kGround = palUs(0x001BB590u, 0x001BAD90u);
constexpr uint32_t kRecord = palUs(0x00473720u, 0x00471E20u), kMatrix = palUs(0x004746E0u, 0x00472DE0u), kPad = palUs(0x0036B280u, 0x00369980u);
constexpr uint32_t kPlayer = palUs(0x004F4D40u, 0x004F3440u);
constexpr uint32_t kInner = 0x00113E40u, kReturn = 0x00113E20u, kPosition = 0x00500000u, kStack = 0x01F00000u;

int failures = 0;
void require(bool ok, const char *what) { if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; } }
float readFloat(const uint8_t *ram, uint32_t at) { float value; std::memcpy(&value, ram + at, 4); return value; }
void writeFloat(uint8_t *ram, uint32_t at, float value) { std::memcpy(ram + at, &value, 4); }
uint32_t readWord(const uint8_t *ram, uint32_t at) { uint32_t value; std::memcpy(&value, ram + at, 4); return value; }
void writeWord(uint8_t *ram, uint32_t at, uint32_t value) { std::memcpy(ram + at, &value, 4); }

// A stand-in in two halves around a call, as the translator writes it: it comes back in between when the call says so.
constexpr uint32_t kSecondHalf = 0x20u;
void inner(uint8_t *, R5900Context *ctx, PS2Runtime *) { ctx->pc = getRegU32(ctx, 31); }
template <class First, class Second>
void twoHalves(uint32_t function, uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime, First first, Second second)
{
    if (ctx->pc != function + kSecondHalf) {
        const uint32_t stack = getRegU32(ctx, 29) - 0x20u;
        SET_GPR_U32(ctx, 29, stack);
        for (int i = 0; i < 4; ++i) writeWord(ram, stack + uint32_t(i) * 4u, getRegU32(ctx, i == 3 ? 31 : 4 + i));
        first();
        SET_GPR_U32(ctx, 31, function + kSecondHalf);
        if (!runtime->dispatchGuestBranch(ram, ctx, kInner, function + kSecondHalf - 8u, function + kSecondHalf, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;
    }
    const uint32_t stack = getRegU32(ctx, 29);
    second(readWord(ram, stack), readWord(ram, stack + 4), readWord(ram, stack + 8));
    SET_GPR_U32(ctx, 31, readWord(ram, stack + 12));
    SET_GPR_U32(ctx, 29, stack + 0x20u);
    ctx->pc = getRegU32(ctx, 31);
}
float g_pitchFound = 0.0f;                                             // by the game's placing function
void place(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t record = getRegU32(ctx, 4);
    twoHalves(kPlace, ram, ctx, runtime, [&] { g_pitchFound = readFloat(ram, record + 0x20u); writeFloat(ram, record + 0x34u, 0.0f); }, [&](uint32_t record, uint32_t position, uint32_t) {
        writeFloat(ram, record + 0x34u, readFloat(ram, position + 4) - 140.0f);
        writeFloat(ram, record + 0x20u, -0.192f);
        // The view follows him only when he is more than a little off the picture's middle: 1.1 degrees, measured.
        const float to = std::atan2(readFloat(ram, position) - readFloat(ram, record + 0x30u), readFloat(ram, position + 8) - readFloat(ram, record + 0x38u));
        const float off = std::remainder(readFloat(ram, record + 0x24u) - to, 6.2831853f);
        writeFloat(ram, record + 0x24u, std::remainder(to + std::clamp(off, -0.0192f, 0.0192f), 6.2831853f));
        std::memcpy(ram + record + 0x70u, ram + position, 12);
    });
}
// As the game's: only a ground below the point that asks is found (y grows downwards), otherwise 0.
float g_ground = 0.0f;
void ground(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    twoHalves(kGround, ram, ctx, runtime, [&] { ctx->f[0] = 44918.53f; }, [&](uint32_t point, uint32_t, uint32_t) { ctx->f[0] = readFloat(ram, point + 4) < g_ground ? g_ground : 0.0f; });
}
void ray(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    twoHalves(kRay, ram, ctx, runtime, [&] { SET_GPR_U32(ctx, 2, 0x7F7FFFFFu); }, [&](uint32_t, uint32_t, uint32_t) { SET_GPR_U32(ctx, 2, 0u); });
}
void look(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    twoHalves(kLook, ram, ctx, runtime, [] {}, [&](uint32_t cam, uint32_t, uint32_t) {
        writeFloat(ram, kRecord + cam * 0x100u + 0x14u, -std::sin(readFloat(ram, kRecord + cam * 0x100u + 0x20u)));
    });
}
void viewMatrix(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    twoHalves(kViewMatrix, ram, ctx, runtime, [] {}, [&](uint32_t matrix, uint32_t place, uint32_t direction) {
        std::memcpy(ram + matrix, ram + place, 12);
        std::memcpy(ram + matrix + 16u, ram + direction, 12);
    });
}
void centre(uint8_t *, R5900Context *ctx, PS2Runtime *) { ctx->pc = getRegU32(ctx, 31); }

struct Battle {
    std::unique_ptr<PS2Runtime> runtime = std::make_unique<PS2Runtime>();
    uint8_t *ram = nullptr;
    Battle()
    {
        if (!runtime->memory().initialize()) { std::fputs("no memory\n", stderr); std::exit(1); }
        ram = runtime->memory().getRDRAM();
        const struct { uint32_t address, first; PS2Runtime::RecompiledFunction function; } game[] = {
            {kPlace, 0x27BDFE50u, place}, {kCentre, 0x27BDFF80u, centre}, {kLook, 0x27BDFF70u, look},
            {kViewMatrix, 0x27BDFF50u, viewMatrix}, {kRay, 0x27BDFEF0u, ray}, {kGround, 0x27BDFF90u, ground}};
        for (const auto &item : game) {
            writeWord(ram, item.address, item.first);
            for (const uint32_t half : {0u, kSecondHalf}) g_ps2RecompiledFunctionTable[(item.address + half - kTableBase) / 4u] = item.function;
        }
        g_ps2RecompiledFunctionTable[(kInner - kTableBase) / 4u] = inner;
        ps2_game_overrides::applyMatching(*runtime, DW5XL_SERIAL, 0, 0, false);
        ram[kPlayer + 5u] = 1;                                         // one player: camera 0, pad 0
        writeFloat(ram, kRecord + 0x34u, -140.0f);                     // y grows downwards
        writeFloat(ram, kRecord + 0x38u, -700.0f);
        writeFloat(ram, kRecord + 0x20u, -0.192f);
        writeWord(ram, kPad + 0x148u, 1);                              // the game has a pad and reads it
        run(kCentre, 0);
    }
    // The pad as the controller sends it (+0x122), and after the game's own dead zone (+0x160; centred without a pad).
    void stick(uint8_t x, uint8_t y)
    {
        const int dx = int(x) - 0x7F, dy = int(y) - 0x7F;
        const bool centred = dx * dx + dy * dy < 0x1000 || readWord(ram, kPad + 0x148u) != 1;
        ram[kPad + 0x122u] = x;
        ram[kPad + 0x123u] = y;
        ram[kPad + 0x160u] = centred ? 0x7F : x;
        ram[kPad + 0x161u] = centred ? 0x7F : y;
    }
    // As the scheduler does it: from where the game stopped, until it is back at the caller.
    void run(uint32_t function, uint32_t a0, uint32_t a1 = 0)
    {
        R5900Context ctx{};
        SET_GPR_U32(&ctx, 4, a0);
        SET_GPR_U32(&ctx, 5, a1);
        SET_GPR_U32(&ctx, 29, kStack);
        SET_GPR_U32(&ctx, 31, kReturn);
        ctx.pc = function;
        for (int i = 0; i < 1000 && ctx.pc != kReturn; ++i) runtime->lookupFunction(ctx.pc)(ram, &ctx, runtime.get());
        require(ctx.pc == kReturn && getRegU32(&ctx, 29) == kStack, "the step comes back to its caller");
    }
    void step(bool interrupted)
    {
        runtime->eeScheduler().stepVSyncTicksForTesting();
        writeFloat(ram, kPosition, readFloat(ram, kPosition) + 5.0f);  // he walks
        if (interrupted) runtime->postEeEvent(EeEvent{});              // due from here on: nobody serves it
        run(kPlace, kRecord, kPosition);
    }
    std::vector<uint8_t> view() const
    {
        std::vector<uint8_t> bytes(ram + kRecord, ram + kRecord + 0x80u);
        bytes.insert(bytes.end(), ram + kMatrix, ram + kMatrix + 0x40u);
        return bytes;
    }
    float angle() const { return std::atan2(readFloat(ram, kRecord + 0x30u) - readFloat(ram, kPosition), -(readFloat(ram, kRecord + 0x38u))) * 57.29578f; }
    float yaw() const { return readFloat(ram, kRecord + 0x24u) * 57.29578f; }
    float away() const { return std::hypot(readFloat(ram, kRecord + 0x30u) - readFloat(ram, kPosition), readFloat(ram, kRecord + 0x38u)); }
};

// 40 steps, the stick held right and down, then let go. Every step's view.
std::vector<std::vector<uint8_t>> walk(bool interrupted, float &farthest)
{
    Battle battle;
    std::vector<std::vector<uint8_t>> views;
    farthest = 0.0f;
    for (int i = 0; i < 40; ++i) {
        battle.stick(i < 25 ? 255 : 127, i < 25 ? 255 : 127);
        battle.step(interrupted);
        views.push_back(battle.view());
        farthest = std::max(farthest, battle.away());
    }
    return views;
}
// The stick flipped from right to left and back: the largest difference in a step between the turn of the camera's place
// around him and the turn of the view, in degrees.
float viewBehindPlace()
{
    Battle battle;
    battle.stick(127, 200);
    battle.step(false);
    float worst = 0.0f;
    for (int i = 0; i < 40; ++i) {
        const float place = battle.angle(), view = battle.yaw();
        battle.stick(i / 10 % 2 ? 0 : 255, 127);
        battle.step(false);
        // angle() grows to the left, the game's own angle to the right.
        worst = std::max(worst, std::fabs(std::remainder((battle.angle() - place) + (battle.yaw() - view), 360.0f)));
    }
    return worst;
}
// The degrees turned and tilted in five steps at full stick, with CAMERA SPEED at `percent`.
void withSpeed(int percent, float &turn, float &tilt)
{
    Battle battle;
    dw5xl::camera::setSpeed(percent);
    battle.stick(127, 127);
    battle.step(false);
    const float place = battle.angle(), pitch = readFloat(battle.ram, kRecord + 0x20u);
    for (int i = 0; i < 5; ++i) { battle.stick(255, 255); battle.step(false); }
    turn = std::fabs(battle.angle() - place);
    tilt = std::fabs(readFloat(battle.ram, kRecord + 0x20u) - pitch) * 57.29578f;
    dw5xl::camera::setSpeed(dw5xl::camera::kSpeedDefault);
}
// The stick held up, with the ground behind him this far under the point he is followed by: the camera's least height above
// it. Far from height 0, as in the game: there 0 is what the ground function says when it finds none.
float leastAbove(float under)
{
    Battle battle;
    const float height = -5000.0f + under;
    writeFloat(battle.ram, kPosition + 4u, -5000.0f);
    g_ground = height;
    float least = 1e9f;
    for (int i = 0; i < 40; ++i) {
        battle.stick(127, 0);
        battle.step(false);
        least = std::min(least, height - readFloat(battle.ram, kRecord + 0x34u));
    }
    g_ground = 0.0f;
    return least;
}
// The view turned and tilted, the stick let go, then the game shakes the camera as after a heavy hit: 29 steps, the pitch
// knocked by 1.8 degrees and 0.85 of it each step after (measured). How far direction and tilt are off afterwards, in degrees.
void afterShake(float &direction, float &tilt)
{
    Battle battle;
    battle.stick(255, 0);
    for (int i = 0; i < 6; ++i) battle.step(false);
    battle.stick(127, 127);
    battle.step(false);
    const float place = battle.angle(), pitch = readFloat(battle.ram, kRecord + 0x20u);
    float knock = 0.0314f;
    for (int i = 0; i < 29; ++i, knock *= -0.85f) {
        writeFloat(battle.ram, kRecord + 0x20u, readFloat(battle.ram, kRecord + 0x20u) + knock);
        battle.step(false);
    }
    battle.step(false);
    direction = std::fabs(battle.angle() - place);
    tilt = std::fabs(readFloat(battle.ram, kRecord + 0x20u) - pitch) * 57.29578f;
}
// The degrees turned in ten steps with the stick at `x`. He walks: without a stick the camera trails, as the game's own.
float turned(uint8_t x, bool ready)
{
    Battle battle;
    writeWord(battle.ram, kPad + 0x148u, ready ? 1u : 0u);
    battle.stick(127, 200);                                            // the first step holds the direction
    battle.step(false);
    const float before = battle.angle();
    for (int i = 0; i < 10; ++i) { battle.stick(x, 127); battle.step(false); }
    return std::fabs(battle.angle() - before);
}
}

int main()
{
    const auto folder = std::filesystem::temp_directory_path() / ("dw5xl-camera-step-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);
#ifdef _WIN32
    _putenv_s("PS2X_GS_BACKEND", "cpu");                               // nothing is drawn
    _putenv_s("PS2X_SETTINGS_FILE", (folder / "dw5xl.ini").string().c_str());
#else
    setenv("PS2X_GS_BACKEND", "cpu", 1);
    setenv("PS2X_SETTINGS_FILE", (folder / "dw5xl.ini").string().c_str(), 1);
#endif
    float farthest = 0.0f, farthestInterrupted = 0.0f;
    const auto quiet = walk(false, farthest), interrupted = walk(true, farthestInterrupted);
    require(farthest > 600.0f && farthest < 800.0f, "undisturbed: the camera stays near him");
    require(quiet.front() != quiet.back(), "undisturbed: the stick moves the camera");
    std::fprintf(stderr, "farthest from him: %.1f undisturbed, %.1f with an interrupt due\n", farthest, farthestInterrupted);
    int different = 0;
    for (size_t i = 0; i < quiet.size(); ++i) different += quiet[i] != interrupted[i];
    std::fprintf(stderr, "steps that differ with an interrupt due: %d of %d\n", different, int(quiet.size()));
    require(different == 0, "an interrupt that is due changes nothing");

    // The stick never used: what the game's function finds is what the shake left, to the bit.
    {
        Battle battle;
        battle.stick(127, 127);
        battle.step(false);
        int changed = 0;
        float knock = 0.0314f;
        for (int i = 0; i < 29; ++i, knock *= -0.85f) {
            const float left = readFloat(battle.ram, kRecord + 0x20u) + knock;
            writeFloat(battle.ram, kRecord + 0x20u, left);
            battle.step(false);
            changed += std::memcmp(&g_pitchFound, &left, 4) != 0;
        }
        require(changed == 0, "the stick never used: a shaken pitch reaches the game unchanged");
    }

    const float third = turned(170, true), rest = turned(150, true), full = turned(255, true);
    const float none = turned(255, false), trails = turned(127, false);
    std::fprintf(stderr, "turned in ten steps: %.2f at a third of the way, %.2f near the centre, %.2f fully out; without a pad %.2f, and %.2f with a centred stick\n", third, rest, full,
                 none, trails);
    require(third > 0.1f && third < full * 0.2f, "a stick a third of the way out turns slowly (the game's own dead zone is half of it)");
    require(rest < 0.01f, "a worn stick near the centre does nothing");
    require(std::fabs(none - trails) < 0.01f, "without a pad an old stick value does nothing");

    const float behind = viewBehindPlace();
    std::fprintf(stderr, "the view against the camera's place when the stick flips: at most %.2f degrees apart in a step\n", behind);
    require(behind < 0.05f, "the view turns with the stick at once, also when it flips");

    const float flat = leastAbove(100.0f), hill = leastAbove(60.0f);   // the point he is followed by is 100 above his ground
    std::fprintf(stderr, "stick up, least above the ground: %.1f on flat ground, %.1f with a hill behind him\n", flat, hill);
    require(flat > 49.9f && flat < 50.1f, "stick up on flat ground goes down to 50 above it");
    require(hill > 49.9f && hill < 50.1f, "stick up with a hill behind him: never closer than 50 to its ground");

    float direction, tiltOff;
    afterShake(direction, tiltOff);
    std::fprintf(stderr, "after a shake of the camera: direction off by %.2f, tilt by %.2f degrees\n", direction, tiltOff);
    require(direction < 0.01f && tiltOff < 0.01f, "a shaken camera stays where it was turned");

    float turn[3], tilt[3];
    const int percents[3] = {50, 100, 200};
    for (int i = 0; i < 3; ++i) withSpeed(percents[i], turn[i], tilt[i]);
    std::fprintf(stderr, "camera speed 50, 100, 200 %%: turned %.2f, %.2f, %.2f and tilted %.2f, %.2f, %.2f degrees in five steps\n", turn[0], turn[1], turn[2], tilt[0], tilt[1], tilt[2]);
    const float fields = 5.0f / float(palUs(50.0, 60.0 / 1.001));
    for (int i = 0; i < 3; ++i) {
        const float part = float(percents[i]) / 100.0f * fields;
        require(std::fabs(turn[i] - 150.0f * part) < 0.5f && std::fabs(tilt[i] - 75.0f * part) < 0.2f, "camera speed sets the turn and the tilt");
    }

    std::filesystem::remove_all(folder);
    if (!failures) std::puts("camera steps: PASS");
    return failures ? 1 : 0;
}
