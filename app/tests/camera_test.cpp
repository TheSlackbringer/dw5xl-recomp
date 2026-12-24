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
    require(near(pal, 120.0f, 0.5f) && near(us, pal, 0.5f) && near(slow, pal, 0.5f), "120 degrees a second on PAL, US and in a slow battle");
    require(near(far1, 700.0f, 0.1f) && near(far2, 700.0f, 0.1f) && near(far3, 700.0f, 0.1f), "the distance stays");
    float x = 0.0f, z = -700.0f;                              // looking along +z the screen's right is +x (measured in a battle)
    turnAround(x, z, 0.0f, 0.0f, turnFor(push(255), 5, 50.0));
    require(x < 0.0f, "stick right looks to the right: the camera goes to the left side");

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
    std::filesystem::remove_all(folder);

    if (!failures) std::puts("right-stick camera: PASS");
    return failures ? 1 : 0;
}
