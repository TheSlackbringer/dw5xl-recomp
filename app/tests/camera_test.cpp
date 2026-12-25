// Issue 040: the right stick's camera turn, whose stick it is, and the setting in a private dw5xl.ini.
#include "dw5xl_camera.h"
#include "ps2_runtime.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x1000;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x1004;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 1;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[] = {nullptr};

using namespace dw5xl::camera;
namespace {
int failures = 0;
void require(bool ok, const char *what) { if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; } }
bool near(float a, float b, float by) { return std::fabs(a - b) <= by; }

// One second at full stick, step by step: degrees turned and the distance left.
void second(int fields, double rate, int step, float &degrees, float &distance)
{
    float x = 100.0f, z = 50.0f - 700.0f;                    // behind a character at (100, 50) that looks along +z
    for (int f = 0; f < fields; f += step) turnAround(x, z, 100.0f, 50.0f, turnFor(push(255), uint64_t(step), rate));
    degrees = std::atan2(100.0f - x, 50.0f - z) * 57.29578f;  // where the camera now looks; 0 before
    if (degrees < 0.0f) degrees += 360.0f;                    // more than half a turn
    distance = std::hypot(x - 100.0f, z - 50.0f);
}
}

int main()
{
    require(push(127) == 0.0f && push(128) == 0.0f, "a centred stick does nothing");
    require(push(98) == 0.0f && push(157) == 0.0f, "a worn stick near the centre does nothing");
    require(near(push(255), 1.0f, 0.001f) && near(push(0), -1.0f, 0.001f), "full stick, right and left");
    require(push(170) > 0.0f && push(170) < push(210) && push(170) < 0.2f, "it starts slowly past the dead zone");

    float pal, us, slow, far1, far2, far3;
    second(50, 50.0, 1, pal, far1);
    second(60, 60.0 / 1.001, 1, us, far2);
    second(50, 50.0, 2, slow, far3);                          // a battle that steps every second field
    require(near(pal, 140.0f, 0.5f) && near(us, pal, 0.5f) && near(slow, pal, 0.5f), "140 degrees a second on PAL, US and in a slow battle");
    require(near(turnFor(push(0), 50, 50.0, kTiltPerSecond) * 57.29578f, -70.0f, 0.5f), "70 degrees a second up and down");
    require(near(far1, 700.0f, 0.1f) && near(far2, 700.0f, 0.1f) && near(far3, 700.0f, 0.1f), "the distance stays");
    float x = 0.0f, z = -700.0f;                              // looking along +z the screen's right is +x (measured in a battle)
    turnAround(x, z, 0.0f, 0.0f, turnFor(push(255), 5, 50.0));
    require(x < 0.0f, "stick right looks to the right: the camera goes to the left side");

    // He runs sideways, then towards the camera: it comes along in the same direction, at the distance the game leaves.
    x = 0.0f, z = -700.0f;
    float angle = 0.0f, far = 0.0f;
    for (int f = 0; f < 60; ++f) {
        const float fromX = 16.0f * float(f), toX = 16.0f * float(f + 1);
        keepDirection(x, z, fromX, 0.0f, toX, 0.0f);
        angle = std::max(angle, std::fabs(std::atan2(toX - x, -z)) * 57.29578f);
        far = std::hypot(x - toX, z);
    }
    require(angle < 0.1f && far > 699.0f && far < 720.0f, "running sideways: the camera keeps its direction");
    x = 0.0f, z = -700.0f;
    keepDirection(x, z, 0.0f, 0.0f, 0.0f, -16.0f);
    require(near(x, 0.0f, 0.01f) && near(z, -700.0f, 0.1f), "running towards the camera: he comes closer");
    keepDirection(x, z, 0.0f, 0.0f, x, z);
    require(near(z, -700.0f, 0.1f), "a camera on the character is left alone");

    // The tilt: the point the view looks at stays in the middle at the same distance, and the limits hold.
    const View game{0.0f, -140.0f, -700.0f, -0.192f};
    const float aimY = game.y + 700.0f * std::tan(0.192f), size = std::hypot(700.0f, aimY - game.y);
    for (const float tilt : {-0.3f, -0.1f, 0.2f, 0.6f}) {
        const View view = tilted(game, 0.0f, 0.0f, tilt);
        require(near(std::hypot(view.z, aimY - view.y), size, 0.5f), "tilted: the same distance");
        require(near(std::atan2(aimY - view.y, -view.z), -view.pitch, 0.001f), "tilted: still looks at the same point");
        require((tilt > 0.0f) == (view.y < game.y), "tilt up: the camera goes up (y grows downwards)");
    }
    require(near(allowedTilt(9.0f, -0.192f) + 0.192f, kHighest, 0.001f) && near(allowedTilt(-9.0f, -0.192f) + 0.192f, kLowest, 0.001f), "the limits up and down");
    require(near(allowedTilt(0.1f, -0.192f), 0.1f, 0.001f), "within the limits the tilt is free");

    uint8_t records[2 * kPlayerRecordSize] = {};
    require(padOf(records, 0) == -1, "no player: no pad");
    records[5] = 1;                                           // one player: camera 0, pad 0
    require(padOf(records, 0) == 0 && padOf(records, 1) == -1, "one player");
    records[7] = 1; records[kPlayerRecordSize + 3] = 1; records[kPlayerRecordSize + 5] = 1; records[kPlayerRecordSize + 7] = 2;
    require(padOf(records, 1) == 0 && padOf(records, 2) == 1 && padOf(records, 0) == -1, "two players: each their own");
    records[3] = 9;
    require(padOf(records, 1) == -1, "a pad that does not exist is refused");

    const auto folder = std::filesystem::temp_directory_path() / ("dw5xl-camera-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "dw5xl.ini";
#ifdef _WIN32
    _putenv_s("PS2X_SETTINGS_FILE", path.string().c_str());
#else
    setenv("PS2X_SETTINGS_FILE", path.string().c_str(), 1);
#endif
    require(savedRightStick(), "on without a settings file");
    std::ofstream(path, std::ios::trunc) << "vsync=on\n";
    require(savedRightStick(), "on with an older file");
    saveRightStick(false);
    require(!savedRightStick(), "off is remembered");
    saveRightStick(true);
    require(savedRightStick(), "on is remembered");
    require(!savedAutoCenter(), "auto-center is off by default");
    saveAutoCenter(true);
    require(savedAutoCenter() && savedRightStick(), "auto-center is remembered, beside the other setting");
    require(savedSpeed() == 100, "camera speed is 100 % by default");
    for (const int percent : {50, 130, 200}) {
        saveSpeed(percent);
        require(savedSpeed() == percent && savedAutoCenter(), "camera speed is remembered, beside the other settings");
    }
    for (const char *wrong : {"40", "210", "105", "fast", "-100", ""}) {
        std::ofstream(path, std::ios::trunc) << "camera_speed=" << wrong << "\n";
        require(savedSpeed() == 100, "a speed the menu cannot show gives the default");
    }
    std::filesystem::remove_all(folder);

    if (!failures) std::puts("right-stick camera: PASS");
    return failures ? 1 : 0;
}
