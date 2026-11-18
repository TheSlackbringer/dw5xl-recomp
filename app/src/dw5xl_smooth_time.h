// Issue 049 Part 2: the in-between pictures' timing, as pure code (no game, no window, no clock of its own: all
// times are passed in, in milliseconds on the PC's steady clock).
//  - fieldClockBroke (v3.7): a break in the game's own clock between two frames.
//  - FinishedFrames (v3.6): the game's frames numbered, the one finished and not sent yet.
//  - loopT, loopRoom (v3.20, approved 2026-11-18): the loop that draws the pictures one at a time, as games do. The
//    time line, the count a frame and the head start of v3.5 to v3.19 were taken out with it.
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

namespace dw5xl::smooth
{
    // Amendment v3.7 (P2.6a): a break in the game's own clock between two frames. The PS2 field clock shows it: a
    // field's number and its start no longer move together. Field `beforeField` began at `beforeStart`, field `field`
    // at `start` (ms), a field is `fieldMs` long. True when the time between them differs from the fields between
    // them by more than half a field (the game stood still: the MENU, a save, a load; measured 2026-11-11: a quick
    // save 95 ms, the MENU four seconds, for one field), or the fields did not go on (a state load back). A game
    // that misses fields is no break: more fields pass, and as much more time. No field length: nothing is judged.
    bool fieldClockBroke(uint64_t beforeField, double beforeStart, uint64_t field, double start, double fieldMs);

    // Amendment v3.6 (approved 2026-11-10): in-between pictures are made when the game has finished a frame, one
    // field before it sends the list. The field in which it will send it is the next one of the PS2 field clock,
    // and that field's start is the frame's instant: known in advance. This numbers the game's frames (one number
    // per list sent as a new frame), keeps the frame that is finished and not sent yet, and says at the send
    // whether what was known in advance held.
    class FinishedFrames
    {
      public:
        struct Coming
        {
            uint32_t number = 0; // the frame's number
            uint64_t field = 0;  // the field in which the game will send its list ...
            double instant = 0.0; // ... and that field's start: the frame's instant
            bool again = false;  // this list was reported finished before and is not sent yet: nothing new
        };
        // The game finished a frame: its list starts at `list` (`hash`: of the list as taken, 0 = not taken). The
        // field clock: field `lastField` began at `lastStart`, a field is `period` long. The list is sent at the
        // next field boundary, also when that boundary has just passed and its field has not been announced yet.
        Coming finished(uint32_t list, uint64_t hash, uint64_t lastField, double lastStart, double period);

        struct Sent
        {
            uint32_t number = 0;   // the frame's number (the one given when it was finished, or a new one)
            bool finished = false; // it was reported finished before
            bool sameField = false; // ... and is sent in the field that was known in advance
            bool sameList = false; // ... and its list is the one taken then (true when either hash is 0)
            double instant = 0.0;  // the instant that was known in advance (finished only)
        };
        // The game sends the list at `list` as a new frame, in field `field`.
        Sent sent(uint32_t list, uint64_t hash, uint64_t field);

        void reset() { *this = FinishedFrames(); }
        uint32_t frames() const { return m_count; }

      private:
        uint32_t m_count = 0;
        bool m_waiting = false;
        uint32_t m_list = 0;
        uint64_t m_hash = 0;
        Coming m_coming;
    };

    // Amendment v3.20 (approved 2026-11-18): the in-between pictures drawn in a loop, one at a time, as games draw.
    // The moment of a picture the loop starts at `nowMs`: as games do (the time since the last step as a share of a
    // step), the time since the newer of its two frames was finished (`frameEndMs`) as a share of a game frame
    // (`fieldMs`), from 0 to 1. At 0 it shows the older frame, which the picture before it, of the pair before, showed
    // at 1; so the motion goes on when the pair changes.
    double loopT(double nowMs, double frameEndMs, double fieldMs);
    // At most this many pictures on their way (started and not yet shown, left out or given up): what a swap chain
    // with two pictures in flight allows (Claude's number, v3.20).
    constexpr int kLoopOnTheirWay = 2;
    bool loopRoom(int onTheirWay);
}
