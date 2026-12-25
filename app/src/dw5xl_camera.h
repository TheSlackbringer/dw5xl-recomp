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
bool autoCenter();                      // the setting; off unless dw5xl.ini says "auto_center_camera=on"
void setAutoCenter(bool on);            // applied and saved
int speed();                            // the setting: percent of the speeds below, 50..200 in steps of 10
void setSpeed(int percent);             // applied and saved

inline bool savedRightStick()
{
    std::string text;
    return !(ps2x::settings::loadText("right_stick_camera", text) && text == "off");
}
inline void saveRightStick(bool on) { ps2x::settings::saveText("right_stick_camera", on ? "on" : "off"); }
inline bool savedAutoCenter()
{
    std::string text;
    return ps2x::settings::loadText("auto_center_camera", text) && text == "on";
}
inline void saveAutoCenter(bool on) { ps2x::settings::saveText("auto_center_camera", on ? "on" : "off"); }

// In dw5xl.ini: "camera_speed". A missing key or a value the menu cannot show gives the default.
constexpr int kSpeedLowest = 50, kSpeedHighest = 200, kSpeedStep = 10, kSpeedDefault = 100;
inline int savedSpeed()
{
    std::string text;
    if (!ps2x::settings::loadText("camera_speed", text)) return kSpeedDefault;
    for (int percent = kSpeedLowest; percent <= kSpeedHighest; percent += kSpeedStep)
        if (text == std::to_string(percent)) return percent;
    return kSpeedDefault;
}
inline void saveSpeed(int percent) { ps2x::settings::saveNumber("camera_speed", uint32_t(percent)); }

constexpr float kDegree = 1.0f / 57.29578f;
constexpr float kDegreesPerSecond = 140.0f;                            // at full stick, sideways, CAMERA SPEED 100% (owner's plays: 120 slow, 160 too fast)
constexpr float kTiltPerSecond = 70.0f;                                // up and down: a much smaller range
constexpr float kLowest = -8.0f * kDegree, kHighest = 50.0f * kDegree; // how far the view looks up / down on the character
constexpr float kDeadZone = 0.25f;                                     // a worn stick rests off its centre

// The stick's push from its byte (0 left or up, 127 or 128 centre, 255 right or down): -1 to 1, 0 in the dead zone.
inline float push(uint8_t stick)
{
    const float x = (float(stick) - 127.5f) / 127.5f, size = std::fabs(x);
    return size <= kDeadZone ? 0.0f : std::copysign((size - kDeadZone) / (1.0f - kDeadZone), x);
}
// The turn in radians after `fields` display fields; the same per second at 50 and 60 fields.
inline float turnFor(float push, uint64_t fields, double fieldsPerSecond, float degreesPerSecond = kDegreesPerSecond)
{
    return push * degreesPerSecond * float(double(fields) / fieldsPerSecond) * kDegree;
}
// Turns the point (x, z) around (centreX, centreZ): a positive turn looks to the right.
inline void turnAround(float &x, float &z, float centreX, float centreZ, float turn)
{
    const float dx = x - centreX, dz = z - centreZ, c = std::cos(turn), s = std::sin(turn);
    x = centreX + dx * c + dz * s;
    z = centreZ - dx * s + dz * c;
}
// The character went from (fromX, fromZ) to (toX, toZ): the camera at (x, z) keeps its direction around him and its new
// distance. The game itself leaves the camera behind, which swings the view around him.
inline void keepDirection(float &x, float &z, float fromX, float fromZ, float toX, float toZ)
{
    const float dx = x - fromX, dz = z - fromZ, was = std::hypot(dx, dz), now = std::hypot(x - toX, z - toZ);
    if (was < 1.0f || now < 1.0f) return;
    x = toX + dx / was * now;
    z = toZ + dz / was * now;
}
// Where the camera stands (y grows downwards) and how far it looks up (the game's angle; negative looks down).
struct View { float x, y, z, pitch; };
// The tilt that is left within the limits, for a view that already looks down by -pitch.
inline float allowedTilt(float tilt, float pitch)
{
    const float low = std::min(kLowest, -pitch), high = std::max(kHighest, -pitch);
    return std::clamp(tilt - pitch, low, high) + pitch;
}
// Moves the view up over the character (tilt > 0) or down, around the point above (centreX, centreZ) that it looks at:
// he keeps his size and his place in the picture.
inline View tilted(const View &from, float centreX, float centreZ, float tilt)
{
    const float dx = from.x - centreX, dz = from.z - centreZ, away = std::hypot(dx, dz), down = -from.pitch;
    if (away < 1.0f) return from;
    const float radius = away / std::cos(down), to = down + tilt, flat = radius * std::cos(to) / away;
    return {centreX + dx * flat, from.y + away * std::tan(down) - radius * std::sin(to), centreZ + dz * flat, -to};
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
