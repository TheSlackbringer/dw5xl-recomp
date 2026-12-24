#pragma once
// Issue 040: the right stick turns the battle camera around the player's character (PC SETTINGS -> CONTROLS).
#include "runtime/ps2_settings.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace dw5xl::camera {
bool rightStick();                      // the setting; on unless dw5xl.ini says "right_stick_camera=off"
void setRightStick(bool on);            // applied and saved

inline bool savedRightStick()
{
    std::string text;
    return !(ps2x::settings::loadText("right_stick_camera", text) && text == "off");
}
inline void saveRightStick(bool on) { ps2x::settings::saveText("right_stick_camera", on ? "on" : "off"); }

constexpr float kDegreesPerSecond = 120.0f;                            // at full stick
constexpr float kDeadZone = 0.25f;                                     // a worn stick rests off its centre

// The stick's sideways push from its byte (0 left, 127 or 128 centre, 255 right): -1 to 1, 0 in the dead zone.
inline float push(uint8_t stick)
{
    const float x = (float(stick) - 127.5f) / 127.5f, size = std::fabs(x);
    return size <= kDeadZone ? 0.0f : std::copysign((size - kDeadZone) / (1.0f - kDeadZone), x);
}
// The turn in radians after `fields` display fields; the same per second at 50 and 60 fields.
inline float turnFor(float push, uint64_t fields, double fieldsPerSecond)
{
    return push * kDegreesPerSecond * float(double(fields) / fieldsPerSecond) / 57.29578f;
}
// Turns the point (x, z) around (centreX, centreZ): a positive turn looks to the right.
inline void turnAround(float &x, float &z, float centreX, float centreZ, float turn)
{
    const float dx = x - centreX, dz = z - centreZ, c = std::cos(turn), s = std::sin(turn);
    x = centreX + dx * c + dz * s;
    z = centreZ - dx * s + dz * c;
}
// The game keeps two player records of 0x28 bytes: +3 the player's pad, +5 in use, +7 their camera. The pad that
// belongs to a camera, or -1.
constexpr uint32_t kPlayerRecords = 2, kPlayerRecordSize = 0x28;
inline int padOf(const uint8_t *records, uint32_t camera)
{
    for (uint32_t i = 0; i < kPlayerRecords; ++i, records += kPlayerRecordSize)
        if (records[5] && records[7] == camera) return records[3] < 2 ? int(records[3]) : -1;
    return -1;
}
} // namespace dw5xl::camera
