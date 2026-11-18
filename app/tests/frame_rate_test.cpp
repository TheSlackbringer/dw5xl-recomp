// Issue 049, amendment v3.18 (P2.5e): the FRAME RATE row (app/src/dw5xl_frame_rate.h). No game data.
//  F1: the row for 60, 120, 144, 160, 165, 240 and 360 Hz, and 59.94 and 143.98 Hz, is the spec's table; the even
//      steps carry how many refreshes apart they are.
//  F2: the value in use after changing screens is the spec's table; what is saved does not change.
//  F3: `frame_rate=` read and written for every value; an unknown text is refused (the caller then uses 50).
#include "dw5xl_frame_rate.h"
#include "runtime/ps2_fps_text.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace dw5xl::framerate;

namespace
{
    int failures = 0;
    void check(bool ok, const std::string &what)
    {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
        failures += ok ? 0 : 1;
    }

    std::string labels(const std::vector<Value> &values)
    {
        std::string out;
        for (const Value &v : values)
            out += (out.empty() ? "" : " ") + label(v);
        return out;
    }

    std::string divisors(const std::vector<Value> &values)
    {
        std::string out;
        for (const Value &v : values)
            out += (out.empty() ? "" : " ") + std::to_string(v.divisor);
        return out;
    }

    // The value in use on a screen for what is saved, as the row shows it.
    std::string used(const Choice &saved, int screenHz)
    {
        const std::vector<Value> values = row(screenHz);
        const int i = inUse(saved, values);
        return i >= 0 && i < static_cast<int>(values.size()) ? label(values[static_cast<size_t>(i)]) : "(none)";
    }

    Choice number(int hz) { Choice c; c.kind = Kind::Number; c.hz = hz; return c; }
    Choice kind(Kind k) { Choice c; c.kind = k; c.hz = 0; return c; }
}

int main()
{
    // ---- F1: the rows (spec v3.18, "What you see")
    const struct { double hz; const char *labels; const char *divisors; } rows[] = {
        {60.0, "50 60 UNLOCKED", "0 1 0"},
        {120.0, "50 60 120 UNLOCKED", "0 2 1 0"},
        {144.0, "50 60 72 144 UNLOCKED", "0 0 2 1 0"},
        {160.0, "50 60 80 160 UNLOCKED", "0 0 2 1 0"},
        {165.0, "50 60 82 165 UNLOCKED", "0 0 2 1 0"},
        {240.0, "50 60 80 120 240 UNLOCKED", "0 4 3 2 1 0"},
        {360.0, "50 60 90 120 180 360 UNLOCKED", "0 6 4 3 2 1 0"},
        {59.94, "50 60 UNLOCKED", "0 1 0"},
        {143.98, "50 60 72 144 UNLOCKED", "0 0 2 1 0"},
    };
    for (const auto &r : rows) {
        const std::vector<Value> values = row(wholeHz(r.hz));
        char what[160];
        std::snprintf(what, sizeof what, "F1: a %.2f Hz screen's row is %s (got: %s)", r.hz, r.labels, labels(values).c_str());
        check(labels(values) == r.labels, what);
        std::snprintf(what, sizeof what, "F1: on %.2f Hz the values are %s refreshes apart (0: not a whole step; got: %s)", r.hz,
                      r.divisors, divisors(values).c_str());
        check(divisors(values) == r.divisors, what);
    }
    {
        const std::vector<Value> values = row(240);
        check(!values.empty() && values.front().kind == Kind::Number && values.front().hz == kOriginal,
              "F1: the first value is the game's own 50");
        check(!values.empty() && values.back().kind == Kind::Unlocked, "F1: UNLOCKED is the last value");
        check(values.size() >= 2 && values[values.size() - 2].kind == Kind::Screen && values[values.size() - 2].hz == 240,
              "F1: the screen's own rate is the value before UNLOCKED, kept as the screen's (it follows the screen)");
        check(labels(row(wholeHz(0.0))) == labels(row(60)), "F1: a screen whose rate is not known gets a 60 Hz screen's row");
    }

    // ---- F2: changing screens (spec v3.18, the table "Changing screens")
    const struct { Choice saved; const char *laptop, *monitor; } screens[] = {
        {number(50), "50", "50"},
        {number(60), "60", "60"},
        {kind(Kind::Screen), "240", "144"},
        {kind(Kind::Unlocked), "UNLOCKED", "UNLOCKED"},
        {number(80), "80", "72"},
        {number(120), "120", "72"},
    };
    for (const auto &s : screens) {
        const std::string name = text(s.saved).empty() ? "(no text)" : text(s.saved);
        const std::string a = used(s.saved, 240), b = used(s.saved, 144), c = used(s.saved, 240);
        check(a == s.laptop && b == s.monitor && c == s.laptop,
              "F2: saved " + name + ": the laptop (240 Hz) " + s.laptop + ", a 144 Hz monitor " + s.monitor + ", back on the laptop " +
                  s.laptop + " (got " + a + ", " + b + ", " + c + ")");
    }
    check(used(number(82), 240) == "80", "F2: 82 chosen on a 165 Hz screen gives 80 on a 240 Hz screen (the highest under it)");
    check(used(number(30), 240) == "50", "F2: a saved number under 50 gives 50");
    check(used(kind(Kind::Screen), 60) == "60", "F2: the screen's rate on a 60 Hz screen is its 60");

    // ---- choosing a value saves what follows the screen
    {
        const std::vector<Value> values = row(240);
        bool ok = values.size() == 6;
        if (ok) {
            ok = choiceOf(values[0]) == number(50) && choiceOf(values[2]) == number(80) && choiceOf(values[4]) == kind(Kind::Screen) &&
                 choiceOf(values[5]) == kind(Kind::Unlocked);
            for (size_t i = 0; i < values.size(); ++i)
                ok = ok && inUse(choiceOf(values[i]), values) == static_cast<int>(i);
        }
        check(ok, "choosing a value saves 50 and numbers as numbers, the screen's rate as `screen`, UNLOCKED as `unlocked`; "
                  "each saved choice is the value in use again");
    }

    // ---- F3: the settings file's text
    const struct { Choice choice; const char *text; } texts[] = {
        {number(50), "50"}, {number(60), "60"}, {number(80), "80"}, {number(72), "72"},
        {kind(Kind::Screen), "screen"}, {kind(Kind::Unlocked), "unlocked"},
    };
    for (const auto &t : texts) {
        Choice back;
        const bool read = parse(t.text, back);
        check(text(t.choice) == t.text && read && back == t.choice,
              std::string("F3: frame_rate=") + t.text + " written and read back");
    }
    {
        Choice c;
        check(parse(" Unlocked ", c) && c == kind(Kind::Unlocked), "F3: spaces and capitals are read (\" Unlocked \")");
        const char *bad[] = {"", "fast", "0", "-60", "12x", "screen2"};
        bool refused = true;
        for (const char *b : bad) {
            Choice out = number(77);
            refused = refused && !parse(b, out);
        }
        check(refused, "F3: unknown texts are refused (\"\", fast, 0, -60, 12x, screen2): the caller uses 50");
    }

    // (G: the time line with a set rate, v3.18 step 4: taken out with amendment v3.20 on 2026-11-18; the loop's
    // frame limiter is checked in display_clock_test.)

    // ---- F5: the FPS line's first figure (runtime/ps2_fps_text.h)
    {
        const struct { float pictures, game; bool inBetween; const char *text; } lines[] = {
            {120.0f, 50.0f, true, "FPS: 120 (game 50)"},
            {86.4f, 50.0f, true, "FPS: 86 (game 50)"},
            {50.0f, 50.0f, false, "FPS: 50"},
            {0.0f, 49.6f, false, "FPS: 50"},
        };
        for (const auto &l : lines) {
            const std::string got = ps2x::fpsFigure(l.pictures, l.game, l.inBetween);
            check(got == l.text, std::string("F5: the FPS line reads \"") + l.text + "\" (got \"" + got + "\")");
        }
    }

    std::printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
