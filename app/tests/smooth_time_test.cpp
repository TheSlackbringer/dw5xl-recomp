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

    // Amendment v3.14 (approved 2026-11-15): how many in-between pictures a frame gets is decided for every frame
    // from measured cost, straight for the display's rate (FrameBudget). It replaces the rate choice: no levels
    // climbed one by one, and no waiting time after trouble. The rules for lost pictures and for raises are
    // those of 2026-11-16 (the header says why).
    constexpr double k240 = 1000.0 / 240.0, k120 = 1000.0 / 120.0, k60 = 1000.0 / 60.0;
    const auto calm = [](int started, double room = 20.0) {
        FrameBudget::Before before;
        before.started = started;
        before.room = room;
        return before;
    };
    const auto heldUpAt = [&](int started) {
        FrameBudget::Before before = calm(started);
        before.heldUp = true;
        return before;
    };
    {
        // Straight for the display's rate: the first frame, nothing measured yet.
        FrameBudget follows, fixed240, fixed60, slowDisplay;
        follows.configure(true, k240, kField, 5);
        check(follows.frame(calm(0), 0.0) == 3 && follows.perFrame() == 3 && follows.mostPictures() == 3,
              "v3.14: a following 240 Hz display gets three in-between pictures a frame from the first frame (four pictures with the game's own: its top rate allows no fifth)");
        fixed240.configure(false, k240, kField, 5);
        check(fixed240.frame(calm(0), 0.0) == 5 && fixed240.step() == 1,
              "v3.14: a fixed 240 Hz display gets a picture for every refresh from the first frame");
        fixed60.configure(false, k60, kField, 5);
        check(fixed60.frame(calm(0), 0.0) == 2 && fixed60.step() == 1, "v3.14: a fixed 60 Hz display: every refresh, at most two of a frame");
        slowDisplay.configure(true, k60, kField, 5);
        check(slowDisplay.frame(calm(0), 0.0) == 0 && !slowDisplay.on(),
              "v3.14: a following display whose top rate is 60 gets none (one in-between picture would make 100 a second)");
        for (int i = 0; i < 30; ++i)
            slowDisplay.frame(calm(0), 0.0);
        check(!slowDisplay.on() && !slowDisplay.measuring(), "v3.14: and no measuring picture either: the display asks for none");
    }
    {
        // What the device draws in nine tenths of a frame, by the highest cost lately.
        struct Case { double cost; int follows, fixedBatch, fixedStep; };
        for (const Case c : {Case{5.0, 3, 3, 2}, Case{7.0, 2, 2, 3}, Case{10.0, 1, 0, 0}})
        {
            FrameBudget follows, fixed;
            follows.configure(true, k240, kField, 5);
            fixed.configure(false, k240, kField, 5);
            follows.cost(c.cost);
            fixed.cost(c.cost);
            const int a = follows.frame(calm(0), 0.0), b = fixed.frame(calm(0), 0.0);
            char text[200];
            std::snprintf(text, sizeof(text), "v3.14: a picture of %.0f ms: %d in-between pictures a frame on a following display, "
                          "%d a frame at most on a fixed 240 Hz one%s", c.cost, c.follows, c.fixedBatch,
                          c.fixedBatch ? "" : " (two are the fewest that show more than the game)");
            check(a == c.follows && b == c.fixedBatch && (c.fixedBatch == 0 || fixed.step() == c.fixedStep), text);
        }
        FrameBudget heavy;
        heavy.configure(true, k240, kField, 5);
        heavy.cost(25.0);
        check(heavy.frame(calm(0), 0.0) == 0 && !heavy.on(), "v3.14: a picture that costs more than a frame: none");
        // A picture that costs more from one frame to the next: as many as fit, at once.
        FrameBudget dearer;
        dearer.configure(true, k240, kField, 5);
        dearer.cost(5.0);
        dearer.frame(calm(0), 0.0);
        dearer.cost(8.0);
        check(dearer.frame(calm(3), 0.0) == 2 && dearer.why() == FrameBudget::Why::Cost,
              "v3.14: a picture costs 8 ms where it cost 5: two a frame from the next frame on");
    }
    {
        // The first decision: each picture in time for its instant, by the longest time that took lately.
        FrameBudget follows;
        follows.configure(true, k240, kField, 5);
        follows.cost(4.0);
        follows.ready(12.0, 4.0); // the first 12 ms after the frame's end, each further one 4 ms later
        // The stretch starts 14 ms after the frame's end: three pictures are due at 19, 24 and 29 ms, ready at 12, 16, 20.
        check(follows.frame(calm(0), 14.0) == 3, "v3.14: three pictures that are each ready before their instants are started");
        FrameBudget tight;
        tight.configure(true, k240, kField, 5);
        tight.cost(4.0);
        tight.ready(21.0, 4.0);
        // The stretch starts 4 ms after the frame's end: with three they are due at 9, 14, 19 (the first is late); with
        // one it is due at 14 (late); none is in time.
        check(tight.frame(calm(0), 4.0) == 0, "v3.14: pictures that cannot be ready before their instants are not started");
        FrameBudget one;
        one.configure(true, k240, kField, 5);
        one.cost(4.0);
        one.ready(13.0, 9.0);
        // Start 4 ms after the end: three are due at 9, 14, 19 (ready 13: late); two at 10.7, 17.3 (late); one at 14.
        check(one.frame(calm(0), 4.0) == 1, "v3.14: as many as are in time: one where three and two would be late");
        // After the first decision one slow picture switches nothing off: what it did is told by the frames (below).
        FrameBudget slowOne;
        slowOne.configure(true, k240, kField, 5);
        slowOne.cost(4.0);
        slowOne.ready(12.0, 4.0);
        slowOne.frame(calm(0), 14.0);
        slowOne.ready(57.0, 4.0); // one picture took 57 ms (measured at 4X on 2026-11-15)
        bool kept = true;
        for (int i = 0; i < 40; ++i)
            kept = slowOne.frame(calm(3, 8.0), 14.0) == 3 && kept;
        check(kept, "v3.14: one picture that took very long does not take the pictures away for the frames after it");
    }
    {
        // The game held up: one fewer at once.
        FrameBudget h;
        h.configure(true, k240, kField, 5);
        h.cost(5.0);
        check(h.frame(calm(0), 0.0) == 3, "v3.14 trouble: three pictures to begin with");
        check(h.frame(heldUpAt(3), 0.0) == 2 && h.count() == 2 && h.why() == FrameBudget::Why::HeldUp,
              "v3.14 trouble: the game held up: the very next frame gets one fewer");
        // The game's own picture presented late, or not at all: as the game held up.
        FrameBudget own;
        own.configure(true, k240, kField, 5);
        own.cost(5.0);
        own.frame(calm(0), 0.0);
        FrameBudget::Before ownLate;
        ownLate.started = 3;
        ownLate.ownLate = true;
        const int afterOwn = own.frame(ownLate, 0.0);
        ownLate.turn = own.turn() - 1;
        check(afterOwn == 2 && own.why() == FrameBudget::Why::OwnLate && own.frame(ownLate, 0.0) == 2,
              "v3.14 trouble: the game's own picture presented late: one fewer at once; laid to another count's pictures: nothing");
        // A frame decided under another count says nothing of this one.
        FrameBudget::Before old = heldUpAt(3);
        old.turn = h.turn() - 1;
        check(h.frame(old, 0.0) == 2, "v3.14 trouble: a frame that was decided before the count changed does not change it again");
    }
    {
        // Lost pictures (cut off, or late): a single one changes nothing; in five of the last fifty frames: one fewer.
        FrameBudget::Before cut = calm(3, 2.0), late = calm(3, 2.0);
        cut.cutOff = true;
        late.late = true;
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(5.0);
        b.frame(calm(0), 0.0);
        bool kept = b.frame(cut, 0.0) == 3;
        for (int i = 0; i < 60; ++i)
            kept = b.frame(calm(3, 2.0), 0.0) == 3 && kept;
        check(kept, "v3.14 lost: a single picture cut off changes nothing");
        for (int i = 0; i < 200; ++i)
            kept = b.frame(i % 20 == 0 ? late : calm(3, 2.0), 0.0) == 3 && kept;
        check(kept, "v3.14 lost: a picture late in one frame of twenty changes nothing");
        FrameBudget m;
        m.configure(true, k240, kField, 5);
        m.cost(5.0);
        m.frame(calm(0), 0.0);
        int fewer = -1;
        for (int i = 0; i < 50 && fewer < 0; ++i)
        {
            if (m.frame(i % 10 == 0 ? cut : i % 10 == 5 ? late : calm(3, 2.0), 0.0) == 2)
                fewer = i;
        }
        check(fewer == 20 && m.why() == FrameBudget::Why::Lost,
              "v3.14 lost: a picture cut off or late in every fifth frame: one fewer with the fifth such frame (cut off and late count alike)");
        // Everything lost (the graphics card cannot keep up at all): none within twenty frames.
        FrameBudget all;
        all.configure(true, k240, kField, 5);
        all.cost(5.0);
        int count = all.frame(calm(0), 0.0), frames = 0;
        for (; frames < 40 && count > 0; ++frames)
        {
            FrameBudget::Before before = calm(count, 2.0);
            before.late = true;
            count = all.frame(before, 0.0);
        }
        check(count == 0 && frames <= 20, "v3.14 lost: every frame loses a picture: none after fifteen frames");
    }
    {
        // One more only on evidence: ten frames in a row without trouble, with room. A raise that is taken back before
        // it has held fifty frames asks for twice the room the next time.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(5.0);
        b.frame(calm(0), 0.0);
        b.frame(heldUpAt(3), 0.0);
        bool held = true;
        for (int i = 0; i < 9; ++i)
            held = b.frame(calm(2, 6.0), 0.0) == 2 && held;
        check(held, "v3.14 raise: nine frames with room are not yet the evidence for more");
        check(b.frame(calm(2, 6.0), 0.0) == 3 && b.why() == FrameBudget::Why::Evidence,
              "v3.14 raise: the tenth is: one more again (room for a picture of 5 ms in each)");
        check(b.frame(heldUpAt(3), 0.0) == 2, "v3.14 raise: that raise held the game up: back at once");
        bool stays = true;
        for (int i = 0; i < 30; ++i)
            stays = b.frame(calm(2, 6.0), 0.0) == 2 && stays;
        check(stays && b.roomAsked(3) == 2.0, "v3.14 raise: the same room is no evidence any more (twice the room is asked for after a failed raise)");
        int after = 2, needed = 0;
        for (; needed < 10 && after == 2; ++needed)
            after = b.frame(calm(2, 11.0), 0.0);
        check(after == 3 && needed == 6, "v3.14 raise: twice the room in most of the last ten frames is");
        bool kept = true;
        for (int i = 0; i < 49; ++i)
            kept = b.frame(calm(3, 6.0), 0.0) == 3 && kept;
        check(kept && b.roomAsked(3) == 2.0, "v3.14 raise: forty-nine frames at the higher count: it has not held yet");
        check(b.frame(calm(3, 6.0), 0.0) == 3 && b.roomAsked(3) == 1.0, "v3.14 raise: fifty: it has held, and one picture's room is asked for again");

        // A lost picture among the ten: the row starts again. Tight frames are no evidence.
        FrameBudget t;
        t.configure(true, k240, kField, 5);
        t.cost(5.0);
        t.frame(calm(0), 0.0);
        t.frame(heldUpAt(3), 0.0);
        bool low = true;
        for (int i = 0; i < 40; ++i)
        {
            FrameBudget::Before before = calm(2, 6.0);
            before.late = i % 9 == 8;
            low = t.frame(before, 0.0) == 2 && low;
        }
        check(low, "v3.14 raise: with a late picture in every ninth frame there are never ten in a row: the count stays");
        // Room in the middle one of the ten frames: a single tight frame is no hindrance (a single lost picture is
        // none either); most of them tight is.
        FrameBudget r, r2;
        for (FrameBudget *b : {&r, &r2})
        {
            b->configure(true, k240, kField, 5);
            b->cost(5.0);
            b->frame(calm(0), 0.0);
            b->frame(heldUpAt(3), 0.0);
        }
        low = true;
        for (int i = 0; i < 40; ++i)
            low = r.frame(calm(2, i % 10 < 6 ? 2.0 : 6.0), 0.0) == 2 && low;
        check(low, "v3.14 raise: with six frames in ten that had no room for another picture the count stays");
        int up = 2;
        for (int i = 0; i < 10; ++i)
            up = r2.frame(calm(2, i % 10 == 3 ? 2.0 : 6.0), 0.0);
        check(up == 3, "v3.14 raise: one frame in ten without that room does not keep the count down");

        // The higher count's pictures have to be in time for their instants, by when the pictures of the ten frames
        // themselves were ready.
        const auto readyAt = [&](int started, double room, double first, double each) {
            FrameBudget::Before before = calm(started, room);
            before.readyFirst = first;
            before.readyEach = each;
            return before;
        };
        FrameBudget u;
        u.configure(true, k240, kField, 5);
        u.cost(5.0);
        u.frame(calm(0), 14.0);
        u.frame(heldUpAt(3), 14.0);
        // The stretch starts 14 ms after the frame's end: three are due at 19, 24, 29. With two a frame the first
        // was ready after 18 ms and the second 6 ms later: a third would be ready at 30.
        bool two = true;
        for (int i = 0; i < 30; ++i)
            two = u.frame(readyAt(2, 8.0, 18.0, 6.0), 14.0) == 2 && two;
        check(two, "v3.14 raise: no third picture while it would be late for its instant");
        int got = 2, sooner = 0;
        for (; sooner < 20 && got == 2; ++sooner)
            got = u.frame(readyAt(2, 8.0, 16.0, 5.0), 14.0);
        check(got == 3 && sooner == 6, "v3.14 raise: when most of the last ten frames' pictures were ready soon enough for a third, it comes back");

        // The graphics card's time: the room is up to when a frame's last picture was ready, and a further picture
        // needs what lies between two of them where that is more than its work on the pictures' device.
        // (Measured at 4X on 2026-11-16: 3 ms of work, 5 ms between two pictures; a third picture was tried again
        // and again and each time took the graphics card's time from the game's own pictures.)
        FrameBudget g;
        g.configure(true, k240, kField, 5);
        g.cost(3.0);
        g.frame(calm(0), 17.0);
        g.frame(heldUpAt(3), 17.0);
        bool noThird = true;
        for (int i = 0; i < 30; ++i)
            noThird = g.frame(readyAt(2, 4.0, 11.0, 5.0), 17.0) == 2 && noThird;
        check(noThird, "v3.14 raise: no third picture where 4 ms are left and a picture needs 5 ms between two, though its work on the device is 3 ms");
        int third = 2;
        for (int i = 0; i < 10; ++i)
            third = g.frame(readyAt(2, 6.0, 9.0, 5.0), 17.0);
        check(third == 3, "v3.14 raise: with 6 ms left it comes");

        // A hiccup that took every picture away, after a picture that took 94 ms (measured at 4X on 2026-11-16: the
        // count then stayed at none for 641 frames although every measuring picture was shown in good time).
        FrameBudget k;
        k.configure(true, k240, kField, 5);
        k.cost(3.5);
        k.frame(calm(0), 17.0);
        k.ready(94.0, 5.0);
        k.frame(heldUpAt(3), 17.0);
        k.frame(heldUpAt(2), 17.0);
        k.frame(heldUpAt(1), 17.0);
        int waited = 0;
        for (; waited < 12 && !k.measuring(); ++waited)
            k.frame(calm(0), 17.0);
        const bool measured = k.measuring();
        const int one = k.frame(readyAt(1, 14.0, 12.0, -1.0), 17.0);
        int second = one;
        for (int i = 0; i < 10; ++i)
            second = k.frame(readyAt(1, 14.0, 12.0, -1.0), 17.0);
        check(measured && one == 1 && second == 2,
              "v3.14 raise: after a hiccup that took all pictures away, the first measuring picture that is shown brings one "
              "back and ten frames more the second, whatever a picture took before the hiccup");

        // A lesson about three pictures is none about two.
        FrameBudget p;
        p.configure(true, k240, kField, 5);
        p.cost(5.0);
        p.frame(calm(0), 0.0);
        p.frame(heldUpAt(3), 0.0);
        for (int i = 0; i < 10; ++i)
            p.frame(calm(2, 6.0), 0.0);       // up to three
        p.frame(heldUpAt(3), 0.0);            // failed
        p.frame(heldUpAt(2), 0.0);            // and held up at two as well: one
        int back = 1;
        for (int i = 0; i < 10; ++i)
            back = p.frame(calm(1, 6.0), 0.0);
        check(back == 2 && p.roomAsked(3) == 2.0 && p.roomAsked(2) == 1.0,
              "v3.14 raise: a failed raise to three does not ask more room of a raise to two");
    }
    {
        // Another scene: what failed raises taught is forgotten when a picture's cost has changed by a tenth.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(5.0);
        b.frame(calm(0), 0.0);
        b.frame(heldUpAt(3), 0.0);
        for (int i = 0; i < 10; ++i)
            b.frame(calm(2, 6.0), 0.0);
        b.frame(heldUpAt(3), 0.0);            // the first raise failed
        for (int i = 0; i < 10; ++i)
            b.frame(calm(2, 11.0), 0.0);
        b.frame(heldUpAt(3), 0.0);            // the second
        bool stays = true;
        for (int i = 0; i < 30; ++i)
            stays = b.frame(calm(2, 11.0), 0.0) == 2 && stays;
        check(stays && b.roomAsked(3) == 4.0, "v3.14: two failed raises: four pictures' room is asked for, and 11 ms are not that");
        for (int i = 0; i < 40; ++i)
        {
            b.cost(4.0); // a lighter scene: the smoothed cost comes down from 5 to 4
            b.frame(calm(2, 11.0), 0.0);
        }
        check(b.roomAsked(3) == 1.0 && b.count() == 3,
              "v3.14: a lighter scene (a picture costs a tenth less): one picture's room is asked for again, and the evidence raises the count");
    }
    {
        // R4: nothing keeps pictures off beyond the measurements. At none, one measuring picture every tenth frame;
        // when one is shown and leaves room, the next frame has its pictures.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(10.0);
        check(b.frame(calm(0), 0.0) == 1, "v3.14: one picture a frame where one fits");
        check(b.frame(heldUpAt(1), 0.0) == 0 && b.count() == 0, "v3.14: the game held up at one picture: none from the next frame on");
        FrameBudget::Before lateOne = calm(1);
        lateOne.late = true;
        int measuring = 0, first = -1;
        bool noneElse = true;
        for (int i = 0; i < 30; ++i)
        {
            const bool was = b.measuring();
            const int got = b.frame(was ? lateOne : calm(0), 0.0);
            if (b.measuring())
            {
                ++measuring;
                first = first < 0 ? i : first;
            }
            else
            {
                noneElse = noneElse && got == 0;
            }
        }
        check(measuring == 3 && first >= 0 && first < 10 && noneElse,
              "v3.14 R4: while the measuring pictures come late: one every tenth frame and none else");
        int frames = 0;
        for (; frames < 12 && !b.measuring(); ++frames)
            b.frame(calm(0), 0.0);
        check(b.measuring() && frames <= 10, "v3.14 R4: then a measuring picture within ten frames");
        check(b.frame(calm(1, 12.0), 0.0) == 1 && !b.measuring() && b.count() == 1,
              "v3.14 R4: it was shown and left room for a picture: one a frame again from the next frame");
        // Held up in the frame before: the measuring picture waits for a frame in which the game was not.
        FrameBudget d;
        d.configure(true, k240, kField, 5);
        d.cost(25.0);
        FrameBudget::Before slow = calm(0);
        slow.heldUp = true;
        bool none = true;
        for (int i = 0; i < 25; ++i)
            none = d.frame(slow, 0.0) == 0 && none;
        check(none && d.frame(calm(0), 0.0) == 1 && d.measuring(),
              "v3.14 R4: no measuring picture after a frame in which the game was held up; one in the first frame after");
        // A picture costs less again: the next measuring picture that is shown brings the pictures back.
        for (int i = 0; i < 200 && d.count() == 0; ++i)
        {
            d.cost(8.0);
            d.frame(d.measuring() ? calm(1, 12.0) : calm(0), 0.0);
        }
        check(d.count() == 1, "v3.14 R4: when a picture costs less again, a measuring picture that is shown brings the pictures back");
    }
    {
        // A fixed 240 Hz display: the counts are the largest batches of its steps (five at every refresh, three at
        // every second, two at every third; a single picture a frame would show fewer than the game).
        FrameBudget f;
        f.configure(false, k240, kField, 5);
        f.cost(3.0);
        check(f.frame(calm(0), 0.0) == 5 && f.step() == 1, "v3.14 fixed: every refresh to begin with");
        check(f.frame(heldUpAt(5), 0.0) == 3 && f.step() == 2, "v3.14 fixed: the game held up: every second refresh (three a frame at most)");
        check(f.frame(heldUpAt(3), 0.0) == 2 && f.step() == 3, "v3.14 fixed: again: every third (two)");
        check(f.frame(heldUpAt(2), 0.0) == 0 && !f.on(), "v3.14 fixed: again: none");
        int frames = 0;
        for (; frames < 12 && !f.measuring(); ++frames)
            f.frame(calm(0), 0.0);
        check(f.measuring() && f.frame(calm(1, 12.0), 0.0) == 2 && f.step() == 3,
              "v3.14 fixed: a measuring picture that was shown, with room: every third refresh again");
        int got = 0;
        for (int i = 0; i < 10; ++i)
            got = f.frame(calm(2, 12.0), 0.0);
        check(got == 3 && f.step() == 2, "v3.14 fixed: ten frames with room for one more: every second refresh");
        for (int i = 0; i < 10; ++i)
            got = f.frame(calm(3, 12.0), 0.0);
        check(got == 5 && f.step() == 1, "v3.14 fixed: ten frames with room for two more: every refresh");
    }
    {
        // Another display: decided afresh, the costs stay.
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(7.0);
        b.frame(calm(0), 0.0);
        b.frame(heldUpAt(2), 0.0);
        b.configure(false, k120, kField, 5);
        check(b.count() == -1 && b.frame(calm(0), 0.0) == 2 && b.step() == 2,
              "v3.14: another display: decided afresh from what a picture costs (a fixed 120 Hz display, 7 ms: every second refresh)");
    }
    {
        // Steady (2026-11-16): a PC as measured in the light battle on 2026-11-15, on a following 240 Hz display. With
        // n pictures a frame a picture is lost in a share of the frames, and the device has 20 ms less 5 ms a
        // picture left. In the game the count then changed 14 times a second at 4X and twice a second at 1X.
        struct Played { int changes = 0, last = 0, lostFrames = 0, atMost = 0, lateChanges = 0; };
        const auto play = [&](const double share[4], bool late, int frames) {
            FrameBudget b;
            b.configure(true, k240, kField, 5);
            b.cost(5.0);
            Played played;
            uint32_t seed = 12345u;
            int count = b.frame(calm(0), 0.0);
            for (int i = 0; i < frames; ++i)
            {
                seed = seed * 1664525u + 1013904223u;
                const double roll = static_cast<double>(seed >> 8) / 16777216.0;
                FrameBudget::Before before = calm(count, 20.0 - 5.0 * count);
                const bool lost = count > 0 && roll < share[count];
                (late ? before.late : before.cutOff) = lost;
                const int next = b.frame(before, 0.0);
                played.changes += next != count ? 1 : 0;
                if (i >= frames / 2)
                {
                    played.lateChanges += next != count ? 1 : 0;
                    played.lostFrames += lost ? 1 : 0;
                    played.atMost = std::max(played.atMost, next);
                }
                count = next;
            }
            played.last = count;
            return played;
        };
        const double at1x[4] = {0.0, 0.0, 0.0, 0.03}, at4x[4] = {0.0, 0.01, 0.10, 0.30};
        const Played light = play(at1x, false, 1500), heavy = play(at4x, true, 1500);
        char text[400];
        std::snprintf(text, sizeof(text), "v3.14 steady, 1X (three a frame lose a picture in 3 %% of the frames): three a frame, "
                      "the count changed %d times in 1500 frames (at most 4)", light.changes);
        check(light.last == 3 && light.changes <= 4, text);
        std::snprintf(text, sizeof(text), "v3.14 steady, 4X (a picture lost in 1, 10, 30 %% of the frames with one, two, three): "
                      "the count changed %d times in 1500 frames (at most 20), %d times in the second half (at most 8), where "
                      "it was two at most and %d frames lost a picture (at most 75, a tenth)",
                      heavy.changes, heavy.lateChanges, heavy.lostFrames);
        check(heavy.changes <= 20 && heavy.lateChanges <= 8 && heavy.atMost <= 2 && heavy.last >= 1 && heavy.lostFrames <= 75, text);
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

    {
        // Amendment v3.15, step 5: one hiccup takes one picture away, not two or three. After the count was lowered,
        // the game's own pictures coming late count as lost pictures do (five of the last fifty frames) until one
        // frame at the new count has gone by clean. (Measured 2026-11-16 at 4X: the game's own pictures came late
        // in a row while the graphics card worked off what the higher count had left; each took a picture away,
        // and the count was at none for 10 to 20 frames.)
        FrameBudget o;
        o.configure(true, k240, kField, 5);
        o.cost(5.0);
        o.frame(calm(0), 0.0); // three
        FrameBudget::Before ownLate;
        ownLate.started = 3;
        ownLate.ownLate = true;
        const int first = o.frame(ownLate, 0.0); // the game's own picture late: two, at once
        ownLate.started = 2;
        int after = first;
        for (int i = 0; i < 3; ++i)
            after = o.frame(ownLate, 0.0); // and late again in the next three frames
        check(first == 2 && after == 2,
              "v3.15 trouble: after the count was lowered, the game's own pictures late in a row do not lower it again at once");
        o.frame(ownLate, 0.0);
        const int fifth = o.frame(ownLate, 0.0);
        check(fifth == 1 && o.why() == FrameBudget::Why::Lost,
              "v3.15 trouble: five such moments at the new count: one fewer, as for lost pictures");
        // One clean frame at the new count: the hiccup is over, and trouble counts at once again.
        FrameBudget c;
        c.configure(true, k240, kField, 5);
        c.cost(5.0);
        c.frame(calm(0), 0.0);
        ownLate.started = 3;
        c.frame(ownLate, 0.0);                    // two
        ownLate.started = 2;
        c.frame(ownLate, 0.0);                    // still the hiccup
        const int clean = c.frame(calm(2), 0.0);  // a frame at two without trouble: the hiccup is not over with it
        const int still = c.frame(ownLate, 0.0);  // the game's own pictures are still late: counted, not at once
        c.ownInTime();                            // one of the game's own pictures in time again: the hiccup is over
        const int again = c.frame(ownLate, 0.0);  // new trouble: at once
        check(clean == 2 && still == 2 && again == 1 && c.why() == FrameBudget::Why::OwnLate,
              "v3.16 trouble: the hiccup is over when one of the game's own pictures is in time again, not after one clean frame; then trouble counts at once again");
        // The game itself held up is never waited on: at once, also right after a lowering.
        FrameBudget g;
        g.configure(true, k240, kField, 5);
        g.cost(5.0);
        g.frame(calm(0), 0.0);
        ownLate.started = 3;
        g.frame(ownLate, 0.0);                    // two
        check(g.frame(heldUpAt(2), 0.0) == 1 && g.why() == FrameBudget::Why::HeldUp,
              "v3.15 trouble: the game held up right after a lowering: one fewer at once, as always");
    }
    {
        // Amendment v3.15, step 5: "another scene" is read from a picture's cost over the last second, not from the
        // last pictures. (Measured 2026-11-16 at 4X: the cost went between 2.7 and 3.5 ms, so what a failed raise
        // had taught was forgotten within a second: two a frame was tried six times in nine seconds.)
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        for (int i = 0; i < 60; ++i)
            b.cost(3.0);                       // a second of pictures at 3 ms
        b.frame(calm(0), 0.0);                 // three
        b.frame(heldUpAt(3), 0.0);             // two
        for (int i = 0; i < 10; ++i)
        {
            b.cost(3.0);
            b.frame(calm(2, 6.0), 0.0);        // up to three on evidence
        }
        const int raised = b.count();
        b.frame(heldUpAt(3), 0.0);             // the raise failed: twice the room is asked of the next one
        const double asked = b.roomAsked(3);
        bool kept = true;
        for (int i = 0; i < 150; ++i)
        {
            b.cost((i / 25) % 2 == 0 ? 3.5 : 2.7); // half a second at 3.5 ms, half a second at 2.7 ms, and so on
            b.frame(calm(2, 2.0), 0.0);            // (no room for a third: only the lesson is looked at)
            kept = b.roomAsked(3) == 2.0 && kept;
        }
        check(raised == 3 && asked == 2.0 && kept,
              "v3.15: a cost that wavers within a second does not make a failed raise forgotten");
        for (int i = 0; i < 60; ++i)
        {
            b.cost(4.0);                       // a second at a third more: another scene
            b.frame(calm(2, 2.0), 0.0);
        }
        check(b.roomAsked(3) == 1.0, "v3.15: a picture's cost a third higher over a second: another scene, the lesson is forgotten");
    }

    {
        // Amendment v3.16 (approved 2026-11-16): the count is only as high as the graphics card has time for: nine
        // tenths of a game frame, less the card's time for the game's own drawing, divided by its time for an
        // in-between picture.
        const auto card = [](FrameBudget &b, double own, double picture, int times) {
            for (int i = 0; i < times; ++i)
            {
                b.cardOwn(own);
                b.cardPicture(picture);
            }
        };
        FrameBudget light;
        light.configure(true, k240, kField, 5);
        light.cost(3.0);
        card(light, 4.5, 4.6, 20); // the light parts of the test battle at 4X
        check(light.frame(calm(0), 0.0) == 2,
              "v3.16 card: the game's own drawing 4.5 ms and a picture 4.6 ms: two in-between pictures a frame, not three (13.7 ms of 18, not 18.3)");
        // The scene gets heavier: fewer at once, before pictures are lost.
        card(light, 6.5, 7.2, 30);
        check(light.frame(calm(2), 0.0) == 1 && light.why() == FrameBudget::Why::Card,
              "v3.16 card: a heavier scene (6.5 ms and 7.2 ms): one a frame at once, by the card");
        // No raise beyond the limit, whatever room the frames have.
        bool one = true;
        for (int i = 0; i < 40; ++i)
        {
            card(light, 6.5, 7.2, 1);
            one = light.frame(calm(1, 15.0), 0.0) == 1 && one;
        }
        check(one, "v3.16 card: no raise beyond what the card has time for, whatever room the frames have");
        // Lighter again: the limit rises as the times come down, and the evidence raises the count.
        int back = 1;
        for (int i = 0; i < 120 && back == 1; ++i)
        {
            card(light, 4.5, 4.6, 1);
            back = light.frame(calm(1, 15.0), 0.0);
        }
        check(back == 2, "v3.16 card: a lighter scene: the limit rises again and the evidence raises the count");
        // One slow picture is not the scene.
        FrameBudget spike;
        spike.configure(true, k240, kField, 5);
        spike.cost(3.0);
        card(spike, 4.5, 4.6, 20);
        spike.frame(calm(0), 0.0);
        spike.cardPicture(17.0); // measured: single pictures took the card up to 17 ms
        check(spike.frame(calm(2), 0.0) == 2, "v3.16 card: one picture that took the card 17 ms does not lower the count");
        // Where the card has time to spare (1X) there is no limit by it.
        FrameBudget spare;
        spare.configure(true, k240, kField, 5);
        spare.cost(3.0);
        card(spare, 0.6, 0.9, 20);
        check(spare.frame(calm(0), 0.0) == 3, "v3.16 card: small card times: no limit by the card");
        // A raise the card's limit takes back within fifty frames has failed, as one that trouble takes back.
        FrameBudget failed;
        failed.configure(true, k240, kField, 5);
        failed.cost(3.0);
        card(failed, 5.0, 5.0, 20);                  // two fit, with room to spare (15 ms of 16.2)
        failed.frame(calm(0), 0.0);                  // two
        failed.frame(heldUpAt(2), 0.0);              // one
        int up = 1;
        for (int i = 0; i < 12 && up == 1; ++i)
            up = failed.frame(calm(1, 15.0), 0.0);   // back to two on evidence
        card(failed, 6.5, 7.2, 30);                  // the scene gets heavier right after
        const int down = failed.frame(calm(2), 0.0);
        check(up == 2 && down == 1 && failed.why() == FrameBudget::Why::Card && failed.roomAsked(2) == 2.0,
              "v3.16 card: a raise that the card's limit takes back within fifty frames asks twice the room the next time");
    }

    {
        // Amendment v3.16, corrected with the owner's word (2026-11-16): the count is raised only when the higher
        // count fits the card with a tenth to spare, and lowered only past the limit itself. (Measured 2026-11-16
        // at 4X: in the heavy part of the test battle the game's own drawing took the card 5.3 ms and a picture
        // 6.3 ms: two a frame are 17.9 ms of the 18 allowed. At one a frame the times said two fit by a hair, at
        // two they said it did not: raised and taken back six times in nine seconds.)
        const auto card = [](FrameBudget &b, double own, double picture, int times) {
            for (int i = 0; i < times; ++i)
            {
                b.cardOwn(own);
                b.cardPicture(picture);
            }
        };
        FrameBudget edge;
        edge.configure(true, k240, kField, 5);
        edge.cost(3.0);
        card(edge, 5.3, 6.3, 20);
        const int first = edge.frame(calm(0), 0.0);
        bool rests = first == 1;
        for (int i = 0; i < 60; ++i)
        {
            card(edge, 5.3, 6.3, 1);
            rests = edge.frame(calm(1, 15.0), 0.0) == 1 && rests;
        }
        check(rests, "v3.16 raise: two a frame would take 17.9 ms of the 18: no raise, the count rests at one");
        // The same in the light parts with three: 4.0 + 3 x 4.25 = 16.75 ms is within the limit, but not with a
        // tenth to spare (16.2 ms).
        FrameBudget three;
        three.configure(true, k240, kField, 5);
        three.cost(3.0);
        card(three, 4.0, 4.25, 20);
        bool two = three.frame(calm(0), 0.0) == 2;
        for (int i = 0; i < 60; ++i)
        {
            card(three, 4.0, 4.25, 1);
            two = three.frame(calm(2, 15.0), 0.0) == 2 && two;
        }
        check(two, "v3.16 raise: three a frame would take 16.75 ms: within the limit, but not with a tenth to spare: the count rests at two");
        // With room to spare the count is raised as before.
        FrameBudget roomy;
        roomy.configure(true, k240, kField, 5);
        roomy.cost(3.0);
        card(roomy, 4.4, 4.6, 20);
        roomy.frame(calm(0), 0.0);       // two
        roomy.frame(heldUpAt(2), 0.0);   // one
        int up = 1;
        for (int i = 0; i < 12 && up == 1; ++i)
        {
            card(roomy, 4.4, 4.6, 1);
            up = roomy.frame(calm(1, 15.0), 0.0);
        }
        check(up == 2, "v3.16 raise: two a frame take 13.6 ms: the evidence raises the count");
        // Between the two limits a count that is in force stays: it is lowered only past the limit itself.
        FrameBudget stays;
        stays.configure(true, k240, kField, 5);
        stays.cost(3.0);
        card(stays, 4.4, 4.6, 20);
        stays.frame(calm(0), 0.0);       // two
        card(stays, 5.0, 6.4, 40);       // 17.8 ms with two: past the room to spare, within the limit
        const int kept = stays.frame(calm(2), 0.0);
        card(stays, 5.3, 6.6, 40);       // 18.5 ms: past the limit
        const int lowered = stays.frame(calm(2), 0.0);
        check(kept == 2 && lowered == 1 && stays.why() == FrameBudget::Why::Card,
              "v3.16 raise: a count in force stays between the two limits and is lowered only past the limit itself");
    }

    {
        // Amendment v3.16, with the owner's word of 2026-11-16 ("Do 1"): the count remembers what one more picture
        // cost the card. (Measured 2026-11-16 at 4X: at one a frame the game's own drawing 5.39 ms and a picture
        // 5.38 ms said two fit with room to spare; at two a frame they were 5.85 and 6.15 ms and did not fit. Raised
        // and taken back twice within a second, and twice more with three in the light part.)
        const auto frame = [](FrameBudget &b, double own, double picture, int started) {
            b.cardOwn(own);
            b.cardPicture(picture);
            FrameBudget::Before before;
            before.started = started;
            before.room = 15.0;
            return b.frame(before, 0.0);
        };
        FrameBudget b;
        b.configure(true, k240, kField, 5);
        b.cost(3.0);
        for (int i = 0; i < 20; ++i)
        {
            b.cardOwn(6.5);
            b.cardPicture(6.5);
        }
        int count = b.frame(calm(0), 0.0); // a heavy scene: one a frame
        const int heavy = count;
        int raisedAfter = 0;
        for (; raisedAfter < 60 && count == 1; ++raisedAfter)
            count = frame(b, 5.0, 5.0, 1); // lighter: two fit with room to spare (15 ms of 16.2)
        const int raised = count;
        int backAfter = 0;
        for (; backAfter < 60 && count == 2; ++backAfter)
            count = frame(b, 5.9, 6.3, 2); // but at two a frame the card's times are longer: 18.5 ms, past the limit
        const bool takenBack = heavy == 1 && raised == 2 && count == 1 && b.why() == FrameBudget::Why::Card && backAfter < 50;
        check(takenBack && b.growthPicture(2) > 1.05 && b.growthOwn(2) > 1.02 && b.growthPicture(1) == 1.0,
              "v3.16 growth: a raise the card's limit takes back leaves what one more picture cost: how much longer the card's times were at two a frame");
        bool rests = true;
        for (int i = 0; i < 150; ++i)
            rests = frame(b, 5.0, 5.0, 1) == 1 && rests; // the same times as before the raise
        check(takenBack && rests, "v3.16 growth: at the times that led to the failed raise, two a frame are not tried again");
        int again = 1;
        for (int i = 0; i < 150 && again == 1; ++i)
            again = frame(b, 4.3, 4.3, 1); // lighter still: two fit, room to spare, with the times that much longer
        check(takenBack && again == 2, "v3.16 growth: when two fit with the times that much longer, the count is raised");
        // A raise that holds is measured too, and puts a figure that was too high right.
        const double before = b.growthPicture(2);
        for (int i = 0; i < 30; ++i)
            again = frame(b, 4.35, 4.4, 2); // at two a frame the times are hardly longer in this scene
        check(takenBack && again == 2 && b.growthPicture(2) < before && b.growthPicture(2) < 1.1 && b.growthPicture(2) >= 1.0,
              "v3.16 growth: a raise that holds is measured after twenty frames, and a figure that was too high comes down");
    }

    std::printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
