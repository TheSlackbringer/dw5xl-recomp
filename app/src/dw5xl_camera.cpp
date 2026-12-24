// Issue 040: the right stick turns the battle camera around the player's character.
//
// The game's follow camera (one call per player and battle step) keeps its own place in the camera record and moves it
// along with the character. We turn that place around the character first and leave the rest to the game: distance,
// height, walls and the direction the left stick walks in all follow from it.
#include "dw5xl_camera.h"
#include "dw5xl_release.h"
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using dw5xl::palUs;

namespace
{
constexpr uint32_t kFollow = palUs(0x001EBC00u, 0x001EAF90u);          // (camera, position, angles, mode, flag)
constexpr uint32_t kCameraRecords = palUs(0x00473720u, 0x00471E20u);   // 0x100 per camera; +0x30: its place (x, y, z)
constexpr uint32_t kPads = palUs(0x0036B280u, 0x00369980u);            // 0x1C0 per pad; +0x160: RX RY LX LY
constexpr uint32_t kPlayers = palUs(0x004F4D40u, 0x004F3440u);         // the two player records (dw5xl_camera.h)
constexpr int kCameras = 6;
constexpr double kFieldsPerSecond = palUs(50.0, 60.0 / 1.001);

PS2Runtime::RecompiledFunction originalFollow = nullptr;
std::atomic<bool> g_rightStick{true};
uint64_t g_lastTick[kCameras] = {};
bool g_trace = false;                                                  // DW5XL-DEBUG PS2X_CAMERA_TRACE=1

float readFloat(const uint8_t *at) { float value; std::memcpy(&value, at, 4); return value; }

void trace(const uint8_t *ram, const char *when, uint64_t tick, uint32_t cam, uint32_t position, float push)
{
    const uint8_t *record = ram + kCameraRecords + cam * 0x100u, *at = ram + (position & 0x1FFFFFFu);
    const float x = readFloat(record + 0x30) - readFloat(at), z = readFloat(record + 0x38) - readFloat(at + 8);
    std::fprintf(stderr, "[camera] %s tick=%llu cam=%u stick=%u push=%.3f angle=%.3f distance=%.2f height=%.2f char=%.2f,%.2f,%.2f yaw=%.4f\n", when,
                 static_cast<unsigned long long>(tick), cam, unsigned(ram[kPads + 0x160u]), push, std::atan2(x, z) * 57.29578f, std::sqrt(x * x + z * z),
                 readFloat(record + 0x34) - readFloat(at + 4), readFloat(at), readFloat(at + 4), readFloat(at + 8), readFloat(record + 0x24));
}

void follow(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t cam = getRegU32(ctx, 4), position = getRegU32(ctx, 5);
    if (cam >= uint32_t(kCameras)) { originalFollow(ram, ctx, runtime); return; }
    const uint64_t tick = runtime->eeScheduler().currentVSyncTick(), gap = tick - g_lastTick[cam];
    g_lastTick[cam] = tick;
    float push = 0.0f;
    if (const int pad = g_rightStick.load(std::memory_order_relaxed) ? dw5xl::camera::padOf(ram + kPlayers, cam) : -1; pad >= 0)
        push = dw5xl::camera::push(ram[kPads + uint32_t(pad) * 0x1C0u + 0x160u]);
    if (push != 0.0f) {
        // A slow battle step turns as far as its fields; the first step after a pause or a load is one field.
        const float turn = dw5xl::camera::turnFor(push, gap <= 4 ? gap : 1, kFieldsPerSecond);
        uint8_t *place = ram + kCameraRecords + cam * 0x100u + 0x30u;
        const uint8_t *at = ram + (position & 0x1FFFFFFu);
        float x = readFloat(place), z = readFloat(place + 8);
        dw5xl::camera::turnAround(x, z, readFloat(at), readFloat(at + 8), turn);
        std::memcpy(place, &x, 4);
        std::memcpy(place + 8, &z, 4);
    }
    if (g_trace) trace(ram, "turned", tick, cam, position, push);
    originalFollow(ram, ctx, runtime);
    if (g_trace) trace(ram, "game", tick, cam, position, push);
}

void install(PS2Runtime &runtime)
{
    if (runtime.memory().read32(kFollow) != 0x27BDFF90u) {
        std::fprintf(stderr, "[camera] declined: unexpected code at 0x%X\n", kFollow);
        return;
    }
    originalFollow = runtime.lookupFunction(kFollow);
    runtime.replaceFunction(kFollow, &follow);
    g_rightStick.store(dw5xl::camera::savedRightStick());
    g_trace = std::getenv("PS2X_CAMERA_TRACE") != nullptr;
}
} // namespace

namespace dw5xl::camera {
bool rightStick() { return g_rightStick.load(); }
void setRightStick(bool on)
{
    g_rightStick.store(on);
    saveRightStick(on);
}
} // namespace dw5xl::camera

PS2_REGISTER_GAME_OVERRIDE("DW5XL right-stick camera", DW5XL_SERIAL, 0u, 0u, &install)
