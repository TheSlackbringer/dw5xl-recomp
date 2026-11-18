// Issue 049 Part 2: the in-between pictures' timing as pure code (app/src/dw5xl_smooth_time.h). No game data and no
// clock: frame instants are made up here.
//  - FinishedFrames (v3.6): a frame's instant known at its end, one field before the send;
//  - fieldClockBroke (v3.7): a break in the game's own clock;
//  - loopT, loopRoom (v3.20): the loop's moment and its room. (The time line, the count and the head start of v3.5
//    to v3.19, and their checks, were taken out with amendment v3.20 on 2026-11-18.)
#include "dw5xl_smooth_time.h"

#include <cmath>
#include <cstdio>
#include <string>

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
}

int main()
{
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


    // ---- Amendment v3.20 (approved 2026-11-18): the loop's moment and its room ----
    {
        const auto near = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
        check(near(loopT(1000.0, 1000.0, 20.0), 0.0) && near(loopT(1010.0, 1000.0, 20.0), 0.5) &&
                  near(loopT(1015.0, 1000.0, 20.0), 0.75),
              "v3.20: a picture started at the frame end shows t 0, 10 ms later 0.5, 15 ms later 0.75 (a share of 20 ms)");
        check(near(loopT(1020.0, 1000.0, 20.0), 1.0) && near(loopT(1031.0, 1000.0, 20.0), 1.0),
              "v3.20: one game frame after the frame end and later t is 1 (never past the newer frame)");
        check(near(loopT(995.0, 1000.0, 20.0), 0.0), "v3.20: before the frame end (a clock's small step back) t is 0");
        check(near(loopT(1010.0, 1000.0, 0.0), 1.0), "v3.20: no game frame length known: the newer frame (t 1)");
        check(loopRoom(0) && loopRoom(1) && !loopRoom(2) && !loopRoom(3) && kLoopOnTheirWay == 2,
              "v3.20: a picture is started with none or one on its way, not with two or more");
    }

    std::printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
