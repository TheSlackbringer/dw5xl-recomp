// Issue 040: the right stick turns and tilts the battle camera around the player's character, and it stays there.
//
// One function of the game places the battle camera, one call per player and battle step. It keeps the camera's place in
// a record and moves it along with the character. We work around that call and leave distance, height, walls and the
// direction the left stick walks in to the game:
//   before it   the stick turns the camera's place and view around the character. Once the stick was used, the place also comes
//               along with him in the same direction (AUTO-CENTER CAMERA off). The game would let it trail behind, which
//               swings the view; and it turns the view by itself when he leaves the middle of the picture or in some moves.
//   after it    the tilt is laid over the finished view, and taken off again before the next step, so the game never
//               sees it and does not work against it.
// L1 runs the game's centring camera, which ends both: the camera is the game's own until the stick is used again.
#include "dw5xl_camera.h"
#include "dw5xl_game_call.h"
#include "dw5xl_release.h"
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using dw5xl::palUs;
using dw5xl::camera::View;

namespace
{
constexpr uint32_t kPlace = palUs(0x001ECA50u, 0x001EBDE0u);           // (record, position, angles, turn to his front)
constexpr uint32_t kCentre = palUs(0x001EB8A0u, 0x001EAC30u);          // (camera, ...): L1's camera
constexpr uint32_t kLook = palUs(0x00146F80u, 0x00146F20u);            // (camera): the view's direction from its angles
constexpr uint32_t kViewMatrix = 0x00113EC8u;                          // (matrix, place, direction, up)
constexpr uint32_t kRay = palUs(0x001BA250u, 0x001B9A50u);             // (camera, from, to, hit, normal): 0 when free
constexpr uint32_t kGround = palUs(0x001BB590u, 0x001BAD90u);          // (point): the ground's height there
constexpr uint32_t kCameraRecords = palUs(0x00473720u, 0x00471E20u);   // 0x100 per camera, see below
constexpr uint32_t kMatrices = palUs(0x004746E0u, 0x00472DE0u);        // 0x40 per camera
constexpr uint32_t kPads = palUs(0x0036B280u, 0x00369980u);            // 0x1C0 per pad
// In a pad's record: RX RY LX LY as the controller sent them, and whether the game has this pad. The sticks at +0x160 are
// the same after the game's own dead zone, half of the stick's way: too much for a camera.
constexpr uint32_t kSticks = 0x122u, kPadReady = 0x148u;
constexpr uint32_t kPlayers = palUs(0x004F4D40u, 0x004F3440u);         // the two player records (dw5xl_camera.h)
// In a camera's record: its up vector, direction, angles (x: pitch, y: yaw), place, and the character's last position.
constexpr uint32_t kUp = 0x00u, kDirection = 0x10u, kPitch = 0x20u, kYaw = 0x24u, kAt = 0x30u, kLastPosition = 0x70u;
constexpr int kCameras = 6;
constexpr double kFieldsPerSecond = palUs(50.0, 60.0 / 1.001);
constexpr float kHeightFields = palUs(25.0f, 30.0f);                    // over which the game eases the camera's height
constexpr float kAboveGround = 50.0f;                                  // as the game keeps it
constexpr float kHead = 100.0f;                                        // above the point the camera looks at

PS2Runtime::RecompiledFunction originalPlace = nullptr, originalCentre = nullptr;
std::atomic<bool> g_rightStick{true}, g_autoCenter{false};
std::atomic<int> g_speed{dw5xl::camera::kSpeedDefault};               // percent
bool g_trace = false;                                                  // DW5XL-DEBUG PS2X_CAMERA_TRACE=1

struct Camera {
    uint64_t lastTick = 0;
    bool held = false;                                                 // the stick was used: it stays in its direction
    float tilt = 0.0f;                                                 // radians over the game's own view
    View game{}, shown{};                                              // the game's view, and with the tilt
};
Camera g_cameras[kCameras];

float readFloat(const uint8_t *at) { float value; std::memcpy(&value, at, 4); return value; }
void writeFloat(uint8_t *at, float value) { std::memcpy(at, &value, 4); }
View readView(const uint8_t *record) { return {readFloat(record + kAt), readFloat(record + kAt + 4), readFloat(record + kAt + 8), readFloat(record + kPitch)}; }
void writeView(uint8_t *record, const View &view)
{
    writeFloat(record + kAt, view.x);
    writeFloat(record + kAt + 4, view.y);
    writeFloat(record + kAt + 8, view.z);
    writeFloat(record + kPitch, view.pitch);
}
bool samePlace(const View &a, const View &b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

// Runs one of the game's functions with registers of its own; the caller's stay as they are.
struct GameCall {
    uint8_t *ram;
    PS2Runtime *runtime;
    R5900Context ctx;
    uint32_t room;                                                     // four points on the game's stack
    GameCall(uint8_t *ram, const R5900Context *from, PS2Runtime *runtime) : ram(ram), runtime(runtime), ctx(*from), room((getRegU32(from, 29) - 0x40u) & ~0xFu) {}
    void point(int index, float x, float y, float z)
    {
        const float values[4] = {x, y, z, 1.0f};
        std::memcpy(ram + ((room + uint32_t(index) * 0x10u) & 0x1FFFFFFu), values, sizeof(values));
    }
    const uint8_t *at(int index) const { return ram + ((room + uint32_t(index) * 0x10u) & 0x1FFFFFFu); }
    void run(uint32_t function, uint32_t a0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0, uint32_t t0 = 0)
    {
        const uint32_t arguments[5] = {a0, a1, a2, a3, t0};
        for (int i = 0; i < 5; ++i) SET_GPR_U32(&ctx, 4 + i, arguments[i]);
        SET_GPR_U32(&ctx, 29, room);
        ctx.pc = function;
        dw5xl::runGameFunction(runtime->lookupFunction(function), ram, &ctx, runtime);
    }
};

// The tilted view, kept above the ground and in front of walls and roofs, and the game's matrix for it.
View showTilted(uint8_t *ram, const R5900Context *ctx, PS2Runtime *runtime, uint32_t cam, const View &game, float centreX, float centreZ, float tilt)
{
    View view = dw5xl::camera::tilted(game, centreX, centreZ, tilt);
    const float head = game.y - std::hypot(game.x - centreX, game.z - centreZ) * std::tan(game.pitch) - kHead;
    GameCall call(ram, ctx, runtime);
    // The game finds only a ground below the point that asks. On a slope the tilted place can already be inside it, so the
    // height of the game's own camera asks, which is above it.
    call.point(0, view.x, std::min(view.y, game.y), view.z);
    call.run(kGround, call.room);
    view.y = std::min(view.y, call.ctx.f[0] - kAboveGround);
    call.point(0, centreX, head, centreZ);
    call.point(1, view.x, view.y, view.z);
    call.run(kRay, cam, call.room, call.room + 0x10u, call.room + 0x20u, call.room + 0x30u);
    const uint32_t surfaces = getRegU32(&call.ctx, 2);
    if (g_trace) {                                                     // DW5XL-DEBUG: the ground (0: none below the point that asks)
        const View wanted = dw5xl::camera::tilted(game, centreX, centreZ, tilt);
        GameCall ask(ram, &call.ctx, runtime);
        const auto ground = [&](float x, float y, float z) { ask.point(0, x, y, z); ask.run(kGround, ask.room); return ask.ctx.f[0]; };
        const float there = ground(wanted.x, wanted.y, wanted.z), fromGame = ground(wanted.x, game.y, wanted.z), him = ground(centreX, head, centreZ);
        std::fprintf(stderr, "[camera] tilted cam=%u wanted=%.2f ground=%.2f fromGame=%.2f him=%.2f head=%.2f surfaces=%u\n", cam, wanted.y, there,
                     fromGame, him, head, surfaces);
    }
    if (surfaces != 0) {                                               // something is in between: just in front of it
        constexpr float part = 0.9f;
        view.x = centreX + (readFloat(call.at(2)) - centreX) * part;
        view.y = head + (readFloat(call.at(2) + 4) - head) * part;
        view.z = centreZ + (readFloat(call.at(2) + 8) - centreZ) * part;
    }
    const uint32_t record = kCameraRecords + cam * 0x100u;
    writeView(ram + record, view);
    call.run(kLook, cam);
    call.run(kViewMatrix, kMatrices + cam * 0x40u, record + kAt, record + kDirection, record + kUp);
    return view;
}

void trace(const uint8_t *ram, const char *when, uint64_t tick, uint32_t cam, const float (&at)[3], float push, bool ours)
{
    const uint8_t *record = ram + kCameraRecords + cam * 0x100u;
    const float x = readFloat(record + kAt) - at[0], z = readFloat(record + kAt + 8) - at[2];
    std::fprintf(stderr, "[camera] %s tick=%llu cam=%u stick=%u push=%.3f angle=%.3f distance=%.2f height=%.2f char=%.2f,%.2f,%.2f yaw=%.4f "
                 "pitch=%.4f lookY=%.4f held=%d tilt=%.4f ours=%d\n", when,
                 static_cast<unsigned long long>(tick), cam, unsigned(ram[kPads + kSticks]), push, std::atan2(x, z) * 57.29578f, std::sqrt(x * x + z * z),
                 readFloat(record + kAt + 4) - at[1], at[0], at[1], at[2], readFloat(record + kPitch + 4), readFloat(record + kPitch),
                 readFloat(record + kDirection + 4), int(g_cameras[cam].held), g_cameras[cam].tilt, int(ours));
}

void place(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t offset = getRegU32(ctx, 4) - kCameraRecords, cam = offset / 0x100u;
    if (offset % 0x100u != 0 || cam >= uint32_t(kCameras)) { originalPlace(ram, ctx, runtime); return; }
    Camera &camera = g_cameras[cam];
    uint8_t *record = ram + kCameraRecords + offset;
    const uint8_t *position = ram + (getRegU32(ctx, 5) & 0x1FFFFFFu);
    const float at[3] = {readFloat(position), readFloat(position + 4), readFloat(position + 8)};
    const uint64_t tick = runtime->eeScheduler().currentVSyncTick(), gap = tick - camera.lastTick, fields = gap <= 4 ? gap : 1;
    camera.lastTick = tick;                                            // the first step after a pause or a load is one field

    // Has nothing else moved this camera since our last step? A heavy hit shakes it: the game knocks the pitch alone, and that
    // goes on top of its own view as it would without us.
    const View found = readView(record);
    const bool ours = samePlace(found, camera.shown);
    if (ours) {
        View game = camera.game;
        if (camera.tilt == 0.0f) game.pitch = found.pitch;             // to the bit
        else if (found.pitch != camera.shown.pitch) game.pitch += found.pitch - camera.shown.pitch;
        writeView(record, game);
    } else {
        camera.tilt = 0.0f;
    }
    const bool on = g_rightStick.load(std::memory_order_relaxed);
    const int pad = on ? dw5xl::camera::padOf(ram + kPlayers, cam) : -1;
    if (pad < 0) { camera.held = false; camera.tilt = 0.0f; }
    const uint8_t *padRecord = ram + kPads + uint32_t(std::max(pad, 0)) * 0x1C0u, *stick = padRecord + kSticks;
    const bool ready = pad >= 0 && padRecord[kPadReady] == 1;           // without a pad the last values stay there
    const float push = ready ? dw5xl::camera::push(stick[0]) : 0.0f, lift = ready ? dw5xl::camera::push(stick[1]) : 0.0f;

    const bool centres = g_autoCenter.load(std::memory_order_relaxed);
    const float speed = float(g_speed.load(std::memory_order_relaxed)) / 100.0f;
    const float stepX = at[0] - readFloat(record + kLastPosition), stepZ = at[2] - readFloat(record + kLastPosition + 8);
    if (push != 0.0f || lift != 0.0f) camera.held = true;
    if (centres) camera.held = false;
    float x = readFloat(record + kAt), z = readFloat(record + kAt + 8);
    if (camera.held) {
        if (ours) dw5xl::camera::keepDirection(x, z, readFloat(record + kLastPosition), readFloat(record + kLastPosition + 8), at[0], at[2]);
        // For the game he stood still and the camera is where it belongs: it has no reason to turn the view.
        writeFloat(record + kLastPosition, at[0]);
        writeFloat(record + kLastPosition + 8, at[2]);
        SET_GPR_U32(ctx, 7, 0);
    }
    if (push != 0.0f) {
        // The view turns with the place. The game lets him slide about a degree off the picture's middle before the view
        // follows: with the place alone every flip of the stick was a standstill and then a snap.
        const float turn = dw5xl::camera::turnFor(push, fields, kFieldsPerSecond, dw5xl::camera::kDegreesPerSecond * speed);
        dw5xl::camera::turnAround(x, z, at[0], at[2], turn);
        writeFloat(record + kYaw, std::remainder(readFloat(record + kYaw) + turn, 6.2831853f));
    }
    if (camera.held || push != 0.0f) {
        writeFloat(record + kAt, x);
        writeFloat(record + kAt + 8, z);
    }
    if (g_trace) trace(ram, "turned", tick, cam, at, push, ours);
    dw5xl::runGameFunction(originalPlace, ram, ctx, runtime);

    camera.game = readView(record);
    // Stick up looks up: the camera goes down. AUTO-CENTER takes the tilt back as he runs, about as slowly as the game's own height.
    camera.tilt += dw5xl::camera::turnFor(lift, fields, kFieldsPerSecond, dw5xl::camera::kTiltPerSecond * speed);
    if (centres && lift == 0.0f && std::hypot(stepX, stepZ) > 2.0f) {
        camera.tilt *= std::pow(1.0f - 1.0f / kHeightFields, float(fields));
        if (std::fabs(camera.tilt) < 0.001f) camera.tilt = 0.0f;
    }
    if (camera.tilt != 0.0f) camera.tilt = dw5xl::camera::allowedTilt(camera.tilt, camera.game.pitch);
    camera.shown = camera.tilt == 0.0f ? camera.game : showTilted(ram, ctx, runtime, cam, camera.game, at[0], at[2], camera.tilt);
    if (g_trace) trace(ram, "game", tick, cam, at, push, ours);
}

// L1: the game moves the camera behind the character, from where it is now.
void centre(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (const uint32_t cam = getRegU32(ctx, 4); cam < uint32_t(kCameras)) {
        g_cameras[cam].held = false;
        g_cameras[cam].tilt = 0.0f;
        g_cameras[cam].game = g_cameras[cam].shown;
    }
    originalCentre(ram, ctx, runtime);
}

void install(PS2Runtime &runtime)
{
    const struct { uint32_t address, first; } expected[] = {{kPlace, 0x27BDFE50u}, {kCentre, 0x27BDFF80u}, {kLook, 0x27BDFF70u}, {kViewMatrix, 0x27BDFF50u},
                                                            {kRay, 0x27BDFEF0u}, {kGround, 0x27BDFF90u}};
    for (const auto &function : expected)
        if (runtime.memory().read32(function.address) != function.first) {
            std::fprintf(stderr, "[camera] declined: unexpected code at 0x%X\n", function.address);
            return;
        }
    originalPlace = runtime.lookupFunction(kPlace);
    originalCentre = runtime.lookupFunction(kCentre);
    runtime.replaceFunction(kPlace, &place);
    runtime.replaceFunction(kCentre, &centre);
    g_rightStick.store(dw5xl::camera::savedRightStick());
    g_autoCenter.store(dw5xl::camera::savedAutoCenter());
    g_speed.store(dw5xl::camera::savedSpeed());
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
bool autoCenter() { return g_autoCenter.load(); }
void setAutoCenter(bool on)
{
    g_autoCenter.store(on);
    saveAutoCenter(on);
}
int speed() { return g_speed.load(); }
void setSpeed(int percent)
{
    g_speed.store(percent);
    saveSpeed(percent);
}
} // namespace dw5xl::camera

PS2_REGISTER_GAME_OVERRIDE("DW5XL right-stick camera", DW5XL_SERIAL, 0u, 0u, &install)
