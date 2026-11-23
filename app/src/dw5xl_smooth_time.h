// Issue 049 Part 2: the in-between pictures' timing, as pure code (no game, no window, no clock of its own: all
// times are passed in, in milliseconds on the PC's steady clock).
//  - fieldClockBroke (v3.7): a break in the game's own clock between two frames.
//  - FinishedFrames (v3.6): the game's frames numbered, the one finished and not sent yet.
//  - loopT, loopRoom (v3.20, approved 2026-11-18): the loop that draws the pictures one at a time, as games do. The
//    time line, the count a frame and the head start of v3.5 to v3.19 were taken out with it.
//  - keepFrames, PagesByTurns, MakingAcrossPairs, loopStartUnlocked (v3.25, approved 2026-11-22): at UNLOCKED a
//    picture may run past the game's next frame end.
#pragma once

#include <atomic>
#include <bitset>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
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
    // Room for the next picture. `onTheirWay`: started and not yet shown, left out or given up; `notHanded`: of those,
    // the ones the window has not yet handed to the screen; `number`: FRAME RATE is a number (a frame limiter). The
    // screen's rate and UNLOCKED: fewer than two on their way. A number (v3.20's text: "the next picture is started
    // when the one before has been handed to the screen"; fixed 2026-11-18 evening): also none waiting to be handed.
    // Amendment v3.23, M3 (approved 2026-11-19): one picture after another. `inTheMaking`: the current pair's pictures
    // started and not yet done (every packet in the GS, or given up). At the screen's rate and UNLOCKED no picture is
    // started while one is in the making: the loop's own work on a picture is under a millisecond, so without this
    // the second picture's moment was taken right after the first's (two pictures of one moment, fact 23). As in a
    // game's loop, the next build begins when the one before is done. A number already starts one at a time.
    bool loopRoom(int onTheirWay, int notHanded, bool number, int inTheMaking);
    // The count of a pair's pictures in the making, shared with the pictures' ends (which come on other threads). A
    // new pair counts from 0: the pair before's pictures are given up at its opening, and an end that never came
    // cannot hold the loop for longer than its pair.
    class InTheMaking
    {
    public:
        std::shared_ptr<std::atomic<int>> of(uint64_t frame);
    private:
        uint64_t m_frame = ~0ull;
        std::shared_ptr<std::atomic<int>> m_count;
    };

    // Amendment v3.21 (approved 2026-11-18, "approve go"): the pictures' device gets only pictures it can finish.
    // A picture is started when now plus the expected time is no later than the frame's turn's end (the newer frame's
    // end plus one game frame: the next frame's end gives up what is not through).
    // Amendment v3.23, M4 (approved 2026-11-19): a frame gets at least two in-between pictures or its own. A frame's
    // first picture (`first`) is started only if two pictures, one after the other, can be through by the turn's end:
    // now plus twice the expected time. Later pictures follow v3.21's rule as it was. A frame's one picture is the
    // game's own picture again a little later and is lost when it is not through in time: the jumping (facts 15, 24).
    // `expectedMs` below 0 (kNoTime): no time is known, and no picture is started (this replaces v3.21's "no time
    // known: start one", which would start a trial picture every other frame of a heavy scene).
    constexpr double kNoTime = -1.0;
    bool loopFits(double nowMs, double turnEndMs, double expectedMs, bool first);
    // The expected time of a picture: v3.21's mean of the pictures of this frame and the frame before
    // (`picturesMs`, PictureTimes::expected; 0: neither had a picture); then the time the game's own device needed
    // for a frame's VIF1/VU1 work (`deviceMs`, GameDeviceTimes; fact 19: a picture is that work again); kNoTime
    // when that is not known either.
    double loopExpected(double picturesMs, double deviceMs);
    // The game's own device's time for a frame's VIF1/VU1 work (M4). The device sums the time of its units of work
    // (two clock readings each). That sum is read in the device's own order at each frame's end, when the device has
    // done everything sent before it: the work since the frame end before is the frame before's list (this frame's
    // list is sent a field later, so its own time is not known yet when its pictures are started).
    class GameDeviceTimes
    {
    public:
        // The frame's number and the device's sum (ns) at its end. The time in ms, or kNoTime when the frame end
        // before this one was not read (a break, another scene, a state load) or the sum started anew.
        double atFrameEnd(uint64_t frame, uint64_t busyNs);
    private:
        bool m_have = false;
        uint64_t m_frame = 0, m_busyNs = 0;
    };
    // The start of a picture, all together (M4). `deviceRead`: the game's device has passed this frame's end in its
    // own order, so `deviceMs` is read (until then it is still at the frame before's work, and a picture could not
    // start from its state anyway). Wait: neither a picture's time is known nor the device read yet.
    enum class Start { Yes, No, Wait };
    Start loopStart(double nowMs, double turnEndMs, double picturesMs, bool deviceRead, double deviceMs, bool first);
    // The pictures' times, each from its start in the loop to its done (every packet in the GS: its wait behind the
    // picture before it, its VIF1 and VU1 work, the GS's reading of its packets): the mean of the pictures of a frame
    // and of the frame before; older ones are forgotten (fact 6: no lasting state).
    class PictureTimes
    {
    public:
        void add(uint64_t frame, double ms);
        double expected(uint64_t frame) const; // 0: none known
    private:
        uint64_t m_frame = 0;   // [0] holds frame m_frame, [1] frame m_frame - 1
        double m_sum[2] = {};
        int m_count[2] = {};
    };
    // A frame for which the loop starts no picture shows its own picture (v3.20's rule for a frame without a pair):
    // which frame's field the window is to be told of, once.
    // Amendment v3.24 (approved 2026-11-21, "Yes, one try"): the frame whose own picture a pair decides is its OLDER
    // frame. A frame's own picture is on screen about a field after its moment (fact 8), in the stretch in which the
    // pictures of the pair that starts with it are shown (fact 26). So the pair (n - 1, n) hides frame n - 1's own
    // picture when its first picture is started, and shows it when it gets none. Nothing is hidden at a frame's end.
    class FramesWithout
    {
    public:
        // A new pair: `field` is the newer frame's field (its list's send field), `olderField` the older frame's: the
        // own picture this pair decides. Returns the older field of the pair before when no picture was started for it
        // and it was not told yet (its own picture is shown), else 0. (The newer field is given so the choice of the
        // older one is made, and tested, here.)
        uint64_t newPair(uint64_t frame, uint64_t field, uint64_t olderField);
        // A picture of the current pair was started: for its first picture the older frame's field (its own picture is
        // not shown), else 0. Nothing for a pair that was told to show the own picture.
        uint64_t started();
        // No room in the current pair's turn: the older frame's field when no picture was started for it (its own
        // picture is shown; told once), else 0.
        uint64_t noRoom();
        // Amendment v3.23, M4. A picture of the current pair was started: the next one is a later picture of the
        // frame, not its first.
        bool anyStarted() const { return m_started > 0; }
        // The current pair was told to show its own picture: no in-between picture is started for it afterwards (a
        // frame's two kinds are not mixed, facts 8 and 24; the decision is taken before a frame's first picture).
        bool told() const { return m_told; }
    private:
        bool m_have = false, m_told = false;
        uint64_t m_frame = 0, m_field = 0;
        int m_started = 0;
    };

    // ---- Amendment v3.25 (approved 2026-11-22, "approve numers as today"): at UNLOCKED a picture may run past the
    // game's next frame end. Each frame's pictures keep what they were started from: the frame's start copy on the
    // pictures' device and a picture memory of the frame's own (two by turns). The fixed choices of FRAME RATE keep
    // v3.24's rules (loopRoom, loopStart, InTheMaking above). ----
    // For how many frames a frame's pictures are kept: UNLOCKED 2 (a picture of frame f is given up only at frame
    // f+2's end, when its memory takes frame f+2's pages), every fixed choice 1 (as today: at the next frame's end).
    unsigned keepFrames(bool unlocked);
    // The frame at whose end a picture of `frame` still in the making is given up.
    inline uint64_t givenUpAtEndOf(uint64_t frame, unsigned keep) { return frame + keep; }
    // The picture memory a frame's pictures are drawn on: two by turns, the frame's parity.
    inline unsigned pictureMemoryFor(uint64_t frame) { return static_cast<unsigned>(frame & 1u); }
    // The pages to copy into a frame's memory at the frame's end: those the game wrote since that memory's last copy
    // (the frame before and this one) and those the memory wrote itself; every page where that memory's last copy was
    // not for the frame two before (its first use, a frame left out, a break).
    class PagesByTurns
    {
    public:
        using Pages = std::bitset<512>;
        // `gameWritten`: the game's pages written since the copy of the frame before (taken once a frame);
        // `memoryWritten`: the pages the frame's memory wrote itself since its last copy.
        Pages atFrameEnd(uint64_t frame, const Pages &gameWritten, const Pages &memoryWritten);
        // Every page at the next copy of each memory (a change between UNLOCKED and a fixed choice, a state load).
        void reset() { m_have = false; m_copied[0] = m_copied[1] = kNone; }
    private:
        static constexpr uint64_t kNone = ~0ull;
        bool m_have = false;
        uint64_t m_lastFrame = 0;
        Pages m_lastGame;
        uint64_t m_copied[2] = {kNone, kNone};
    };
    // The pictures in the making (started and not yet done or given up), across pairs: the ends come on other
    // threads. At UNLOCKED a picture of the pair before still being made counts until it is done or its frame is
    // given up (keep 2); at a fixed choice a new pair counts from 0, as InTheMaking does.
    class MakingAcrossPairs
    {
    public:
        void started(uint64_t frame);
        void ended(uint64_t frame);
        unsigned count(uint64_t newestFrame, unsigned keep) const;
    private:
        mutable std::mutex m_mutex;
        std::map<uint64_t, int> m_byFrame;
    };
    // Room at UNLOCKED: one more on their way than there are makers (two with one maker, as v3.20; three with two).
    inline int loopOnTheirWayUnlocked(int makers) { return makers + 1; }
    // The start at UNLOCKED. `inTheMaking`: of any pair (MakingAcrossPairs); `onTheirWay`: started and not yet shown,
    // left out or given up; `sinceLastStartMs`: since the loop started the picture before (below 0: none);
    // `expectedMs`: the mean making time (PictureTimes::expected; 0: none known). One maker: when the one before is
    // done (v3.23 M3). Two: a maker free and, where a time is known, at least half the expected time since the start
    // before, so two free makers do not start two pictures of one moment (fact 23); no time known: one at a time.
    bool loopStartUnlocked(int makers, int inTheMaking, int onTheirWay, double sinceLastStartMs, double expectedMs);
    // Amendment v3.25 (M4): the makers the loop uses: at UNLOCKED every pictures' device that is ready (devicesFor:
    // two where the PC has the processors for them); at a fixed choice one, however many there are (v3.24's rules:
    // one picture at a time). At least one.
    int loopMakers(bool unlocked, unsigned readyDevices);
    // With two makers: from when the spacing allows the next start (the start before plus half the expected making
    // time; the start rule's own measure). Below 0 where the spacing does not apply: one maker, no start before
    // (`lastStartMs` below 0), no time known.
    double loopSpacedFromMs(int makers, double lastStartMs, double expectedMs);
}
