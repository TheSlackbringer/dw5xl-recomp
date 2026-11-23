// Issue 049 Part 2: the in-between pictures' timing as pure code (app/src/dw5xl_smooth_time.h). No game data and no
// clock: frame instants are made up here.
//  - FinishedFrames (v3.6): a frame's instant known at its end, one field before the send;
//  - fieldClockBroke (v3.7): a break in the game's own clock;
//  - loopT, loopRoom (v3.20): the loop's moment and its room. (The time line, the count and the head start of v3.5
//    to v3.19, and their checks, were taken out with amendment v3.20 on 2026-11-18.)
//  - keepFrames, givenUpAtEndOf, pictureMemoryFor, PagesByTurns, MakingAcrossPairs, loopOnTheirWayUnlocked,
//    loopStartUnlocked (v3.25): at UNLOCKED a picture may run past the next frame end.
#include "dw5xl_smooth_time.h"

#include <bitset>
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
        // (v3.23, M3: loopRoom's fourth value is the current pair's pictures still in the making; 0 here: none.)
        check(loopRoom(0, 0, false, 0) && loopRoom(1, 1, false, 0) && loopRoom(1, 0, false, 0) &&
                  !loopRoom(2, 0, false, 0) && !loopRoom(2, 2, false, 0) && !loopRoom(3, 1, false, 0) &&
                  kLoopOnTheirWay == 2,
              "v3.20: the screen's rate and UNLOCKED: a picture is started with none or one on its way, not with two or "
              "more");
        // Fixed 2026-11-18 evening (work log 17:13, fault 1): the text for a number says "the next picture is started
        // when the one before has been handed to the screen"; the loop started one while the one before still waited
        // for its slot, and the screen fell a step further behind (fact 11).
        check(loopRoom(0, 0, true, 0) && loopRoom(1, 0, true, 0),
              "v3.20, a number: a picture is started when none is on its way, or the one before has been handed to the "
              "screen (and is not yet shown)");
        check(!loopRoom(1, 1, true, 0) && !loopRoom(2, 1, true, 0) && !loopRoom(2, 0, true, 0),
              "v3.20, a number: no picture is started while the one before waits to be handed to the screen, nor with "
              "two on their way");
    }

    // ---- Amendment v3.23, M3 (approved 2026-11-19, "Approve v3.23"): one picture after another ----
    // At the screen's rate and UNLOCKED the loop took a second picture's moment right after the first's (its own work
    // on a picture is under a millisecond): two pictures of nearly the same moment (fact 23). Now the next picture is
    // started only when the one before it is done (every packet of it in the GS, or given up).
    {
        check(!loopRoom(1, 1, false, 1) && !loopRoom(0, 0, false, 1) && !loopRoom(1, 0, false, 2),
              "v3.23: the screen's rate and UNLOCKED: no picture is started while one of the pair is still in the making");
        check(loopRoom(1, 1, false, 0) && loopRoom(1, 0, false, 0) && loopRoom(0, 0, false, 0),
              "v3.23: the picture before is done (on the card or at the window): the next one is started");
        check(!loopRoom(2, 1, false, 0), "v3.23: two on their way and none in the making: no room, as before (v3.20)");
        check(loopRoom(1, 0, true, 0) && !loopRoom(1, 1, true, 0) && loopRoom(1, 0, true, 1),
              "v3.23: a number is as it was: it starts when the one before has been handed to the screen, whatever is "
              "in the making");

        InTheMaking making;
        const std::shared_ptr<std::atomic<int>> five = making.of(5u);
        check(five && five->load() == 0 && making.of(5u) == five, "v3.23: one count for a pair, 0 at first");
        five->fetch_add(1);
        check(making.of(5u)->load() == 1, "v3.23: a picture of the pair started: one in the making");
        const std::shared_ptr<std::atomic<int>> six = making.of(6u);
        check(six != five && six->load() == 0,
              "v3.23: a new pair counts from 0 (the pair before's pictures are given up at its opening; an end that "
              "never came cannot hold the loop for longer than its pair)");
        five->fetch_sub(1); // the old pair's picture ends later: its own count, still there
        check(five->load() == 0 && six->load() == 0 && making.of(6u) == six,
              "v3.23: a late end of the pair before changes its own count only");
    }

    // ---- Amendment v3.21 (approved 2026-11-18, "approve go"): only pictures the device can finish ----
    {
        const auto near = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
        // (v3.23, M4: loopFits's fourth value says whether the picture is the frame's first; false here: a later one,
        // which follows v3.21's rule as it was. v3.21's "no picture's time known yet: the picture is started" is
        // replaced by the approved text of v3.23, step 4: without a known time no picture is started; its checks are
        // in M4's block below.)
        check(loopFits(1000.0, 1020.0, 16.0, false) && loopFits(1004.0, 1020.0, 16.0, false),
              "v3.21: now plus the expected 16 ms by the turn's end (1016, 1020): started");
        check(!loopFits(1005.0, 1020.0, 16.0, false) && !loopFits(1017.0, 1020.0, 16.0, false),
              "v3.21: now plus 16 ms after the turn's end (1021, 1033): not started (the next frame's end would give it up)");

        PictureTimes times;
        check(near(times.expected(5u), 0.0), "v3.21: no picture finished: nothing known (0)");
        times.add(5u, 10.0);
        times.add(5u, 14.0);
        check(near(times.expected(5u), 12.0) && near(times.expected(6u), 12.0),
              "v3.21: frame 5's pictures 10 and 14 ms: 12 for frame 5, and for frame 6 (the frame before)");
        times.add(6u, 20.0);
        check(near(times.expected(6u), 44.0 / 3.0), "v3.21: frame 6's 20 ms with frame 5's: the mean of the three");
        times.add(7u, 4.0);
        check(near(times.expected(7u), 12.0), "v3.21: frame 7: frames 7 and 6 only (5 forgotten): 12");
        times.add(5u, 100.0);
        check(near(times.expected(7u), 12.0), "v3.21: a late report of a forgotten frame changes nothing");
        times.add(10u, 8.0);
        check(near(times.expected(10u), 8.0) && near(times.expected(12u), 0.0),
              "v3.21: frames skipped (a break): only what is new counts; two frames on, nothing known");

        // (Amendment v3.24, approved 2026-11-21: the field a pair tells or hides is its older frame's, the third value;
        // the second, the newer frame's, is given so the choice is made and tested in one place. The fields told
        // below are the older frames' and are the same numbers as v3.21's checks had.)
        FramesWithout without;
        check(without.newPair(10u, 101u, 100u) == 0u, "v3.21: the first pair: no pair before it");
        without.started();
        check(without.newPair(11u, 102u, 101u) == 0u, "v3.21: pair 10 had a picture: nothing to tell");
        check(without.noRoom() == 101u, "v3.21: no room in pair 11's turn before any picture: its field (101) is told");
        check(without.noRoom() == 0u, "v3.21: ... once");
        check(without.newPair(12u, 103u, 102u) == 0u, "v3.21: pair 11 was told already: not again");
        check(without.newPair(13u, 104u, 103u) == 102u,
              "v3.21: pair 12 had no picture and no word (room full all its turn): its field (102) is told at the next pair");
        without.started();
        check(without.noRoom() == 0u, "v3.21: no room after a picture of pair 13 was started: its own picture stays hidden");
    }

    // ---- Amendment v3.23, M4 (approved 2026-11-19, "Approve v3.23"): a frame gets at least two in-between pictures
    // or its own ----
    // A frame's first picture is started only if two pictures, one after the other, can be through before the turn's
    // end (now + 2 x expected); later pictures by v3.21's rule (now + expected). `expected` is v3.21's mean of the
    // pictures of this frame and the frame before; where neither had a picture, the time the game's own device needed
    // for a frame's VIF1/VU1 work; and where that is not known either, no picture is started (never "start one").
    {
        const auto near = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
        // The turn ends at 1020. Pictures of 8 ms: two fit from 1000 (1016) and from 1004 (1020), not from 1005.
        check(loopFits(1000.0, 1020.0, 8.0, true) && loopFits(1004.0, 1020.0, 8.0, true),
              "v3.23 M4: a frame's first picture: now plus twice the expected 8 ms by the turn's end (1016, 1020): started");
        check(!loopFits(1005.0, 1020.0, 8.0, true) && !loopFits(1000.0, 1020.0, 11.0, true),
              "v3.23 M4: a frame's first picture: two do not fit (1021; 2 x 11 from 1000 is 1022): not started");
        check(loopFits(1009.0, 1020.0, 11.0, false) && loopFits(1012.0, 1020.0, 8.0, false) &&
                  !loopFits(1013.0, 1020.0, 8.0, false),
              "v3.23 M4: a later picture of the frame: v3.21's rule as it was (one must fit: 1020, 1020; not 1021)");
        check(!loopFits(1000.0, 1020.0, -1.0, true) && !loopFits(1000.0, 1020.0, -1.0, false),
              "v3.23 M4: no time known: no picture is started, a first or a later one (never \"start one\")");
        check(loopFits(1000.0, 1020.0, 0.0, true) && loopFits(1020.0, 1020.0, 0.0, false) &&
                  !loopFits(1020.5, 1020.0, 0.0, true),
              "v3.23 M4: a known time of 0 (a frame without work on the game's device) fits until the turn's end");

        // The expected time: the pictures' mean where one is known, else the game's device's time, else none.
        check(near(loopExpected(9.0, 14.0), 9.0) && near(loopExpected(9.0, kNoTime), 9.0),
              "v3.23 M4: a picture's time is known (9 ms): that, whatever the game's device took");
        check(near(loopExpected(0.0, 14.0), 14.0) && near(loopExpected(0.0, 0.0), 0.0),
              "v3.23 M4: neither frame had a picture: the game's device's time for a frame (14 ms; 0 ms)");
        check(loopExpected(0.0, kNoTime) < 0.0, "v3.23 M4: neither a picture's time nor the device's: none known");

        // The game's device's time for a frame: its work in all (the sum of its units of work, ns), read in its own
        // order at each frame's end; the work since the end before is the frame before's list.
        GameDeviceTimes device;
        check(device.atFrameEnd(5u, 100000000u) < 0.0, "v3.23 M4: the first frame end read: no end before it, no time");
        check(near(device.atFrameEnd(6u, 112000000u), 12.0),
              "v3.23 M4: the next frame's end, 12 ms of work on: the device's time for a frame is 12 ms");
        check(near(device.atFrameEnd(7u, 112000000u), 0.0), "v3.23 M4: no work between two frame ends: 0 ms");
        check(device.atFrameEnd(9u, 140000000u) < 0.0,
              "v3.23 M4: frame 8's end was not read (a break, another scene): the work since is not one frame's, no time");
        check(near(device.atFrameEnd(10u, 147500000u), 7.5), "v3.23 M4: ... and the frame after it is known again (7.5 ms)");
        check(device.atFrameEnd(4u, 150000000u) < 0.0 && near(device.atFrameEnd(5u, 153000000u), 3.0),
              "v3.23 M4: the frames' numbers go back (a state load): no time for that frame, 3 ms for the next");
        check(device.atFrameEnd(6u, 1000u) < 0.0 && near(device.atFrameEnd(7u, 2001000u), 2.0),
              "v3.23 M4: the device's sum starts anew (a new device): no time for that frame, 2 ms for the next");

        // The start of a picture, all together. The turn ends at 1020.
        check(loopStart(1000.0, 1020.0, 8.0, false, kNoTime, true) == Start::Yes &&
                  loopStart(1005.0, 1020.0, 8.0, true, 2.0, true) == Start::No,
              "v3.23 M4: a picture's time is known: decided by it (two of 8 ms fit from 1000, not from 1005), whatever "
              "the game's device says, read or not");
        check(loopStart(1000.0, 1020.0, 0.0, false, kNoTime, true) == Start::Wait,
              "v3.23 M4: no picture's time known and the game's device has not passed the frame's end yet: wait for it");
        check(loopStart(1002.0, 1020.0, 0.0, true, 6.0, true) == Start::Yes &&
                  loopStart(1002.0, 1020.0, 0.0, true, 12.0, true) == Start::No,
              "v3.23 M4: no picture's time known: the game's device's time decides (two of 6 ms fit from 1002, two of "
              "12 ms do not: the frame shows its own picture)");
        check(loopStart(1000.0, 1020.0, 0.0, true, kNoTime, true) == Start::No,
              "v3.23 M4: nothing known (the first frame after a break): no picture, the frame shows its own");
        check(loopStart(1011.0, 1020.0, 9.0, true, 6.0, false) == Start::Yes &&
                  loopStart(1012.0, 1020.0, 9.0, true, 6.0, false) == Start::No,
              "v3.23 M4: a later picture of the frame: one of 9 ms must fit (from 1011, not from 1012)");

        // A frame that was told to show its own picture gets no in-between picture afterwards (facts 8 and 24: the
        // two kinds are not mixed inside a frame); and a frame's first picture is known as such.
        FramesWithout frames;
        frames.newPair(20u, 201u, 200u);
        check(!frames.anyStarted() && !frames.told(), "v3.23 M4: a new frame: no picture started, nothing told");
        check(frames.noRoom() == 200u && frames.told() && !frames.anyStarted(),
              "v3.23 M4: its first picture does not fit: its own picture is told, and the frame is closed for pictures");
        frames.newPair(21u, 202u, 201u);
        check(!frames.told() && !frames.anyStarted(), "v3.23 M4: the next frame starts open");
        frames.started();
        check(frames.anyStarted() && !frames.told(), "v3.23 M4: a picture started: the next one is a later picture");
    }

    // ---- Amendment v3.24 (approved 2026-11-21, "Yes, one try"): a frame's own picture is decided by the pair of
    // frames that starts with it ----
    // A frame's own picture is on screen about a field after its moment, in the stretch in which the pictures of the
    // pair that starts with that frame are shown (fact 26). So the pair (n - 1, n), opened at frame n's end, decides
    // frame n - 1's own picture: hidden when the pair's first picture is started, shown when it is not. Nothing is
    // hidden at a frame's end, and nothing is taken back.
    {
        FramesWithout pairs;
        // The pair (20, 21) is opened at frame 21's end; frame 21's list is sent in field 211, frame 20's in field 210.
        check(pairs.newPair(21u, 211u, 210u) == 0u, "v3.24: opening a pair tells nothing (nothing is hidden at a frame's end)");
        check(pairs.started() == 210u,
              "v3.24: the pair's first picture hides the older frame's own picture (field 210), not the newer one's (211)");
        check(pairs.started() == 0u && pairs.noRoom() == 0u,
              "v3.24: a later picture of the pair hides nothing more, and no room after it tells nothing");
        // The next pair (21, 22) gets no first picture: frame 21's own picture is shown (told once), nothing hidden.
        check(pairs.newPair(22u, 212u, 211u) == 0u, "v3.24: the pair before had a picture: nothing to tell at the next pair");
        check(pairs.noRoom() == 211u && pairs.told(),
              "v3.24: a pair without a first picture: the older frame's own picture (211) is shown");
        check(pairs.started() == 0u, "v3.24: a pair told to show the own picture hides nothing afterwards");
        // A pair that never decides (no room all its turn): its older frame's own picture is told at the next pair.
        check(pairs.newPair(23u, 213u, 212u) == 0u, "v3.24: told already: nothing at the next pair");
        check(pairs.newPair(24u, 214u, 213u) == 212u,
              "v3.24: the pair (22, 23) never decided: frame 22's own picture (212) is told shown at the next pair");
        check(pairs.started() == 213u, "v3.24: ... and the pair (23, 24)'s first picture hides frame 23's own (213)");
    }

    // ---- Amendment v3.25 (approved 2026-11-22, "approve numers as today"): at UNLOCKED a picture may run past the
    // game's next frame end. Each frame's pictures keep what they were started from (the frame's start copy and a
    // picture memory of the frame's own, two by turns), and the start rule no longer asks for an end before the
    // frame's turn. The fixed choices of FRAME RATE keep v3.24's rules (the checks above, unchanged). ----
    {
        check(keepFrames(true) == 2u && keepFrames(false) == 1u,
              "v3.25: UNLOCKED keeps a frame's pictures for two frames; a fixed choice for one, as today");
        check(givenUpAtEndOf(10u, keepFrames(true)) == 12u && givenUpAtEndOf(10u, keepFrames(false)) == 11u,
              "v3.25: a picture of frame 10 still in the making is given up at frame 12's end at UNLOCKED (its memory "
              "takes frame 12's pages then), at frame 11's at a fixed choice");
        check(pictureMemoryFor(10u) == 0u && pictureMemoryFor(11u) == 1u && pictureMemoryFor(12u) == 0u,
              "v3.25: a frame's pictures are drawn on the picture memory of its parity, two by turns");

        // The pages copied into a frame's memory at its end: what the game wrote since that memory's last copy (the
        // two frames since then) and what the memory wrote itself; all pages where that memory's last copy was not
        // for the frame two before (its first use, a break in the frames).
        std::bitset<512> written11, written12, written13, own12;
        written11.set(5u);
        written12.set(7u);
        written13.set(3u);
        own12.set(9u);
        PagesByTurns pages;
        check(pages.atFrameEnd(10u, std::bitset<512>{}, std::bitset<512>{}).all(),
              "v3.25: the first copy (frame 10, memory 0) takes every page");
        check(pages.atFrameEnd(11u, written11, std::bitset<512>{}).all(),
              "v3.25: memory 1's first copy (frame 11) takes every page too");
        const std::bitset<512> at12 = pages.atFrameEnd(12u, written12, own12);
        check(at12.count() == 3u && at12.test(5u) && at12.test(7u) && at12.test(9u),
              "v3.25: frame 12 (memory 0, copied for frame 10): the game's pages of frames 11 and 12 and the memory's "
              "own (5, 7, 9), nothing else");
        const std::bitset<512> at13 = pages.atFrameEnd(13u, written13, std::bitset<512>{});
        check(at13.count() == 2u && at13.test(7u) && at13.test(3u),
              "v3.25: frame 13 (memory 1, copied for frame 11): the game's pages of frames 12 and 13 (7, 3)");
        check(pages.atFrameEnd(15u, written13, std::bitset<512>{}).all(),
              "v3.25: a frame left out (15 after 13): every page");

        // The pictures in the making, across pairs: a picture of the pair before still being made holds its maker at
        // UNLOCKED until it is done or given up; at a fixed choice a new pair counts from 0, as today.
        MakingAcrossPairs making;
        making.started(10u);
        making.started(10u);
        making.ended(10u);
        check(making.count(10u, keepFrames(true)) == 1u, "v3.25: two started, one done: one in the making");
        check(making.count(11u, keepFrames(true)) == 1u,
              "v3.25: at UNLOCKED the picture of frame 10 still counts after frame 11's end");
        check(making.count(12u, keepFrames(true)) == 0u,
              "v3.25: ... and no more after frame 12's end, where it is given up");
        check(making.count(11u, keepFrames(false)) == 0u, "v3.25: at a fixed choice the pair before's picture no longer counts");
        making.ended(10u);
        check(making.count(10u, keepFrames(true)) == 0u, "v3.25: its end, when it comes late, is counted all the same");

        // Room and the start at UNLOCKED: one more on their way than there are makers; a maker free; with two makers,
        // where a time is known, at least half the expected making time since the start before (so two free makers
        // do not start two pictures of one moment, fact 23); no time known: one in the making at a time.
        check(loopOnTheirWayUnlocked(1) == 2 && loopOnTheirWayUnlocked(2) == 3,
              "v3.25: room for two on their way with one maker (as v3.20), three with two");
        check(loopStartUnlocked(1, 0, 1, 5.0, 17.0) && !loopStartUnlocked(1, 1, 1, 30.0, 17.0),
              "v3.25: one maker: a picture starts when the one before is done, not before (v3.23 M3)");
        check(!loopStartUnlocked(1, 0, 2, 30.0, 17.0), "v3.25: one maker, two on their way: no room");
        check(!loopStartUnlocked(2, 2, 2, 30.0, 17.0), "v3.25: two makers, both in the making: no start");
        check(!loopStartUnlocked(2, 0, 3, 30.0, 17.0), "v3.25: two makers, three on their way: no room");
        check(!loopStartUnlocked(2, 1, 1, 8.0, 17.0) && loopStartUnlocked(2, 1, 1, 8.5, 17.0),
              "v3.25: two makers, one free: started at half the expected 17 ms after the start before (8.5), not at 8");
        check(loopStartUnlocked(2, 0, 0, -1.0, 17.0), "v3.25: two makers and no start before: started at once");
        check(!loopStartUnlocked(2, 1, 1, 30.0, 0.0) && loopStartUnlocked(2, 0, 0, 30.0, 0.0),
              "v3.25: two makers, no time known yet: one in the making at a time");

        // M4, the second maker: at UNLOCKED every ready pictures' device is a maker; at a fixed choice one, however
        // many there are (v3.24's rules: one picture at a time). The loop waits for the spacing until the start
        // before plus half the expected time, where the start rule allows the start.
        check(loopMakers(true, 2u) == 2 && loopMakers(true, 1u) == 1, "v3.25 M4: at UNLOCKED every ready device is a maker");
        check(loopMakers(false, 2u) == 1 && loopMakers(false, 1u) == 1,
              "v3.25 M4: at a fixed choice one maker, however many devices (v3.24's rules)");
        check(loopMakers(true, 0u) == 1 && loopMakers(false, 0u) == 1, "v3.25 M4: no device counted yet: one maker");
        check(loopSpacedFromMs(2, 100.0, 17.0) == 108.5,
              "v3.25 M4: two makers: the next start from the start before plus half the expected 17 ms");
        check(loopSpacedFromMs(1, 100.0, 17.0) < 0.0 && loopSpacedFromMs(2, -1.0, 17.0) < 0.0 &&
                  loopSpacedFromMs(2, 100.0, 0.0) < 0.0,
              "v3.25 M4: no spacing with one maker, without a start before, or without a time known");
        check(!loopStartUnlocked(2, 1, 1, 108.4 - 100.0, 17.0) && loopStartUnlocked(2, 1, 1, 108.5 - 100.0, 17.0),
              "v3.25 M4: the spacing's wait ends where the start rule allows the start");
    }

    std::printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
