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

    // ---- G: the time line with a set rate (v3.18, step 4): a value's grid and how many pictures a frame
    {
        using dw5xl::smooth::Display;
        using dw5xl::smooth::Picture;
        using dw5xl::smooth::TimeLine;
        const auto near = [](double a, double b) { return std::fabs(a - b) < 1e-6; };
        const auto fixedAt = [](double hz) { Display d; d.follows = false; d.period = 1000.0 / hz; d.origin = 3.0; return d; };
        const auto following = [](double topHz) { Display d; d.follows = true; d.period = topHz > 0.0 ? 1000.0 / topHz : 0.0; return d; };
        const auto valueOf = [](int screenHz, const char *text) {
            for (const Value &v : row(screenHz))
                if (label(v) == text) return v;
            return Value{};
        };
        // The pictures a line asks for over `frames` game frames of 20 ms (a line's first frame gets none).
        const auto pictures = [](const Grid &g, int perFrame, int step, int frames) {
            TimeLine line;
            line.setStep(step);
            line.setPerFrame(perFrame);
            std::vector<Picture> all, out;
            for (int f = 1; f <= frames; ++f) {
                out.clear();
                line.frame(static_cast<uint32_t>(f), 1000.0 + 20.0 * f, 20.0, g.display, out);
                all.insert(all.end(), out.begin(), out.end());
            }
            return all;
        };
        const auto gaps = [](const std::vector<Picture> &ps, double &least, double &most) {
            least = 1e9;
            most = 0.0;
            for (size_t i = 1; i < ps.size(); ++i) {
                least = std::min(least, ps[i].at - ps[i - 1].at);
                most = std::max(most, ps[i].at - ps[i - 1].at);
            }
        };
        double least = 0.0, most = 0.0;

        // G1: 80 on a fixed 240 Hz display: the display itself, a step of 3 refreshes at the least
        {
            const Grid g = gridFor(valueOf(240, "80"), fixedAt(240.0), 20.0);
            check(g.on && !g.display.follows && near(g.display.period, 1000.0 / 240.0) && near(g.display.origin, 3.0) &&
                      g.smallest == 3 && g.most == 2,
                  "G1: 80 on a fixed 240 Hz display: that display, every third refresh at the least, 2 in-between pictures "
                  "a frame at most");
            TimeLine line;
            std::vector<Picture> out;
            line.frame(1u, 1020.0, 20.0, fixedAt(240.0), out);
            const int step = dw5xl::smooth::stepFor(line, 2u, 1040.0, 20.0, fixedAt(240.0), 5, 5, g.smallest);
            check(step == 3, "G1: where five pictures would fit, the step is still 3 refreshes (got " + std::to_string(step) + ")");
            gaps(pictures(g, 0, 3, 6), least, most);
            check(near(least, 12.5) && near(most, 12.5), "G1: the pictures are 12.5 ms apart, 80 a second");
        }
        // G2: 120 on a display that follows the window (top 240): a grid of 120 places a second
        {
            const Grid g = gridFor(valueOf(240, "120"), following(240.0), 20.0);
            check(g.on && !g.display.follows && near(g.display.period, 1000.0 / 120.0) && g.smallest == 1 && g.most == 3,
                  "G2: 120 on a display that follows the window: a grid of 120 places a second, 3 in-between pictures a "
                  "frame at most");
            const std::vector<Picture> ps = pictures(g, 0, 1, 8);
            gaps(ps, least, most);
            check(ps.size() >= 8u && least > 1000.0 / 120.0 - 1e-6 && most < 1000.0 / 120.0 + 1e-6,
                  "G2: every two pictures 8.33 ms apart, none closer (" + std::to_string(ps.size()) + " pictures, " +
                      std::to_string(least) + " to " + std::to_string(most) + " ms)");
        }
        // G3: 60 on a fixed 144 Hz display (not a whole step): a grid of 60 places a second from the display's refresh 0
        {
            const Grid g = gridFor(valueOf(144, "60"), fixedAt(144.0), 20.0);
            check(g.on && !g.display.follows && near(g.display.period, 1000.0 / 60.0) && near(g.display.origin, 3.0) &&
                      g.smallest == 1 && g.most == 2,
                  "G3: 60 on a fixed 144 Hz display: a grid of 60 places a second from the display's refresh 0");
            gaps(pictures(g, 0, 1, 8), least, most);
            check(near(least, 1000.0 / 60.0) && near(most, 1000.0 / 60.0), "G3: the pictures are 16.67 ms apart, 60 a second");
        }
        // G4: the screen's rate on a fixed 240 Hz display: the display as it is
        {
            const Grid g = gridFor(valueOf(240, "240"), fixedAt(240.0), 20.0);
            check(g.on && !g.display.follows && near(g.display.period, 1000.0 / 240.0) && g.smallest == 1 && g.most == 5,
                  "G4: the screen's rate on a fixed 240 Hz display: that display, every refresh, 5 a frame at most");
        }
        // G5: UNLOCKED: on a fixed-rate display its rate; on one that follows the window no limit by the display
        {
            const Grid fixed = gridFor(valueOf(240, "UNLOCKED"), fixedAt(240.0), 20.0);
            check(fixed.on && !fixed.display.follows && near(fixed.display.period, 1000.0 / 240.0) && fixed.smallest == 1 && fixed.most == 5,
                  "G5: UNLOCKED on a fixed 240 Hz display (VSYNC on): the screen's rate");
            const Grid free = gridFor(valueOf(120, "UNLOCKED"), following(120.0), 20.0);
            check(free.on && free.display.follows && free.display.period == 0.0 && free.most == kMostUnlocked,
                  "G5: UNLOCKED on a display that follows the window (VSYNC off, top 120): no top rate, 9 in-between "
                  "pictures a frame at most");
            const std::vector<Picture> ps = pictures(free, kMostUnlocked, 1, 4);
            check(ps.size() == static_cast<size_t>(3 * kMostUnlocked),
                  "G5: then the line asks for 9 in-between pictures a frame, above the display's 120 a second (got " +
                      std::to_string(ps.size()) + " in 3 frames)");
        }
        // G6: 50 is the game's own rate: off
        {
            const Grid g = gridFor(valueOf(240, "50"), fixedAt(240.0), 20.0);
            check(!g.on && g.most == 0, "G6: 50: no in-between pictures");
        }
    }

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
