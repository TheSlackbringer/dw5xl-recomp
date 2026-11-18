// Issue 049 Part 2, amendment v3.5: the time line of the in-between pictures (app/src/dw5xl_smooth_time.h).
// No game data and no clock: frame instants and display refreshes are made up here.
//  - fixed-rate displays (60, 120, 144, 240 Hz): every refresh of the step gets exactly one picture, made for that
//    refresh; the screen shows game time one frame plus the head start behind, on one straight line;
//  - a refresh exactly on a game frame is the game's own drawing (t = 1);
//  - a display that follows the window: an even cadence of our own, not faster than its top rate;
//  - a missed field, frames steadily two fields long, and the way back;
//  - the head start moves by at most 0.5 % of elapsed time.
#include "dw5xl_smooth_time.h"

#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace dw5xl::smooth;

namespace
{
    int failures = 0;
    void check(bool ok, const std::string &what)
    {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
        failures += ok ? 0 : 1;
    }

    constexpr double kField = 20.0;

    struct Run
    {
        std::map<uint32_t, double> instants; // frame -> instant
        std::vector<Picture> pictures;
        std::vector<double> voidFrom;        // per frame() call
        double content(const Picture &p) const
        {
            const double before = instants.at(p.frame - 1u), now = instants.at(p.frame);
            return before + p.t * (now - before);
        }
    };

    // Frames 0..count-1; `fieldsOf(n)` = how many fields frame n came after frame n-1.
    template <typename Fields>
    Run play(TimeLine &line, const Display &display, uint32_t count, Fields fieldsOf, double first = 1000.0)
    {
        Run run;
        double instant = first;
        for (uint32_t n = 0; n < count; ++n)
        {
            if (n > 0)
                instant += kField * fieldsOf(n);
            run.instants[n] = instant;
            run.voidFrom.push_back(line.frame(n, instant, kField, display, run.pictures));
        }
        return run;
    }

    struct Line { double delayLow = 1e9, delayHigh = -1e9, stepError = 0.0; bool tOk = true; };
    Line measure(const Run &run, size_t from = 0)
    {
        Line m;
        for (size_t i = from; i < run.pictures.size(); ++i)
        {
            const Picture &p = run.pictures[i];
            const double delay = p.at - run.content(p);
            m.delayLow = std::min(m.delayLow, delay);
            m.delayHigh = std::max(m.delayHigh, delay);
            m.tOk = m.tOk && p.t > 0.0 && p.t <= 1.0;
            if (i > from)
            {
                const Picture &q = run.pictures[i - 1];
                m.stepError = std::max(m.stepError, std::fabs((run.content(p) - run.content(q)) - (p.at - q.at)));
            }
        }
        return m;
    }
}

int main()
{
    const auto oneField = [](uint32_t) { return 1; };

    // Fixed-rate displays, the game at 50 frames a second, a head start of 5 ms.
    for (const double hz : {60.0, 120.0, 144.0, 240.0})
    {
        TimeLine line;
        line.setHeadStart(5.0);
        Display display;
        display.period = 1000.0 / hz;
        display.origin = 3.0;
        const Run run = play(line, display, 150, oneField);
        bool everyRefresh = !run.pictures.empty();
        for (size_t i = 1; i < run.pictures.size(); ++i)
            everyRefresh = everyRefresh && run.pictures[i].refresh == run.pictures[i - 1].refresh + 1;
        bool onRefresh = true;
        for (const Picture &p : run.pictures)
            onRefresh = onRefresh && std::fabs(p.at - (display.origin + static_cast<double>(p.refresh) * display.period)) < 1e-9;
        const Line m = measure(run);
        const double expected = 149.0 * kField / display.period;
        char name[160];
        std::snprintf(name, sizeof(name), "%.0f Hz: every refresh gets exactly one picture, made for its instant (%zu pictures)", hz,
                      run.pictures.size());
        check(everyRefresh && onRefresh && std::fabs(static_cast<double>(run.pictures.size()) - expected) <= 1.0, name);
        std::snprintf(name, sizeof(name), "%.0f Hz: the screen is one frame plus the head start behind (25 ms), on a straight line", hz);
        check(m.tOk && std::fabs(m.delayLow - 25.0) < 1e-6 && std::fabs(m.delayHigh - 25.0) < 1e-6 && m.stepError < 1e-6, name);
    }

    // Every second refresh of a 240 Hz display: evenly spaced, the same refreshes throughout.
    {
        TimeLine line;
        line.setHeadStart(5.0);
        line.setStep(2);
        Display display;
        display.period = 1000.0 / 240.0;
        const Run run = play(line, display, 150, oneField);
        bool even = run.pictures.size() > 300;
        for (size_t i = 1; i < run.pictures.size(); ++i)
            even = even && run.pictures[i].refresh == run.pictures[i - 1].refresh + 2;
        const Line m = measure(run);
        check(even && std::fabs(m.delayLow - 25.0) < 1e-6 && std::fabs(m.delayHigh - 25.0) < 1e-6,
              "240 Hz, every second refresh: 120 evenly spaced pictures a second on the same line");
    }

    // A refresh exactly on a game frame: the game's own drawing.
    {
        TimeLine line;
        line.setHeadStart(5.0);
        Display display;
        display.period = 10.0;
        display.origin = 1005.0; // refreshes at frame instant + 5, + 15, + 25 ...
        const Run run = play(line, display, 50, oneField);
        size_t own = 0, half = 0;
        for (const Picture &p : run.pictures)
        {
            own += p.own && p.t == 1.0 ? 1u : 0u;
            half += !p.own && std::fabs(p.t - 0.5) < 1e-9 ? 1u : 0u;
        }
        check(run.pictures.size() == 98u && own == 49u && half == 49u,
              "100 Hz in step with the game: per frame one picture half way and one that is the game's own drawing");
    }

    // A display that follows the window.
    {
        // Amendment v3.14: the count is of in-between pictures; the game's own picture between them is the window's.
        TimeLine line;
        line.setHeadStart(5.0);
        line.setPerFrame(1);
        Display display;
        display.follows = true;
        display.period = 1000.0 / 240.0;
        const Run run = play(line, display, 50, oneField);
        bool cadence = run.pictures.size() == 49u;
        for (size_t i = 1; i < run.pictures.size(); ++i)
            cadence = cadence && std::fabs(run.pictures[i].at - run.pictures[i - 1].at - 20.0) < 1e-6;
        size_t own = 0;
        bool halfWay = true;
        for (const Picture &p : run.pictures)
        {
            own += p.own ? 1u : 0u;
            halfWay = halfWay && std::fabs(p.t - 0.5) < 1e-9;
        }
        const Line m = measure(run);
        check(cadence && own == 0u && halfWay && run.pictures.front().refresh == -1 && std::fabs(m.delayLow - 25.0) < 1e-6 &&
                  std::fabs(m.delayHigh - 25.0) < 1e-6,
              "a following display, one in-between picture a frame: half way between two of the game's own, 20 ms apart, none of them the game's own drawing");

        TimeLine three;
        three.setPerFrame(3);
        const Run quarter = play(three, display, 20, oneField);
        bool quarters = quarter.pictures.size() == 57u;
        for (size_t i = 0; i < quarter.pictures.size(); ++i)
            quarters = quarters && std::fabs(quarter.pictures[i].t - 0.25 * static_cast<double>(i % 3u + 1u)) < 1e-9;
        check(quarters, "a following display, three in-between pictures a frame: at a quarter, a half and three quarters");

        TimeLine capped;
        capped.setPerFrame(3);
        display.period = 8.0; // a top rate of 125 Hz: with the game's own picture two fit a frame, so one in-between
        const Run slow = play(capped, display, 20, oneField);
        check(slow.pictures.size() == 19u, "a following display is not asked for more pictures than its top rate shows");

        TimeLine none;
        none.setPerFrame(0);
        display.period = 1000.0 / 240.0;
        check(play(none, display, 20, oneField).pictures.empty(), "a following display with no in-between pictures asked for: none");
    }

    // The game misses one field (frame 10 comes after two fields).
    {
        TimeLine line;
        line.setHeadStart(5.0);
        Display display;
        display.period = 1000.0 / 60.0;
        const Run run = play(line, display, 40, [](uint32_t n) { return n == 10 ? 2 : 1; });
        const double gapFrom = run.instants.at(9) + 25.0, gapTo = run.instants.at(10) + 5.0;
        bool gapEmpty = true, pattern = true;
        for (size_t i = 0; i < run.pictures.size(); ++i)
        {
            const Picture &p = run.pictures[i];
            gapEmpty = gapEmpty && !(p.at > gapFrom + 1e-6 && p.at <= gapTo + 1e-6);
            if (i > 0)
                pattern = pattern && p.refresh > run.pictures[i - 1].refresh;
        }
        size_t after = 0;
        while (after < run.pictures.size() && run.pictures[after].frame < 11u)
            ++after;
        const Line m = measure(run, after);
        bool noVoid = true;
        for (double v : run.voidFrom)
            noVoid = noVoid && v < 0.0;
        check(gapEmpty && pattern && noVoid, "a missed field: nothing is made for it (the last picture stays)");
        check(std::fabs(m.delayLow - 25.0) < 1e-6 && std::fabs(m.delayHigh - 25.0) < 1e-6 && m.stepError < 1e-6,
              "after the missed field the line goes on as before");
    }

    // The game runs steadily at two fields per frame from frame 10, and at one again from frame 30.
    {
        TimeLine line;
        line.setHeadStart(5.0);
        Display display;
        display.period = 1000.0 / 60.0;
        const Run run = play(line, display, 60, [](uint32_t n) { return n >= 10 && n < 30 ? 2 : 1; });
        size_t from = 0, to = 0;
        for (size_t i = 0; i < run.pictures.size(); ++i)
        {
            if (run.pictures[i].frame < 12u)
                from = i + 1;
            if (run.pictures[i].frame < 30u)
                to = i + 1;
        }
        bool everyRefresh = to > from + 20;
        double low = 1e9, high = -1e9;
        for (size_t i = from; i < to; ++i)
        {
            if (i > from)
                everyRefresh = everyRefresh && run.pictures[i].refresh == run.pictures[i - 1].refresh + 1;
            const double delay = run.pictures[i].at - run.content(run.pictures[i]);
            low = std::min(low, delay);
            high = std::max(high, delay);
        }
        check(everyRefresh && std::fabs(low - 45.0) < 1e-6 && std::fabs(high - 45.0) < 1e-6,
              "frames steadily two fields long: their pictures are spread over two fields, every refresh used");
        size_t moved = 0;
        for (uint32_t n = 0; n < 60; ++n)
            moved += run.voidFrom[n] >= 0.0 ? 1u : 0u;
        check(moved == 1u && std::fabs(run.voidFrom[30] - (run.instants.at(30) + 5.0)) < 1e-9,
              "the first frame that comes sooner again: the line moves on to it (earlier pictures are void from there)");
        size_t tail = 0;
        while (tail < run.pictures.size() && run.pictures[tail].frame < 32u)
            ++tail;
        const Line m = measure(run, tail);
        check(std::fabs(m.delayLow - 25.0) < 1e-6 && std::fabs(m.delayHigh - 25.0) < 1e-6 && m.stepError < 1e-6,
              "and from then on the line is one field plus the head start behind again");
    }

    // The head start changes: slowly.
    {
        TimeLine line;
        line.setHeadStart(5.0);
        Display display;
        display.period = 1000.0 / 240.0;
        Run run;
        double instant = 1000.0, largest = 0.0, last = 5.0;
        for (uint32_t n = 0; n < 120; ++n)
        {
            if (n == 50)
                line.setHeadStart(8.0);
            if (n > 0)
                instant += kField;
            run.instants[n] = instant;
            line.frame(n, instant, kField, display, run.pictures);
            if (n > 0)
            {
                largest = std::max(largest, std::fabs(line.headStart() - last));
                last = line.headStart();
            }
        }
        const Line m = measure(run);
        check(std::fabs(line.headStart() - 8.0) < 1e-9 && largest <= TimeLine::kHeadStartRate * kField + 1e-9,
              "the head start moves by at most 0.5 % of elapsed time (0.1 ms per 20 ms frame)");
        bool everyRefresh = true;
        for (size_t i = 1; i < run.pictures.size(); ++i)
            everyRefresh = everyRefresh && run.pictures[i].refresh == run.pictures[i - 1].refresh + 1;
        check(everyRefresh && m.stepError < 0.2 && std::fabs(m.delayLow - 25.0) < 1e-6 && std::fabs(m.delayHigh - 28.0) < 1e-6,
              "while it moves every refresh still gets its picture and the line bends by less than 0.2 ms per step");
    }

    // A break in the frames: the line starts again.
    {
        TimeLine line;
        line.setHeadStart(5.0);
        Display display;
        display.period = 1000.0 / 60.0;
        std::vector<Picture> pictures;
        line.frame(0, 1000.0, kField, display, pictures);
        line.frame(1, 1020.0, kField, display, pictures);
        const size_t before = pictures.size();
        const double moved = line.frame(5, 1100.0, kField, display, pictures);
        const size_t atBreak = pictures.size();
        line.frame(6, 1120.0, kField, display, pictures);
        check(before > 0u && atBreak == before && moved < 0.0 && pictures.size() > atBreak && pictures.back().frame == 6u,
              "frames that do not follow one another: no picture across the break, the line starts again");
    }

    // A head start below zero (amendment v3.6): pictures ready before their frame's field begins.
    {
        TimeLine line;
        line.setHeadStart(-5.0);
        Display display;
        display.period = 1000.0 / 60.0;
        const Run run = play(line, display, 100, oneField);
        const Line m = measure(run);
        bool everyRefresh = !run.pictures.empty();
        for (size_t i = 1; i < run.pictures.size(); ++i)
            everyRefresh = everyRefresh && run.pictures[i].refresh == run.pictures[i - 1].refresh + 1;
        check(everyRefresh && std::fabs(m.delayLow - 15.0) < 1e-6 && std::fabs(m.delayHigh - 15.0) < 1e-6 && m.stepError < 1e-6,
              "a head start of -5 ms: the screen is 15 ms behind the game, less than one game frame");

        TimeLine atOnce;
        atOnce.setHeadStart(2.0);
        std::vector<Picture> pictures;
        atOnce.frame(0, 1000.0, kField, display, pictures);
        atOnce.frame(1, 1020.0, kField, display, pictures);
        atOnce.setHeadStart(12.0, true);
        atOnce.frame(2, 1040.0, kField, display, pictures);
        check(std::fabs(atOnce.headStart() - 12.0) < 1e-9, "the first measurements of a session are taken at once");
    }

    // The head start this PC needs (amendment v3.8, change 2, approved 2026-11-12): what pictures needed in two
    // separate moments, or in ten frames, of the last five seconds. What only one moment needed is not followed.
    // (Until v3.8: the largest need of the last five seconds. The checks of that rule are replaced by these.)
    {
        HeadStartMeter meter;
        check(!meter.measured() && meter.warmingUp() && meter.wanted() == 0.0, "no picture yet: nothing measured");
        meter.add(1000.0, 1u, 8.0, -6.0);  // too late by 6 ms with a head start of 8: needs 14
        check(meter.measured() && meter.warmingUp() && std::fabs(meter.wanted() - 14.0) < 1e-9,
              "the first picture was 6 ms late with a head start of 8 ms: it asks for 14 ms, and nothing else is known yet");
        meter.add(1020.0, 2u, 14.0, 2.0);  // the frame right after it: needs 12
        check(meter.warmingUp() && std::fabs(meter.wanted() - 14.0) < 1e-9,
              "frames in a row are one moment: while nothing was needed twice, the largest need counts");
        meter.add(1600.0, 3u, 14.0, 1.0);
        check(!meter.warmingUp(), "after half a second of measurements the warm-up is over");
    }
    {
        // One picture per game frame, a frame every 20 ms. The steady case: every fifth frame's picture falls just
        // after its frame's start and needs 3 ms, the others 1 ms.
        struct Feed
        {
            HeadStartMeter meter;
            double ms = 1000.0;
            uint32_t frame = 0;
            void picture(double need)
            {
                meter.add(ms, frame, need + 1.0, 1.0);
            }
            void frames(int count, double need = -1.0)
            {
                for (int i = 0; i < count; ++i)
                {
                    ++frame;
                    ms += kField;
                    picture(need >= 0.0 ? need : frame % 5u == 0u ? 3.0 : 1.0);
                }
            }
            bool wants(double head) const { return std::fabs(meter.wanted() - head) < 1e-9; }
        };
        Feed a;
        a.frames(100);
        check(a.wants(3.0), "what pictures need again and again is followed (every fifth frame needs 3 ms: 3 ms)");
        a.frames(3, 8.0);                  // one slow moment, three frames long: 8 ms
        const bool atOnce = a.wants(3.0);
        a.frames(22);
        check(atOnce && a.wants(3.0), "one slow moment does not move the head start (three frames needed 8 ms: still 3 ms)");
        a.frames(1, 7.0);                  // a second moment, half a second later: 7 ms
        check(a.wants(7.0), "what two separate moments needed is followed (8 ms, then 7 ms: 7 ms)");
        a.frames(230);                     // 4.6 s on: the first moment is older than five seconds, the second is not
        const bool oneLeft = a.wants(3.0);
        a.frames(40);
        check(oneLeft && a.wants(3.0), "when a moment is older than five seconds the head start comes back (3 ms again)");

        Feed b;
        b.frames(100);
        b.frames(9, 6.0);                  // the scene got heavier: frame after frame needs 6 ms
        const bool nine = b.wants(3.0);
        b.frames(1, 6.0);
        check(nine && b.wants(6.0), "ten frames that needed more are followed, also in one moment (nine: not yet; the tenth: 6 ms)");
        b.frames(260);
        check(b.wants(3.0), "and five seconds after the heavier stretch the head start is back at 3 ms");

        // A frame's need is the largest of its pictures'.
        Feed c;
        c.frames(1, 2.0);
        c.picture(5.0);                    // a second picture of the same frame needed 5 ms
        c.frames(3, 1.0);
        c.frames(1, 4.0);
        c.picture(1.0);
        check(c.wants(4.0), "a frame with several pictures counts once, with the largest need (5 ms, later 4 ms: 4 ms)");
    }

    // Amendment v3.17 (approved 2026-11-17): how many in-between pictures a frame gets is decided for every frame from
    // the measured times alone, the RT64 way (FrameBudget). The tests of the count's lasting state of v3.14 to v3.16
    // (raises on evidence, lowerings on lost pictures, failed-raise memory, scenes, growth figures, measuring
    // pictures, steps by average) went with it; the work log of 2026-11-17 lists them.
    constexpr double k240 = 1000.0 / 240.0, k120 = 1000.0 / 120.0, k60 = 1000.0 / 60.0;
    // One game frame: what was measured in it, then the decision.
    const auto frameWith = [](FrameBudget &b, double own, double picture, int pictures = 1) {
        if (own >= 0.0)
            b.cardOwn(own);
        for (int i = 0; i < pictures; ++i)
            b.cardPicture(picture);
        return b.decide();
    };
    {
        // Straight for the display's rate: nothing measured yet.
        FrameBudget follows, fixed240, fixed60, slowDisplay, limited;
        follows.configure(true, k240, kField, 5);
        check(follows.decide() == 3 && follows.perFrame() == 3 && follows.mostPictures() == 3 && follows.why() == FrameBudget::Why::Display,
              "v3.17: a following 240 Hz display gets three in-between pictures a frame from the first frame (four with the game's own: its top rate allows no fifth)");
        fixed240.configure(false, k240, kField, 5);
        check(fixed240.decide() == 5, "v3.17: a fixed 240 Hz display: a picture for every refresh (a frame's stretch holds up to five)");
        fixed60.configure(false, k60, kField, 5);
        check(fixed60.decide() == 2, "v3.17: a fixed 60 Hz display: every refresh, at most two of a frame");
        slowDisplay.configure(true, k60, kField, 5);
        bool none = true;
        for (int i = 0; i < 30; ++i)
            none = slowDisplay.decide() == 0 && none;
        check(none && !slowDisplay.on(), "v3.17: a following display whose top rate is 60 gets none, every frame (one in-between picture would make 100 a second)");
        limited.configure(true, k240, kField, 2);
        check(limited.decide() == 2, "v3.17: never more than the caller's own limit");
    }
    {
        // As many as fit by the measured times: the pictures' device, the graphics card, the smaller of the two.
        FrameBudget device;
        device.configure(true, k240, kField, 5);
        device.cost(7.0);
        check(device.decide() == 2 && device.why() == FrameBudget::Why::Device,
              "v3.17: a picture of 7 ms on its device: two (14 of 18 ms)");
        FrameBudget light;
        light.configure(true, k240, kField, 5);
        light.cost(3.0);
        check(frameWith(light, 4.5, 4.6, 2) == 2 && light.why() == FrameBudget::Why::Card,
              "v3.17: the card at 4X, light parts (own 4.5, a picture 4.6 ms): two (13.7 of 18 ms; three would be 18.3)");
        FrameBudget step7;
        step7.configure(true, k240, kField, 5);
        step7.cost(3.0);
        check(frameWith(step7, 4.23, 4.23, 3) == 3,
              "v3.17: the card at its busy clock (own 4.23, a picture 4.23 ms, measured 2026-11-17): three (16.9 of 18 ms)");
        FrameBudget both;
        both.configure(true, k240, kField, 5);
        both.cost(8.0);
        check(frameWith(both, 1.0, 1.2, 3) == 2 && both.why() == FrameBudget::Why::Device,
              "v3.17: the smaller of the two limits (device 8 ms: two; the card: five)");
        FrameBudget small;
        small.configure(true, k240, kField, 5);
        small.cost(3.0);
        check(frameWith(small, 0.6, 0.9, 3) == 3 && small.why() == FrameBudget::Why::Display,
              "v3.17: small times: what the display asks for");
        // None only when the times leave no room for one picture.
        FrameBudget full, one;
        full.configure(true, k240, kField, 5);
        full.cost(3.0);
        check(frameWith(full, 17.0, 2.0, 1) == 0, "v3.17: the game's own drawing 17 ms and a picture 2 ms: no room for one (18 ms): none");
        one.configure(true, k240, kField, 5);
        one.cost(3.0);
        check(frameWith(one, 15.0, 2.9, 1) == 1, "v3.17: own 15 ms and a picture 2.9 ms: room for one: one");
    }
    {
        // R4 with run c's case (2026-11-17, 4X, the display that follows): the count went to none, and the card at its
        // slower clock takes 5.7 ms for the game's own drawing and 6.4 ms for a picture: one fits (12.1 of 18 ms).
        // The next frame starts one, and so does every frame after it. (Today's rule waited for ten clean frames and
        // started a single measuring picture every tenth frame: the count stayed at none from frame 478 to 1,513.)
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(3.0);
        for (int i = 0; i < 12; ++i)
            frameWith(b, 17.5, 6.4, 1);           // a moment in which the card had no room: none
        const bool wasNone = b.pictures() == 0;
        int zeros = 0, first = -1;
        for (int i = 0; i < 20; ++i)
        {
            const int got = frameWith(b, 5.7, -1.0, 0); // no picture measured at none: the last picture time counts
            zeros += got == 0 ? 1 : 0;
            if (first < 0 && got > 0)
                first = i;
        }
        check(wasNone && zeros <= 9 && first >= 0, "v3.17 R4: run c: after none, as the card's own time falls the pictures come back (frames with none: " +
                                                       std::to_string(zeros) + ")");
        // The same with the slower card's times at once: the very next frame.
        FrameBudget c;
        c.configure(true, k240, kField, 5);
        c.cost(3.0);
        for (int i = 0; i < 12; ++i)
            frameWith(c, 17.5, 6.4, 1);
        for (int i = 0; i < 12; ++i)
            c.cardOwn(5.7);                       // ten frames' worth of the slower clock's own drawing at once
        bool every = c.decide() == 1;
        for (int i = 0; i < 20; ++i)
            every = frameWith(c, 5.7, 6.4, 1) == 1 && every;
        check(every, "v3.17 R4: run c's times (own 5.7, a picture 6.4 ms): one in-between picture every frame, the first in the very next frame");
        // R4: after any frame with none, a frame whose times fit gets its pictures: here with the times of the light parts.
        FrameBudget d;
        d.configure(true, k240, kField, 5);
        d.cost(3.0);
        d.trouble(FrameBudget::Why::HeldUp);
        frameWith(d, 17.5, 6.0, 1);
        for (int i = 0; i < FrameBudget::kFrames; ++i)
            d.cardOwn(4.5);
        for (int i = 0; i < FrameBudget::kFrames; ++i)
            d.cardPicture(4.6);
        check(d.decide() == 2, "v3.17 R4: after a frame with none, the first frame whose times fit gets its pictures");
    }
    {
        // One fewer for the next decision only, when the game was held up or its own picture was late.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(3.0);
        const int first = frameWith(b, 4.4, 4.6, 2);
        b.trouble(FrameBudget::Why::HeldUp);
        const int after = frameWith(b, 4.4, 4.6, 2);
        const FrameBudget::Why why = b.why();
        const int next = frameWith(b, 4.4, 4.6, 1);
        check(first == 2 && after == 1 && why == FrameBudget::Why::HeldUp && next == 2,
              "v3.17 fix 3: the game held up: one fewer for the next frame only, then two again");
        b.trouble(FrameBudget::Why::OwnLate);
        b.trouble(FrameBudget::Why::OwnLate);
        b.trouble(FrameBudget::Why::HeldUp);
        const int once = frameWith(b, 4.4, 4.6, 2);
        check(once == 1 && b.why() == FrameBudget::Why::HeldUp && frameWith(b, 4.4, 4.6, 1) == 2,
              "v3.17 fix 3: several before one decision are one fewer (the game held up told first)");
        b.trouble(FrameBudget::Why::OwnLate);
        check(frameWith(b, 4.4, 4.6, 2) == 1 && b.why() == FrameBudget::Why::OwnLate,
              "v3.17 fix 3: the game's own picture late: one fewer for the next frame");
        FrameBudget none;
        none.configure(true, k240, kField, 5);
        none.cost(3.0);
        none.trouble(FrameBudget::Why::HeldUp);
        check(frameWith(none, 17.5, 6.0, 1) == 0 && none.pictures() == 0, "v3.17 fix 3: at none, one fewer is none");
    }
    {
        // No state beyond the frame: two budgets with different histories give the same decisions from the same
        // measurements once the means are of the same frames.
        FrameBudget fresh, troubled;
        for (FrameBudget *b : {&fresh, &troubled})
        {
            b->configure(true, k240, kField, 5);
            b->cost(3.0);
        }
        for (int i = 0; i < 30; ++i)
        {
            troubled.trouble(i % 3 == 0 ? FrameBudget::Why::HeldUp : FrameBudget::Why::OwnLate);
            frameWith(troubled, 7.0, 8.0, 1);
        }
        bool same = true;
        for (int i = 0; i < 30; ++i)
        {
            const double own = 4.0 + 0.1 * (i % 7), picture = 4.2 + 0.15 * (i % 5);
            const int a = frameWith(fresh, own, picture, 2), b = frameWith(troubled, own, picture, 2);
            if (i >= FrameBudget::kFrames)
                same = a == b && same;
        }
        check(same, "v3.17: no state beyond the frame: after ten frames of the same measurements the decisions are the same, whatever came before");
    }
    {
        // The times are the mean of the last ten frames: they follow the card both ways within a fraction of a second,
        // and a single slow picture is not the scene.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(3.0);
        for (int i = 0; i < 20; ++i)
            frameWith(b, 4.5, 4.6, 2);
        const int light = b.pictures();
        int heavyAfter = -1;
        for (int i = 0; i < 20 && heavyAfter < 0; ++i)
        {
            if (frameWith(b, 6.5, 7.2, 2) == 1)
                heavyAfter = i + 1;
        }
        int lightAfter = -1;
        for (int i = 0; i < 20 && lightAfter < 0; ++i)
        {
            if (frameWith(b, 4.5, 4.6, 1) == 2)
                lightAfter = i + 1;
        }
        check(light == 2 && heavyAfter > 0 && heavyAfter <= FrameBudget::kFrames && lightAfter > 0 && lightAfter <= FrameBudget::kFrames,
              "v3.17: a heavier scene (6.5 and 7.2 ms): one a frame within ten frames (after " + std::to_string(heavyAfter) +
                  "); lighter again: two within ten frames (after " + std::to_string(lightAfter) + ")");
        FrameBudget spike;
        spike.configure(true, k240, kField, 5);
        spike.cost(3.0);
        for (int i = 0; i < 20; ++i)
            frameWith(spike, 4.5, 4.6, 2);
        spike.cardPicture(17.0); // measured: single pictures took the card up to 17 ms
        check(frameWith(spike, 4.5, 4.6, 1) == 2, "v3.17: one picture that took the card 17 ms does not lower the count");
        // While nothing is measured the last mean counts: no picture time for thirty frames, the count stays.
        FrameBudget quiet;
        quiet.configure(true, k240, kField, 5);
        quiet.cost(3.0);
        frameWith(quiet, 4.5, 4.6, 2);
        bool kept = true;
        for (int i = 0; i < 30; ++i)
            kept = frameWith(quiet, -1.0, 0.0, 0) == 2 && kept;
        check(kept && quiet.cardPictureTime() > 4.5, "v3.17: without new measurements the last means count");
    }
    {
        // Steady where the load is steady (K2's purpose): pictures that waver by up to 15 % around a time that fits
        // three with 5 % to spare. The mean of ten frames keeps the count still.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(3.0);
        uint32_t seed = 12345u;
        const auto roll = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<double>(seed >> 8) / 16777216.0;
        };
        int count = 0, changes = 0;
        for (int i = 0; i < 1500; ++i)
        {
            b.cardOwn(4.2 * (0.95 + 0.1 * roll()));
            for (int p = 0; p < 3; ++p)
                b.cardPicture(4.3 * (0.85 + 0.3 * roll()));
            const int next = b.decide();
            changes += i > 0 && next != count ? 1 : 0;
            count = next;
        }
        check(count == 3 && changes <= 15, "v3.17: times that waver by 15 % around a fit with 5 % to spare: the count changed " +
                                               std::to_string(changes) + " times in 1500 frames (at most 15, one in a hundred)");
    }
    {
        // Another display: decided from what a picture costs.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(7.0);
        b.decide();
        b.configure(false, k120, kField, 5);
        b.cost(7.0);
        check(b.decide() == 2, "v3.17: another display: decided from what a picture costs (a fixed 120 Hz display, 7 ms: two)");
        // A real display's refresh time moves in its fourth decimal: the same display.
        FrameBudget r;
        r.configure(false, 4.1666, kField, 5);
        r.cost(3.0);
        const int first = r.decide();
        r.configure(false, 4.1667, kField, 5);
        r.configure(false, 4.16685, kField + 0.0003, 5);
        r.cost(3.0);
        check(first == 5 && r.decide() == 5 && r.largestStep() == 4, "v3.17: a refresh time that moves in its fourth decimal is the same display");
    }
    {
        // Fix 2 on a fixed-rate display: the smallest step whose pictures in this frame's stretch are no more than
        // the count; the largest step when even it gives more. Checked frame by frame on a fixed 240 Hz display, for
        // every count from none to five, with the time line as the game drives it.
        Display fixed;
        fixed.period = k240;
        fixed.origin = 0.3;
        bool ok = true;
        int checked = 0;
        std::string first;
        for (int k = 0; k <= 5; ++k)
        {
            TimeLine line;
            line.setHeadStart(2.0, true);
            double instant = 1000.0;
            for (uint32_t n = 0; n < 40; ++n, instant += kField)
            {
                const int step = stepFor(line, n, instant, kField, fixed, k, 4);
                const auto made = [&](int s) {
                    TimeLine copy = line;
                    copy.setStep(s);
                    std::vector<Picture> out;
                    copy.frame(n, instant, kField, fixed, out);
                    return static_cast<int>(out.size());
                };
                const bool fits = step == 4 || made(step) <= k;
                const bool smallest = step == 1 || made(step - 1) > k;
                if (n > 1)
                {
                    ++checked;
                    if (!(fits && smallest) && first.empty())
                        first = "count " + std::to_string(k) + ", frame " + std::to_string(n) + ": step " + std::to_string(step);
                    ok = fits && smallest && ok;
                }
                line.setStep(step);
                std::vector<Picture> out;
                line.frame(n, instant, kField, fixed, out);
            }
        }
        check(ok && checked > 0, "v3.17 fixed: the step of every frame is the smallest whose pictures fit the count" +
                                     (first.empty() ? std::string() : " (first wrong: " + first + ")"));
        // At five a frame every refresh; at two, every second or third refresh as the stretch falls.
        TimeLine line;
        line.setHeadStart(2.0, true);
        std::vector<Picture> out;
        line.frame(0u, 1000.0, kField, fixed, out);
        check(stepFor(line, 1u, 1020.0, kField, fixed, 5, 4) == 1 && stepFor(line, 1u, 1020.0, kField, fixed, 2, 4) >= 2 &&
                  stepFor(line, 1u, 1020.0, kField, fixed, 0, 4) == 4,
              "v3.17 fixed: five a frame: every refresh; two: a larger step; none: the largest");
    }

    // Amendment v3.6: a frame's instant is known when the game has finished the frame, one field before the send.
    {
        FinishedFrames frames;
        // Field 50 began at 1000 ms; the game finishes a frame 6 ms into it: sent in field 51, which starts at 1020.
        const FinishedFrames::Coming a = frames.finished(0x00370000u, 0x1111u, 50u, 1000.0, kField);
        const FinishedFrames::Sent sa = frames.sent(0x00370000u, 0x1111u, 51u);
        check(a.number == 1u && a.field == 51u && std::fabs(a.instant - 1020.0) < 1e-9 && !a.again && sa.number == 1u &&
              sa.finished && sa.sameField && sa.sameList && std::fabs(sa.instant - 1020.0) < 1e-9,
              "a finished frame: its instant is the start of the next field, and the send finds it there");

        // The next frame is built in the other list. The boundary has just passed and field 52 is not announced
        // yet: the clock still says field 51, and the list is sent in field 52 all the same.
        const FinishedFrames::Coming b = frames.finished(0x003E0000u, 0x2222u, 51u, 1020.0, kField);
        const FinishedFrames::Coming again = frames.finished(0x003E0000u, 0x2222u, 51u, 1020.0, kField);
        const FinishedFrames::Sent sb = frames.sent(0x003E0000u, 0x2222u, 52u);
        check(b.number == 2u && b.field == 52u && std::fabs(b.instant - 1040.0) < 1e-9 && again.again && again.number == 2u &&
              sb.number == 2u && sb.sameField && frames.frames() == 2u,
              "the same list reported finished twice is one frame");

        // What was known in advance did not hold: the list was sent a field later, or it is not the list taken.
        frames.finished(0x00370000u, 0x3333u, 52u, 1040.0, kField);
        const FinishedFrames::Sent late = frames.sent(0x00370000u, 0x3333u, 54u);
        frames.finished(0x003E0000u, 0x4444u, 54u, 1080.0, kField);
        const FinishedFrames::Sent changed = frames.sent(0x003E0000u, 0x4445u, 55u);
        check(late.number == 3u && late.finished && !late.sameField && late.sameList && changed.number == 4u &&
              changed.sameField && !changed.sameList,
              "a list sent in another field than expected, or changed after it was taken, is told at the send");

        // A list sent without a frame end (another scene's kind of frame) gets a number of its own; a frame that
        // was finished and never sent leaves no gap in what follows.
        const FinishedFrames::Sent other = frames.sent(0x00370000u, 0u, 56u);
        const FinishedFrames::Coming lost = frames.finished(0x003E0000u, 0u, 56u, 1120.0, kField);
        const FinishedFrames::Coming next = frames.finished(0x00370000u, 0u, 57u, 1140.0, kField);
        const FinishedFrames::Sent sn = frames.sent(0x00370000u, 0x5555u, 58u);
        check(other.number == 5u && !other.finished && lost.number == 6u && next.number == 7u && sn.number == 7u &&
              sn.finished && sn.sameList,
              "frames are numbered in the order they are finished or sent, with or without a frame end");
    }

    // (Amendment v3.7, change 4, the forecast for the pictures' own device: replaced by amendment v3.8, change 1,
    // approved 2026-11-12. Its functions and their checks are gone: nothing is foretold there.)

    {
        // Amendment v3.7 (P2.6a): a break in the game's own clock between two frames, read from the PS2 field clock:
        // the field's number and its start no longer move together. The cases are the ones measured on 2026-11-11
        // (a quick save, the MENU, a state load back, the first frame after a state load ahead).
        check(!fieldClockBroke(3599u, 1000.0, 3600u, 1020.0, kField), "frames one field apart: the field clock ran evenly");
        check(!fieldClockBroke(3599u, 1000.0, 3600u, 1020.4, kField) && !fieldClockBroke(3599u, 1000.0, 3600u, 1019.6, kField),
              "a field that starts a little late or early is no break");
        check(!fieldClockBroke(3599u, 1000.0, 3601u, 1040.0, kField) && !fieldClockBroke(3599u, 1000.0, 3604u, 1100.0, kField),
              "the game missed fields (more fields, as much more time): no break");
        check(fieldClockBroke(3600u, 1000.0, 3601u, 1095.2, kField), "a quick save: one field on, 95 ms later: a break");
        check(fieldClockBroke(3700u, 1000.0, 3701u, 4956.5, kField), "the MENU: one field on, four seconds later: a break");
        check(fieldClockBroke(3800u, 1000.0, 3601u, 1281.5, kField), "a state load: the fields go back: a break");
        check(fieldClockBroke(29u, 1000.0, 3151u, 1237.4, kField), "a state load ahead: many fields on in a quarter second: a break");
        check(fieldClockBroke(3600u, 1000.0, 3600u, 1020.0, kField), "the same field twice: a break");
        check(!fieldClockBroke(3600u, 1000.0, 3601u, 1500.0, 0.0), "without a field length nothing is judged");
    }

    {
        // Amendment v3.15 (approved 2026-11-16): the head start the time line is asked for. The game's own picture
        // has its place on the line like every other picture, so the line stands where the pictures need it, and
        // never more than one game frame behind (criterion 7e.2).
        check(std::fabs(headStartFor(true, 6.0, 1.5, kField, 0.0) - 6.0) < 1e-9,
              "a display that follows: the in-between pictures need 6 ms: the line takes 6 ms (the game's own picture is held for it)");
        check(std::fabs(headStartFor(true, -8.0, 1.5, kField, 0.0) - 1.5) < 1e-9,
              "a display that follows: the pictures are ready early: the line stays at the earliest the game's own picture can be shown (nothing is held)");
        check(std::fabs(headStartFor(true, 30.0, 1.5, kField, 1000.0 / 240.0) - kField) < 1e-9 && std::fabs(headStartFor(false, 30.0, 1.5, kField, 1000.0 / 240.0) - (kField - 1000.0 / 240.0)) < 1e-9 &&
                  std::fabs(headStartFor(true, 1e9, 1.5, kField, 0.0) - kField) < 1e-9,
              "whatever the pictures need, the head start is never more than one game frame; on a fixed-rate display one refresh less (the game's own picture is shown by the refresh at or after its place)");
        check(std::fabs(headStartFor(true, 8.0, 25.0, kField, 0.0) - kField) < 1e-9,
              "the limit holds when the window itself is slower than a game frame");
        check(std::fabs(headStartFor(false, 6.0, 1.5, kField, 1000.0 / 240.0) - 6.0) < 1e-9,
              "a fixed-rate display: the pictures need 6 ms: the line takes 6 ms (it no longer has to stay ahead of the game's own pictures)");
        check(std::fabs(headStartFor(false, -8.0, 1.5, kField, 1000.0 / 240.0) + 8.0) < 1e-9,
              "a fixed-rate display: the pictures are ready early: the line runs ahead of the game's own pictures, as before");
    }

    {
        // Amendment v3.15: the time line follows what the count in force needed. What a higher count needed says
        // nothing of a lower one: a count that was tried and taken back does not move the line. (Measured
        // 2026-11-16 at 4X: three a frame after a load asked for the limit, and the line took seconds to come back
        // although the count had long been lowered.)
        HeadStartMeter meter;
        double ms = 1000.0;
        const auto feed = [&](uint32_t from, uint32_t to, double need, int count) {
            for (uint32_t frame = from; frame <= to; ++frame, ms += 20.0)
                meter.add(ms, frame, 2.0, 2.0 - need, count);
        };
        feed(1u, 3u, 14.0, 3);   // three a frame: 12 ms late
        feed(4u, 9u, 3.0, 2);    // lowered to two: they need 3 ms
        feed(10u, 12u, 14.0, 3); // three tried again: late again
        feed(13u, 30u, 3.0, 2);  // and taken back
        double at3 = 0.0, at2 = 0.0, at1 = 0.0;
        const bool have3 = meter.wantedAt(3, at3), have2 = meter.wantedAt(2, at2), have1 = meter.wantedAt(1, at1);
        check(have3 && std::fabs(at3 - 14.0) < 1e-9 && std::fabs(meter.wanted() - 14.0) < 1e-9,
              "the measure at three a frame: what three a frame needed in two separate moments (14 ms)");
        check(have2 && std::fabs(at2 - 3.0) < 1e-9,
              "the measure at two a frame: what two a frame needed (3 ms); what three needed does not count");
        check(!have1, "no frame was decided at one a frame or fewer: nothing is asked at that count");
        meter.add(ms, 31u, 2.0, 7.0, 1); // a measuring picture at none: ready 7 ms early, it needs -5
        const bool have1now = meter.wantedAt(1, at1);
        check(have1now && std::fabs(at1 + 5.0) < 1e-9 && meter.wantedAt(2, at2) && std::fabs(at2 - 3.0) < 1e-9,
              "one picture a frame is measured by itself; a higher count's measure counts the lower counts' frames too");
    }
    {
        // "Frames in a row are one moment" is read by the frames' numbers: two frames with unmeasured frames
        // between them are two moments, also when only some frames count (wantedAt).
        HeadStartMeter meter;
        double ms = 1000.0;
        for (uint32_t frame = 1u; frame <= 40u; ++frame, ms += 20.0)
        {
            const bool tight = frame == 5u || frame == 25u;       // two separate frames at one a frame need 9 ms
            const bool one = tight || (frame >= 26u && frame <= 35u); // ten more frames at one a frame need -4
            meter.add(ms, frame, 2.0, tight ? -7.0 : 6.0, one ? 1 : 2); // the rest are decided at two and need -4
        }
        double at1 = 0.0;
        check(meter.wantedAt(1, at1) && std::fabs(at1 - 9.0) < 1e-9,
              "two frames far apart are two moments, also when the frames between them do not count");
    }

    // ---- Amendment v3.19: where the game's own picture goes (on the grid, or a stand-in place)
    {
        const auto run = [](const Display &d, int step, int perFrame, int frames, TimeLine &line, std::vector<Picture> &last) {
            line.setStep(step);
            line.setPerFrame(perFrame);
            for (int f = 1; f <= frames; ++f) {
                last.clear();
                line.frame(static_cast<uint32_t>(f), 1000.0 + 20.0 * f, 20.0, d, last);
            }
        };
        {
            TimeLine line;
            std::vector<Picture> out;
            Display d;
            d.period = 5.0;
            d.origin = 0.0;
            line.setStep(1);
            line.frame(1u, 1020.0, 20.0, d, out);
            check(!line.ownPlace(d).have, "v3.19: before a stretch is placed, the own picture has no place from the line");
        }
        {
            TimeLine line;
            std::vector<Picture> out;
            Display d;
            d.period = 5.0;                                   // 200 Hz, refresh 0 at 0: a stretch ends on a refresh
            d.origin = 0.0;
            run(d, 1, 0, 4, line, out);
            const TimeLine::OwnPlace own = line.ownPlace(d);
            check(own.have && own.onGrid && std::fabs(own.atMs - line.shownUntil()) < 1e-9,
                  "v3.19: a stretch that ends on one of the grid's places: the own picture is on the grid, at the end");
        }
        {
            TimeLine line;
            std::vector<Picture> out;
            Display d;
            d.period = 5.0;
            d.origin = 1.0;                                   // the refreshes 1 ms off the stretches' ends
            run(d, 1, 0, 4, line, out);
            const TimeLine::OwnPlace own = line.ownPlace(d);
            const double end = line.shownUntil();
            check(own.have && !own.onGrid && std::fabs(own.atMs - end) < 1e-9,
                  "v3.19 (G, owner 23:53): a stretch that ends between places: the own picture is off the grid, its place "
                  "the stretch's end (shown there only where no in-between picture came) (got " + std::to_string(own.atMs) +
                      ", end " + std::to_string(end) + ")");
        }
        {
            TimeLine line;
            std::vector<Picture> out;
            Display d;
            d.period = 1000.0 / 240.0;                        // 80 on 240 Hz: every third refresh
            d.origin = 3.0;
            run(d, 3, 0, 6, line, out);
            const TimeLine::OwnPlace own = line.ownPlace(d);
            const bool ends = !out.empty() && std::fabs(out.back().at - line.shownUntil()) < 1e-9;
            check(own.have && !ends && !own.onGrid && std::fabs(own.atMs - line.shownUntil()) < 1e-9,
                  "v3.19 (G): with a step of three refreshes the own picture is off the grid, its place the stretch's end");
        }
        {
            TimeLine line;
            std::vector<Picture> out;
            Display d;
            d.follows = true;
            d.period = 1000.0 / 240.0;
            run(d, 1, 2, 4, line, out);
            const TimeLine::OwnPlace own = line.ownPlace(d);
            check(own.have && own.onGrid && std::fabs(own.atMs - line.shownUntil()) < 1e-9,
                  "v3.19: on a display that follows the window the own picture is on the grid (the count's pictures lie "
                  "evenly between two own pictures)");
        }
    }

    std::printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
