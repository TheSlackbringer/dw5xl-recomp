// Issue 049, amendment v3.18 (P2.5e): the FRAME RATE row's rules (dw5xl_frame_rate.h).
#include "dw5xl_frame_rate.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace dw5xl::framerate {
namespace {
constexpr int kAlways60 = 60;

Value number(int hz, int divisor) { Value v; v.kind = Kind::Number; v.hz = hz; v.divisor = divisor; return v; }
}

int wholeHz(double hz)
{
    return hz > 0.0 ? static_cast<int>(std::lround(hz)) : 0;
}

std::vector<Value> row(int screenHz)
{
    if (screenHz <= 0)
        screenHz = kAlways60;                         // not known: as a 60 Hz screen
    std::vector<Value> values;
    values.push_back(number(kOriginal, 0));           // the game's own: no in-between pictures
    // 60 always (the owner, 2026-11-17); a whole step where it divides the screen's rate
    values.push_back(number(kAlways60, screenHz % kAlways60 == 0 ? screenHz / kAlways60 : 0));
    // the screen's rate divided by 4, 3 and 2 where that is above 60 (shown in whole hertz, rounded down: 165 / 2 = 82)
    for (const int d : {4, 3, 2}) {
        const double hz = static_cast<double>(screenHz) / d;
        if (hz > kAlways60 + 1e-9)
            values.push_back(number(static_cast<int>(std::floor(hz)), d));
    }
    if (screenHz > kAlways60) {                       // the screen's own rate (a 60 Hz screen's is the 60 above)
        Value screen; screen.kind = Kind::Screen; screen.hz = screenHz; screen.divisor = 1;
        values.push_back(screen);
    }
    Value unlocked; unlocked.kind = Kind::Unlocked; unlocked.hz = 0; unlocked.divisor = 0;
    values.push_back(unlocked);
    return values;
}

int inUse(const Choice &saved, const std::vector<Value> &values)
{
    if (values.empty())
        return -1;
    const int last = static_cast<int>(values.size()) - 1;
    if (saved.kind == Kind::Unlocked)
        return values[static_cast<size_t>(last)].kind == Kind::Unlocked ? last : -1;
    if (saved.kind == Kind::Screen) {
        for (int i = 0; i <= last; ++i)
            if (values[static_cast<size_t>(i)].kind == Kind::Screen)
                return i;
    }
    // a number, or the screen's rate where the row has no value of its own for it (a 60 Hz screen): the highest
    // value of the row at or under it; under 50, the game's own 50
    int screenHz = 0;
    for (const Value &v : values)
        if (v.kind == Kind::Screen)
            screenHz = v.hz;
    const int want = saved.kind == Kind::Number ? saved.hz : (screenHz > 0 ? screenHz : kAlways60);
    int best = 0;
    for (int i = 0; i <= last; ++i) {
        const Value &v = values[static_cast<size_t>(i)];
        if (v.kind != Kind::Unlocked && v.hz <= want)
            best = i;
    }
    return best;
}

Choice choiceOf(const Value &value)
{
    Choice c;
    c.kind = value.kind;
    c.hz = value.kind == Kind::Number ? value.hz : 0;
    return c;
}

std::string text(const Choice &choice)
{
    switch (choice.kind) {
    case Kind::Screen: return "screen";
    case Kind::Unlocked: return "unlocked";
    case Kind::Number: break;
    }
    return std::to_string(choice.hz);
}

bool parse(const std::string &in, Choice &out)
{
    size_t b = 0, e = in.size();
    while (b < e && std::isspace(static_cast<unsigned char>(in[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(in[e - 1]))) --e;
    std::string t;
    for (size_t i = b; i < e; ++i)
        t += static_cast<char>(std::tolower(static_cast<unsigned char>(in[i])));
    if (t == "screen") { out.kind = Kind::Screen; out.hz = 0; return true; }
    if (t == "unlocked") { out.kind = Kind::Unlocked; out.hz = 0; return true; }
    if (t.empty() || t.size() > 4 || !std::all_of(t.begin(), t.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    const int hz = std::stoi(t);
    if (hz <= 0)
        return false;
    out.kind = Kind::Number;
    out.hz = hz;
    return true;
}

std::string label(const Value &value)
{
    return value.kind == Kind::Unlocked ? std::string("UNLOCKED") : std::to_string(value.hz);
}
}
