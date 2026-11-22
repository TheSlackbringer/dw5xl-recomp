// Issue 049 Part 2, amendment v3.5: the display's clock (runtime/ps2_display_clock.h). No display and no clock:
// refresh reports are made up here.
//  - the test display's description is read ("60", "follow", "follow:240"), nonsense is refused;
//  - the first refresh after a time;
//  - a fixed-rate display's period and refresh instants from late and missing reports;
//  - reports that name their refresh (X11 Present events) give the system's own refresh numbers.
#include "runtime/ps2_display_clock.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace ps2x::display_clock;

namespace
{
    int failures = 0;
    void check(bool ok, const std::string &what)
    {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
        failures += ok ? 0 : 1;
    }

    // A fixed sequence of numbers in [0, 1) (the same on every machine).
    struct Sequence
    {
        uint32_t state = 12345u;
        double next()
        {
            state = state * 1664525u + 1013904223u;
            return static_cast<double>(state >> 8) / 16777216.0;
        }
    };
}

int main()
{
    {
        Grid a, b, c, d;
        const bool fixed = parseTestDisplay("60", 500.0, a);
        const bool follows = parseTestDisplay("follow", 500.0, b);
        const bool capped = parseTestDisplay("follow:240", 500.0, c);
        check(fixed && !a.follows && std::fabs(a.periodMs - 1000.0 / 60.0) < 1e-9 && a.originMs == 500.0,
              "test display \"60\": a fixed-rate display, 16.67 ms per refresh, refresh 0 now");
        check(follows && b.follows && b.periodMs == 0.0 && capped && c.follows && std::fabs(c.periodMs - 1000.0 / 240.0) < 1e-9,
              "test display \"follow\" and \"follow:240\": a display that follows the window, with or without a top rate");
        check(!parseTestDisplay("", 0.0, d) && !parseTestDisplay("abc", 0.0, d) && !parseTestDisplay("0", 0.0, d) &&
                  !parseTestDisplay("follow240", 0.0, d) && !parseTestDisplay("60hz", 0.0, d) && !parseTestDisplay(nullptr, 0.0, d),
              "a test display that is not understood is refused");
    }
    {
        Grid grid;
        grid.periodMs = 10.0;
        grid.originMs = 5.0;
        check(refreshAfter(grid, 5.0) == 1 && refreshAfter(grid, 14.9) == 1 && refreshAfter(grid, 15.0) == 2 &&
                  refreshAfter(grid, -7.0) == -1 && instantOf(grid, 2) == 25.0,
              "the first refresh strictly after a time (a time exactly on a refresh gives the next one)");
    }
    {
        // 240 Hz as Windows names it (4.16670 ms); each report up to 0.3 ms late, one in twenty missing.
        const double period = 4.16670, origin = 123.4;
        Estimator clock(1000.0 / 240.0);
        Sequence random;
        check(!clock.settled(), "no reports yet: the clock is not settled");
        int64_t last = 0;
        for (int64_t n = 0; n < 400; ++n)
        {
            const double late = random.next() * 0.3;
            if (random.next() < 0.05)
                continue;
            clock.report(origin + period * static_cast<double>(n) + late);
            last = n;
        }
        const Grid grid = clock.grid();
        // The estimator counts from its first report; find the refresh number it gives the last one.
        const int64_t own = refreshAfter(grid, origin + period * static_cast<double>(last) - period / 2.0);
        const double next = instantOf(grid, own + 1), truth = origin + period * static_cast<double>(last + 1) + 0.15;
        check(clock.settled() && std::fabs(grid.periodMs - period) < 5e-4,
              "late and missing reports: the period is found to better than 0.0005 ms");
        check(std::fabs(next - truth) < 0.05 && clock.spreadMs() > 0.05 && clock.spreadMs() < 0.12,
              "and the next refresh is foreseen within 0.05 ms of where the reports put it (their usual lateness included)");
    }
    {
        // A nominal period that is 1 % off still finds the real one.
        const double period = 16.6833;
        Estimator clock(16.85);
        for (int n = 0; n < 240; ++n)
            clock.report(50.0 + period * n);
        check(clock.settled() && std::fabs(clock.grid().periodMs - period) < 1e-6,
              "a nominal period 1 % off: the real period is found");
    }
    {
        // Reports that name their refresh (X11 Present events): exact, with gaps.
        const double period = 1000.0 / 144.0, origin = -2000.0;
        Estimator clock(period);
        for (int64_t msc = 700000; msc < 700300; msc += (msc % 7 == 0 ? 2 : 1))
            clock.report(msc, origin + period * static_cast<double>(msc));
        clock.report(int64_t(700100), 0.0); // an old report is left out
        const Grid grid = clock.grid();
        check(clock.settled() && std::fabs(instantOf(grid, 701000) - (origin + period * 701000.0)) < 1e-4 &&
                  clock.spreadMs() < 1e-6,
              "named refreshes: the grid uses the system's own refresh numbers");
    }
    // ---- A real display's clock from the driver's reports (amendment v3.12, step 5) ----
    // A fixed-rate display as the driver reports it: refresh k is at origin + k * period, and a picture handed over
    // at `called` is shown by the first refresh whose deadline (its instant less `lead`) has not passed.
    struct FixedDisplay
    {
        double period, origin, lead;
        double shownAt(double called) const
        {
            return origin + std::ceil((called + lead - origin) / period) * period;
        }
    };
    {
        // The game's own pictures, about 50 a second at any time between two refreshes.
        const FixedDisplay display{4.1668, 1000.0, 4.9};
        RealDisplay clock;
        Grid grid;
        clock.report({1, 1.0, 5.0});
        check(!clock.grid(grid) && clock.kind() == RealDisplay::Kind::Unknown,
              "a real display: nothing is known without the driver's refresh time");
        clock.refresh(display.period);
        Sequence noise;
        double called = 1003.3;
        uint64_t present = 0;
        for (int n = 0; n < 11; ++n)
        {
            called += 19.0 + 2.0 * noise.next();
            clock.report({++present, called, display.shownAt(called) + (noise.next() - 0.5) * 0.1});
        }
        check(!clock.grid(grid), "... and nothing from fewer than twelve reports");
        for (int n = 0; n < 200; ++n)
        {
            called += 19.0 + 2.0 * noise.next();
            clock.report({++present, called, display.shownAt(called) + (noise.next() - 0.5) * 0.1});
        }
        const bool known = clock.grid(grid);
        check(known && clock.kind() == RealDisplay::Kind::Fixed && !grid.follows,
              "a real fixed-rate display is recognised from the reports");
        check(known && std::fabs(grid.periodMs - display.period) < 0.002, "... its refresh time is found");
        check(std::fabs(clock.leadMs() - display.lead) < 0.3, "... and the time from a hand-over deadline to its refresh");
        bool meant = known;
        const int64_t first = refreshAfter(grid, called) + 1;
        for (int64_t n = first; meant && n < first + 50; ++n)
            meant = std::fabs(display.shownAt(instantOf(grid, n) - kAimBeforeDeadline * grid.periodMs) - (instantOf(grid, n) + clock.leadMs())) < 0.3;
        check(meant, "... a picture handed over soon after the deadline before its own is shown by its own deadline's refresh");
        clock.refresh(display.period + 0.0002);
        check(clock.grid(grid) && clock.kind() == RealDisplay::Kind::Fixed,
              "... the driver's small corrections of its refresh time do not start the clock anew");

        // Then pictures aimed with the clock's own grid, every second refresh, 4000 in a row (half a minute): each
        // is shown by its refresh, and the lead stays where it was (aimed pictures say nothing new about it).
        const double leadBefore = clock.leadMs();
        int wrong = 0, made = 0;
        double moved = 0.0;
        int64_t refresh = refreshAfter(grid, called) + 2;
        for (; made < 4000 && clock.grid(grid); ++made, refresh += 2)
        {
            const double at = instantOf(grid, refresh);
            called = at - kAimBeforeDeadline * grid.periodMs + noise.next() * 0.4; // never early: the window waits for the time
            const double out = display.shownAt(called) + (noise.next() - 0.5) * 0.1;
            wrong += std::fabs(out - (at + clock.leadMs())) > 0.5 * grid.periodMs ? 1 : 0;
            clock.report({++present, called, out, at});
            moved = std::fmax(moved, std::fabs(clock.leadMs() - leadBefore));
        }
        check(made == 4000 && wrong == 0, "pictures aimed with the clock's own grid: each of 4000 is shown by its refresh");
        check(moved < 1e-9 && clock.aimedMissed() == 0, "... and the lead does not wander while they are shown");
    }
    {
        // The system shows some pictures a refresh late (a busy compositor): the lead holds.
        const FixedDisplay display{4.1668, 500.0, 4.9};
        RealDisplay clock;
        clock.refresh(display.period);
        Sequence noise;
        double called = 503.0;
        for (uint64_t n = 1; n <= 300; ++n)
        {
            called += 19.0 + 2.0 * noise.next();
            const double late = n % 20 == 0 ? display.period : 0.0;
            clock.report({n, called, display.shownAt(called) + late + (noise.next() - 0.5) * 0.1});
        }
        Grid grid;
        check(clock.grid(grid) && std::fabs(clock.leadMs() - display.lead) < 0.4,
              "one picture in twenty shown a refresh late: the lead holds");
    }
    {
        // The window is shown another way from now on (the lead is much shorter, as when a window goes straight to
        // the display, or much longer): the aimed pictures miss their refresh, the lead is learned from them, and
        // they are shown by their refresh again. (A lead that grows by less than the room a hand-over has is not
        // seen this way: some pictures come a refresh late until the clock starts anew; work log 2026-11-14.)
        for (const double newLead : {1.0, 9.5})
        {
        FixedDisplay display{4.1668, 0.0, 4.9};
        RealDisplay clock;
        clock.refresh(display.period);
        Sequence noise;
        double called = 3.0;
        uint64_t present = 0;
        for (int n = 0; n < 200; ++n)
        {
            called += 19.0 + 2.0 * noise.next();
            clock.report({++present, called, display.shownAt(called) + (noise.next() - 0.5) * 0.1});
        }
        Grid grid;
        bool known = clock.grid(grid);
        display.lead = newLead;
        int64_t refresh = known ? refreshAfter(grid, called) + 2 : 0;
        int wrongLate = 0;
        for (int n = 0; n < 400 && known; ++n, refresh += 2)
        {
            const double at = instantOf(grid, refresh);
            called = at - kAimBeforeDeadline * grid.periodMs + noise.next() * 0.4;
            const double out = display.shownAt(called) + (noise.next() - 0.5) * 0.1;
            if (n >= 200)
                wrongLate += std::fabs(out - (at + clock.leadMs())) > 0.5 * grid.periodMs ? 1 : 0;
            clock.report({++present, called, out, at});
            known = clock.grid(grid);
        }
        check(known && wrongLate == 0 && clock.aimedMissed() == 0,
              std::string("the lead changed to ") + (newLead < 4.9 ? "a shorter" : "a longer") +
                  " one: after the aimed pictures missed, it is learned again and they are shown by their refresh");
        }
    }
    {
        // A display that follows the window: a picture is on screen when it is handed over (the reports name a
        // time a little before or after the hand-over), 50 a second.
        RealDisplay clock;
        clock.refresh(1000.0 / 240.0);
        Sequence noise;
        double called = 100.0;
        for (uint64_t n = 1; n <= 60; ++n)
        {
            called += 20.0 + (noise.next() - 0.5) * 0.3;
            clock.report({n, called, called - 2.0 + noise.next()});
        }
        Grid grid;
        check(clock.grid(grid) && clock.kind() == RealDisplay::Kind::Follows && grid.follows &&
                  std::fabs(grid.periodMs - 1000.0 / 240.0) < 1e-9,
              "a display that follows the window is recognised, with the driver's refresh time as its shortest");
        // A long silence (the window was minimised): what was known is dropped until new reports are in.
        called += 3000.0;
        clock.report({61, called, called - 2.0});
        check(!clock.grid(grid) && clock.kind() == RealDisplay::Kind::Unknown, "after a long silence the display is unknown again");
    }
    {
        // Reports that lie on a grid of another refresh time than the driver's are not taken for its grid.
        RealDisplay clock;
        clock.refresh(1000.0 / 240.0);
        for (uint64_t n = 1; n <= 100; ++n)
            clock.report({n, 4.2 * 5.0 * static_cast<double>(n), 4.2 * 5.0 * static_cast<double>(n) + 6.0});
        Grid grid;
        check(!clock.grid(grid) || grid.follows || std::fabs(grid.periodMs - 1000.0 / 240.0) < 0.005 * 1000.0 / 240.0,
              "a grid with another refresh time than the driver's is never handed out as fixed");
    }
    {
        Grid grid;
        publish(Grid{false, 10.0, 0.0});
        const bool was = published(grid);
        withdraw();
        check(was && !published(grid), "a published display can be withdrawn");
    }
    {
        // Issue 049 v3.14 (2026-11-16), v3.15: the earliest the window can show a field's own picture is the middle
        // one of the last such times: one slow turn does not move it, and when the times change it follows fully.
        // (Measured 2026-11-15 at 4X: as a smoothed mean it went to 33 ms in two seconds of slow presents, and the
        // time line then needed six seconds to come back.)
        for (int i = 0; i < 20; ++i)
            noteOwnReady(3.0);
        const double usual = ownEarliestMs();
        noteOwnReady(80.0);
        const double afterOne = ownEarliestMs();
        for (int i = 0; i < 15; ++i)
            noteOwnReady(9.0);
        const double changed = ownEarliestMs();
        noteOwnReady(150.0); // not a picture at its time (a pause, a load): left out
        noteOwnReady(-1.0);
        check(std::fabs(usual - 3.0) < 1e-9 && std::fabs(afterOne - 3.0) < 1e-9 && std::fabs(changed - 9.0) < 1e-9 &&
                  std::fabs(ownEarliestMs() - 9.0) < 1e-9,
              "the earliest the window can show a field's own picture: one slow turn does not move it; fifteen at another time do, fully");
    }
    {
        // Amendment v3.15: the game's own picture held up. One presented more than a quarter field after its place
        // counts, and so does a field whose own picture was not shown at all.
        const uint64_t before = ownLateCount();
        noteOwnShown(0.2, 20.0);  // at its place
        noteOwnShown(3.0, 20.0);  // a little late
        noteOwnShown(-4.0, 20.0); // (never before its place; a negative number is not late)
        const uint64_t little = ownLateCount() - before;
        noteOwnShown(6.5, 20.0);  // more than a quarter field (5 ms) after its place
        const uint64_t late = ownLateCount() - before;
        noteOwnShown(6.5, 0.0);   // no field length given: not judged
        noteOwnShown(400.0, 20.0); // a pause, a load: not a picture at its time
        noteOwnLate(2u);          // two fields whose own pictures were not shown
        check(little == 0u && late == 1u && ownLateCount() - before == 3u,
              "the game's own picture held up: presented a quarter field after its place counts, a little later does not; fields not shown count");
    }
    {
        // Amendment v3.15: the first refresh at or after a time (the game's own picture on a fixed-rate display is
        // shown by the first refresh at or after its place).
        Grid grid;
        grid.periodMs = 10.0;
        grid.originMs = 5.0;
        check(refreshAtOrAfter(grid, 15.0) == 1 && refreshAtOrAfter(grid, 15.001) == 2 && refreshAtOrAfter(grid, 5.0) == 0 &&
                  refreshAtOrAfter(grid, 5.2) == 1 && refreshAtOrAfter(grid, -7.0) == -1,
              "the first refresh at or after a time (a time exactly on a refresh gives that one)");
    }
    {
        // Amendment v3.15: the places of the game's own pictures, by the field their frame was sent in.
        forgetAnnounced();
        double at = 0.0;
        const bool none = takeOwnPlace(100u, at);
        announceOwn(100u, 2050.0);
        announceOwn(101u, 2070.0);
        announceOwn(102u, 2090.0);
        const bool have = takeOwnPlace(100u, at) && at == 2050.0;
        const bool once = !takeOwnPlace(100u, at);
        const bool later = takeOwnPlace(102u, at) && at == 2090.0; // field 101's picture never came
        const bool passed = !takeOwnPlace(101u, at);
        announceOwn(103u, 2110.0);
        announceOwn(104u, 2130.0);
        voidFrom(2120.0); // the time line moved on: places from that instant on are void
        const bool kept = takeOwnPlace(103u, at) && at == 2110.0;
        const bool voided = !takeOwnPlace(104u, at);
        announceOwn(105u, 2150.0);
        forgetAnnounced();
        check(!none && have && once && later && passed && kept && voided && !takeOwnPlace(105u, at),
              "the game's own picture's place: taken once by its field; a field passed over is forgotten; void when the line moves on");
    }
    // (The window's turns by instants of v3.15 to v3.19, display_clock::nextTurn, and their checks: taken out with
    // amendment v3.20 on 2026-11-18; the loop's turn is checked below.)
    {
        // Amendment v3.16: the graphics card's time for a piece of work, from the order in which it finished them.
        // (Measured 2026-11-16 at 4X: the second in-between picture of a frame was finished 4.8 ms after the first,
        // though it had been sent to the card long before the first was finished.)
        CardClock card;
        const double idle = card.add(1000.0, 1005.0);   // sent to an idle card: 5 ms
        const double queued = card.add(1002.0, 1011.0); // sent while the card was busy: from the piece before it, 6 ms
        const double later = card.add(1020.0, 1024.0);  // the card was idle again: from when it was sent, 4 ms
        const double same = card.add(1020.5, 1024.0);   // finished with the piece before it: it took nothing more
        check(std::fabs(idle - 5.0) < 1e-9 && std::fabs(queued - 6.0) < 1e-9 && std::fabs(later - 4.0) < 1e-9 && same == 0.0,
              "the card's time for a piece: from when it was sent, or from when the piece before it was finished, whichever is later");
        check(std::fabs(idle + queued + later + same - 15.0) < 1e-9, "the card's times of the pieces add up to no more than the time it was busy");
        const double before = card.add(1021.0, 1023.0); // told late: it was finished before the piece told last
        check(before == 0.0 && card.disordered() == 1u, "a piece told out of order takes nothing and is counted");
        card.reset();
        check(std::fabs(card.add(2000.0, 2003.0) - 3.0) < 1e-9 && card.disordered() == 0u, "after a reset the card's clock starts anew");
    }
    {
        // Amendment v3.16: the game's own pictures presented in time are counted (a hiccup is over with one), and
        // the card's times go from the window to the code that decides the count.
        const uint64_t inTime = ownInTimeCount(), late = ownLateCount();
        noteOwnShown(0.3, 20.0);  // at its place
        noteOwnShown(-2.0, 20.0); // handed over before its refresh
        noteOwnShown(7.0, 20.0);  // late
        noteOwnShown(0.3, 0.0);   // no field length: not judged
        check(ownInTimeCount() - inTime == 2u && ownLateCount() - late == 1u,
              "the game's own pictures presented in time are counted, the late ones as before");
        std::vector<double> own, pictures;
        takeCardTimes(own, pictures);
        own.clear();
        pictures.clear();
        noteCardOwn(4.5);
        noteCardPicture(4.6);
        noteCardPicture(4.8);
        takeCardTimes(own, pictures);
        const bool told = own.size() == 1u && own[0] == 4.5 && pictures.size() == 2u && pictures[0] == 4.6 && pictures[1] == 4.8;
        takeCardTimes(own, pictures);
        check(told && own.size() == 1u && pictures.size() == 2u, "the card's times are handed on once, oldest first");
    }
    // Amendment v3.19: an own picture is shown at its turn only when the picture on screen shows an older moment.
    check(ownStandsIn(100.0, 95.0), "v3.19: the picture on screen is older than the own picture's moment: it stands in");
    check(!ownStandsIn(100.0, 105.0), "v3.19: a later moment is on screen (the in-between picture came): it is not shown");
    check(!ownStandsIn(100.0, 100.0), "v3.19: the same moment is on screen: it is not shown again");
    // (G's decision with its fallback, display_clock::ownTurn: taken out with amendment v3.20; ownShownInLoop below.)
    // ---- Amendment v3.20 (approved 2026-11-18): the window's showing of the loop's pictures ----
    {
        const auto near = [](double a, double b) { return std::fabs(a - b) < 1e-6; };
        const auto fixedAt = [](double hz) { Grid g; g.follows = false; g.periodMs = 1000.0 / hz; g.originMs = 0.0; return g; };
        const auto following = [](double topHz) { Grid g; g.follows = true; g.periodMs = topHz > 0.0 ? 1000.0 / topHz : 0.0; return g; };
        // Shows `n` pictures, each ready `readyAfter` ms after the one before was aimed at (`firstReady` for the first);
        // the instants they were aimed at.
        const auto show = [](const Grid &g, double step, int n, double firstReady, double readyAfter) {
            std::vector<double> at;
            LoopLast last;
            double ready = firstReady;
            for (int i = 0; i < n; ++i) {
                double slot = 0.0;
                const double aimed = loopDue(g, last, step, ready, slot);
                at.push_back(aimed);
                last.have = true;
                last.slotMs = slot;
                last.atMs = aimed;
                ready = aimed + readyAfter;
            }
            return at;
        };
        const auto gaps = [](const std::vector<double> &at, double &least, double &most) {
            least = 1e9;
            most = 0.0;
            for (size_t i = 1; i < at.size(); ++i) {
                least = std::min(least, at[i] - at[i - 1]);
                most = std::max(most, at[i] - at[i - 1]);
            }
        };
        double least = 0.0, most = 0.0;
        const Grid g240 = fixedAt(240.0);
        {
            const std::vector<double> at = show(g240, 12.5, 20, 13.0, 1.0);
            gaps(at, least, most);
            check(near(at[0], 1000.0 / 240.0 * 4.0) && near(least, 12.5) && near(most, 12.5),
                  "v3.20: 80 on a fixed 240 Hz display, pictures ready early: the first at the refresh after it is ready, "
                  "then every third refresh (12.5 ms)");
        }
        {
            const std::vector<double> at = show(fixedAt(144.0), 1000.0 / 60.0, 31, 0.5, 1.0);
            gaps(at, least, most);
            const double average = (at.back() - at.front()) / 30.0;
            check(least > 1000.0 / 144.0 * 2.0 - 1e-6 && most < 1000.0 / 144.0 * 3.0 + 1e-6 && std::fabs(average - 1000.0 / 60.0) < 0.3,
                  "v3.20: 60 on a fixed 144 Hz display: two or three refreshes apart, 60 a second on average (average " +
                      std::to_string(average) + " ms)");
        }
        {
            // 80 on 240: the picture after one at refresh 3 is ready only 1 ms after refresh 7: shown at refresh 8, and
            // the next one no sooner than 12.5 ms after that.
            LoopLast last;
            last.have = true;
            last.slotMs = last.atMs = instantOf(g240, 3);
            double slot = 0.0;
            const double late = loopDue(g240, last, 12.5, instantOf(g240, 7) + 1.0, slot);
            LoopLast after;
            after.have = true;
            after.slotMs = slot;
            after.atMs = late;
            double slot2 = 0.0;
            const double next = loopDue(g240, after, 12.5, late + 1.0, slot2);
            check(near(late, instantOf(g240, 8)) && next - late >= 12.5 - 1e-6 && near(next, instantOf(g240, 11)),
                  "v3.20: a late picture at 80 is shown at the first refresh after it is ready (8), the next one step later "
                  "(11): one longer gap, never a shorter one");
        }
        {
            const std::vector<double> at = show(g240, 0.0, 12, 13.0, 0.5);
            gaps(at, least, most);
            check(near(least, 1000.0 / 240.0) && near(most, 1000.0 / 240.0),
                  "v3.20: no limit (the screen's rate, UNLOCKED) on a fixed 240 Hz display, pictures ready in time: one at "
                  "every refresh, never two at one");
            LoopLast last;
            last.have = true;
            last.slotMs = last.atMs = instantOf(g240, 3);
            double slot = 0.0;
            check(near(loopDue(g240, last, 0.0, instantOf(g240, 6) + 0.5, slot), instantOf(g240, 7)),
                  "v3.20: no limit, a picture ready after refresh 6: shown at refresh 7 (the first it can make)");
        }
        {
            const std::vector<double> capped = show(following(240.0), 1000.0 / 120.0, 12, 10.0, 1.0);
            gaps(capped, least, most);
            const bool even = near(least, 1000.0 / 120.0) && near(most, 1000.0 / 120.0);
            const std::vector<double> free = show(following(240.0), 0.0, 12, 10.0, 1.0);
            double freeLeast = 0.0, freeMost = 0.0;
            gaps(free, freeLeast, freeMost);
            const std::vector<double> unlocked = show(following(0.0), 0.0, 12, 10.0, 1.0);
            double unLeast = 0.0, unMost = 0.0;
            gaps(unlocked, unLeast, unMost);
            check(even && near(freeLeast, 1000.0 / 240.0) && near(freeMost, 1000.0 / 240.0) && near(unLeast, 1.0) && near(unMost, 1.0),
                  "v3.20: a display that follows the window: 120 every 8.33 ms; no limit at its top rate (4.17 ms); with no top "
                  "rate (UNLOCKED, VSYNC off) each as soon as it is ready");
        }
        {
            LoopLast none;
            double slot = 0.0;
            check(near(loopDue(g240, none, 12.5, 13.0, slot), instantOf(g240, 4)) && near(slot, 13.0),
                  "v3.20: the first picture: at the first refresh at or after it is ready; its slot is when it was ready");
        }
        // The window's turn (loopTurn, 2026-11-18 13:55: the short check showed the rhythm slipping when the window woke
        // late, and UNLOCKED held to a following display's top rate).
        {
            const Grid f240 = following(240.0);
            LoopLast last;
            last.have = true;
            last.slotMs = last.atMs = 100.0;
            // 120: the picture was finished at 95; the window, due to wake at 107.333, woke 0.3 ms late.
            const LoopTurn late = loopTurn(f240, last, 1000.0 / 120.0, false, 95.0, 107.633, 1.0, 1.0);
            check(late.present && near(late.slotMs, 100.0 + 1000.0 / 120.0) && near(late.aimedMs, 100.0 + 1000.0 / 120.0),
                  "v3.20: a picture finished in time keeps its slot (108.333) when the window wakes 0.3 ms late: the rhythm "
                  "does not slip (got slot " + std::to_string(late.slotMs) + ")");
            const LoopTurn early = loopTurn(f240, last, 1000.0 / 120.0, false, 95.0, 104.0, 1.0, 1.0);
            check(!early.present && near(early.wakeMs, 100.0 + 1000.0 / 120.0 - 1.0),
                  "v3.20: before its turn the window waits, and wakes a lead before its slot");
            const LoopTurn finishedLate = loopTurn(f240, last, 1000.0 / 120.0, false, 109.0, 110.0, 1.0, 1.0);
            check(finishedLate.present && near(finishedLate.slotMs, 110.0),
                  "v3.20: a picture finished after its slot moves the rhythm on from when it can be handed over (110)");
            const Grid f120 = following(120.0);
            const LoopTurn unlocked = loopTurn(f120, last, 0.0, true, 100.5, 101.0, 1.0, 1.0);
            const LoopTurn screen = loopTurn(f120, last, 0.0, false, 100.5, 101.0, 1.0, 1.0);
            check(unlocked.present && near(unlocked.aimedMs, 101.5) && near(screen.aimedMs, 100.0 + 1000.0 / 120.0),
                  "v3.20: on a display that follows (top 120) UNLOCKED is not held to the top rate (101.5), the screen's "
                  "rate is (108.333) (got " + std::to_string(unlocked.aimedMs) + ")");
            LoopLast at3;
            at3.have = true;
            at3.slotMs = at3.atMs = instantOf(g240, 3);
            const double now = instantOf(g240, 6) + 1.0; // the window comes after the refresh it would aim at (6)
            const LoopTurn behind = loopTurn(g240, at3, 12.5, false, instantOf(g240, 4), now, 0.5, 1000.0 / 240.0);
            check(behind.present && behind.aimedMs > now && near(behind.aimedMs, instantOf(g240, 7)),
                  "v3.20: a window that comes after the refresh a picture was aimed at aims it at the next one it can make "
                  "(7), not at one that has passed");
        }
        check(!ownShownInLoop(true, 100.0, 50.0), "v3.20: an own picture of a frame the loop draws for is not shown, "
                                                   "however long ago the last in-between picture was (no fallback)");
        check(ownShownInLoop(false, 100.0, 95.0) && !ownShownInLoop(false, 100.0, 105.0),
              "v3.20: an own picture of a frame without in-between pictures is shown when its moment is the newest");
    }
    {
        // Amendment v3.20, fixed 2026-11-18 evening (work log 17:13, fault 1): the loop's pictures on their way, and
        // of those the ones the window has not yet handed to the screen.
        loopForget();
        Timed a;
        a.loop = true;
        a.queuedMs = 1000.0;
        Timed b = a;
        b.queuedMs = 1005.0;
        announce(0x1001u, a);
        announce(0x1002u, b);
        int notHanded = -1;
        const int way0 = loopOnTheirWay(1010.0, nullptr, &notHanded);
        check(way0 == 2 && notHanded == 2, "v3.20: two pictures started: two on their way, two not yet handed");
        loopHanded(0x1001u);
        const int way1 = loopOnTheirWay(1012.0, nullptr, &notHanded);
        check(way1 == 2 && notHanded == 1,
              "v3.20: the first handed to the screen: still two on their way (until shown), one not yet handed");
        loopEnded(0x1001u);
        loopHanded(0x1002u);
        const int way2 = loopOnTheirWay(1014.0, nullptr, &notHanded);
        check(way2 == 1 && notHanded == 0, "v3.20: the first shown and the second handed: one on its way, none to hand");
        loopHanded(0x1003u); // never announced
        const int way3 = loopOnTheirWay(1015.0, nullptr, &notHanded);
        check(way3 == 1 && notHanded == 0, "v3.20: handing a picture that is not on its way changes nothing");
        loopForget();
        const int way4 = loopOnTheirWay(1016.0, nullptr, &notHanded);
        check(way4 == 0 && notHanded == 0, "v3.20: forgotten (the pictures switched off): none on their way");
    }
    {
        // Fixed 2026-11-18 night (work log 22:53, cause 2): the window's turn times leave out a turn while the game is
        // paused (the MENU's pages being built took 310 ms once and held the next pictures back by 300 ms each).
        TurnTimes turns;
        check(turns.longest() == 0.0, "no turn yet: 0");
        turns.note(2.0, false);
        turns.note(5.0, false);
        turns.note(332.7, true);
        turns.note(3.0, false);
        check(std::fabs(turns.longest() - 5.0) < 1e-9, "a turn while the game is paused (332.7 ms) is not kept: the longest is 5");
        turns.note(40.0, false);
        check(std::fabs(turns.longest() - 40.0) < 1e-9, "a slow turn of the running game is kept: 40");
        for (int i = 0; i < 32; ++i)
            turns.note(1.0, false);
        check(std::fabs(turns.longest() - 1.0) < 1e-9, "after 32 more turns it is gone: the last 32 only");
    }
    std::printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
