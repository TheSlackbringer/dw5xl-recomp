// Issue 049 Part 2, amendment v3.5 (approved 2026-11-10): the time line of the in-between pictures.
// "Every picture on screen is made for the instant it is seen": when a game frame's list arrives, this says which
// pictures to make for the stretch between the frame before and this one: for which instant on screen, and at which
// t between the two frames. Pure code: no game, no window, no clock of its own (all times are passed in, in
// milliseconds on the PC's steady clock).
//
//  - A frame's instant is the start of the field in which its list is sent (the PS2 field clock).
//  - The screen shows game time a fixed stretch behind: one game frame (blending needs the newer frame) plus the
//    head start (the time this PC needs from a list's arrival until its first picture can be on screen).
//  - Fixed-rate display: one picture per refresh, or per `step`-th refresh, each made for that refresh's instant.
//  - A display that follows the window: `perFrame` in-between pictures per game frame, evenly between two of the
//    game's own pictures (amendment v3.14: the window shows the game's own pictures itself).
//  - A single missed field: nothing is made for it (the last picture stays). Frames steadily longer than one
//    field: the pictures are spread over the length the last frames had. A frame that comes sooner than the line
//    expected: the line moves on to it (pictures still queued for later instants are void).
#pragma once

#include <cstdint>
#include <deque>
#include <vector>

namespace dw5xl::smooth
{
    // What the display's clock says.
    struct Display
    {
        bool follows = false; // it shows a picture when it is presented (variable refresh in effect, or VSYNC OFF)
        double period = 0.0;  // fixed rate: the time between two refreshes. Follows: the shortest time between two
                              // pictures (its top rate); 0 = not known.
        double origin = 0.0;  // fixed rate: the instant of refresh 0; refresh n is on screen at origin + n x period
    };

    // One picture to make.
    struct Picture
    {
        double at = 0.0;      // the instant it is on screen
        int64_t refresh = -1; // fixed rate: the refresh it is made for; follows: -1
        uint32_t frame = 0;   // it lies between game frames frame-1 and frame ...
        double t = 0.0;       // ... at t, 0 < t <= 1
        bool own = false;     // t is exactly 1: the game's own drawing of `frame`
    };

    class TimeLine
    {
      public:
        // The head start moves by at most this share of elapsed time (v3.5, change 4): motion runs between 0.995
        // and 1.005 of its speed while it adjusts.
        static constexpr double kHeadStartRate = 0.005;

        void reset();
        // The head start wanted (measured: HeadStartMeter). The line moves towards it at kHeadStartRate; the first
        // frame after a reset takes it at once, and so does every frame while `atOnce` is set (the first
        // measurements of a session). It may be below zero (v3.6): pictures ready before their frame's field begins.
        void setHeadStart(double wanted, bool atOnce = false)
        {
            m_wanted = wanted;
            if (atOnce)
                m_haveHead = false;
        }
        double headStart() const { return m_headStart; }
        // Fixed rate: a new picture every `step`-th refresh. Follows: `count` in-between pictures per game frame,
        // evenly between two of the game's own pictures, which the window shows itself (amendment v3.14; until
        // then the count included the game's own drawing as the last of them, at t = 1).
        void setStep(int step) { m_step = step < 1 ? 1 : step; }
        void setPerFrame(int count) { m_perFrame = count < 0 ? 0 : count; }
        int step() const { return m_step; }
        int perFrame() const { return m_perFrame; }

        // Game frame `number`: its list was sent in the field that started at `instant`; `field` is the length of a
        // PS2 field. Appends to `out` the pictures for the stretch between the frame before and this one (none for
        // the first frame after a reset, or when the numbers do not follow one another).
        // Returns the instant from which pictures made for earlier frames are void because the line moved on, or a
        // negative value when none are.
        double frame(uint32_t number, double instant, double field, const Display &display, std::vector<Picture> &out);

        // The stretch of screen time the last call covered (for tests and logs): (start, end].
        double shownFrom() const { return m_start; }
        double shownUntil() const { return m_end; }

      private:
        bool m_have = false;      // a frame before exists
        uint32_t m_number = 0;
        double m_instant = 0.0;
        double m_length = 0.0;    // the length of the stretch before this one (0: none)
        bool m_haveEnd = false;
        double m_start = 0.0, m_end = 0.0;
        bool m_haveHead = false;
        double m_headStart = 0.0, m_wanted = 0.0;
        int m_step = 1, m_perFrame = 1;
        bool m_haveRefresh = false;
        int64_t m_lastRefresh = 0;
        int m_lastStep = 0;
    };

    // The head start this PC needs (v3.5, change 4; v3.8, change 2): measured all the time, never a number in the
    // code. Every picture that ran says what head start would have put it on screen exactly in time (its need); a
    // game frame's need is the largest of its pictures'.
    //  - The answer is the largest need that the frames of the last kWindowMs reached in kMoments separate moments
    //    (a moment: measured frames in a row), or in kFrames frames.
    //  - What only one moment needed is not followed: one moment can be a hiccup of the PC (the rate choice's
    //    principle). Its pictures are left out, as late pictures are, and the others stay where they were. (Until
    //    v3.8 the answer was the largest need of the window. Measured 2026-11-12: one slow picture then put every
    //    picture on screen 4-5 ms later for five seconds.)
    //  - While nothing was reached that often (the first frames), the largest need counts.
    class HeadStartMeter
    {
      public:
        static constexpr double kWindowMs = 5000.0;
        static constexpr int kMoments = 2; // followed: what frames needed in this many separate moments ...
        static constexpr int kFrames = 10; // ... or in this many frames of the window
        // A picture of game frame `frame`: `used` = the head start in force when its instant was set; `spare` = how
        // long before the moment it had to be handed over it was ready (below zero: too late by that much).
        void add(double nowMs, uint32_t frame, double used, double spare);
        bool measured() const { return !m_frames.empty(); }
        // Measurements cover less than half a second so far: the line should take wanted() at once.
        bool warmingUp() const { return m_frames.empty() || m_lastMs - m_firstMs < 500.0; }
        double wanted() const { return m_wanted; }
        // The largest need of the window (what one picture needed at most; the answer until v3.8): for logs.
        double largest() const { return m_largest; }

      private:
        struct Frame
        {
            double ms = 0.0; // when its first picture was reported
            uint32_t frame = 0;
            double need = 0.0;
        };
        std::deque<Frame> m_frames; // one per game frame with a measured picture, oldest first
        double m_firstMs = 0.0, m_lastMs = 0.0, m_wanted = 0.0, m_largest = 0.0;
        bool m_any = false;
    };

    // Amendment v3.14 (approved 2026-11-15): how many in-between pictures a game frame gets is decided for every
    // frame from what the last pictures cost, straight for the display's rate. It replaces the rate choice of
    // v3.5 and v3.8 (levels climbed one by one; a level that did not fit waited 20 seconds to five minutes).
    // The count in force, as worked out again on 2026-11-16 from the first runs in the game (there the count
    // changed 14 times a second at 4X and twice a second at 1X: a single cut-off picture took one away for ten
    // frames, and one slow picture switched all of them off until its time was forgotten):
    //  - The first decision: as many as the display's rate asks for (no climb). When it is known what a picture
    //    costs: no more than the pictures' device draws in nine tenths of a game frame by the highest cost a
    //    picture had lately, and no more than can each be handed to the window before its instant, by the longest
    //    time that took lately.
    //  - Fewer at once: when the game lost its reserve in a frame at this count, or the window presented one of
    //    the game's own pictures late or not at all (one fewer), and when a picture costs more than this count
    //    has room for (as many as fit).
    //  - One fewer for lost pictures: when a picture was lost in kLost of the last kLostOf frames at this count
    //    (a tenth). Lost: cut off (still being drawn when the next frame's pictures needed the device) or late (not
    //    ready at its instant, so the window left it out). A single lost picture changes nothing: it costs that one
    //    picture, and a frame at one fewer would have shown no more.
    //  - One more only on evidence: the last kEvidence frames at this count, in a row, without a lost picture and
    //    with the game's reserve kept; in the middle one of them room for the pictures a higher count adds, up to
    //    the next frame's end from when the frame's last picture was ready (the graphics card's time is in
    //    that; a picture needs what lay between two pictures, or its work on the device where that is more);
    //    and the higher count's pictures each in time for their instants, by when those frames' pictures were
    //    ready. (The middle one: a single tight frame is no more a hindrance than a single lost picture.)
    //  - A raise has held when kLostOf frames at the higher count have gone by. One that is taken back before
    //    that has failed, and the next raise to that count asks for twice the room (and so on): a count that does
    //    not fit is not tried over and over. After a raise that held, or in another scene (a picture's cost has
    //    changed by a tenth), one picture's room is asked for again.
    //  - At none there is nothing to measure. Then one picture is started every kEvidence-th frame, unless the
    //    game was held up in the frame before; when it is shown and leaves room, the fewest pictures are made again
    //    (it was in time: nothing is foretold from older pictures).
    // Nothing here counts time: every step is taken on measurements of frames.
    // The number is turned into the time line's terms: on a display that follows the window, that many in-between
    // pictures a game frame beside the game's own picture, not faster than the display's top rate; on a
    // fixed-rate display the smallest step between refreshes whose largest batch of a frame is that many (none
    // when even the largest step that still shows the game's rate needs more).
    class FrameBudget
    {
      public:
        static constexpr double kShare = 0.9;   // of a game frame: the pictures' device has that long
        static constexpr double kDecay = 0.98;  // the highest values lately: with each measurement they come down by this
        static constexpr double kChanged = 0.9; // another scene: a picture's cost below this share, or above 1 / it
        static constexpr int kEvidence = 10;    // frames a raise is decided from; a measuring picture every so many
        static constexpr double kMostRoom = 64.0; // the room asked for doubles up to this many pictures' cost
        static constexpr int kLostOf = 50;      // the last frames at a count that are looked at for lost pictures
        static constexpr int kLost = 5;         // one fewer when a picture was lost in this many of them

        // The display and the game; `most`: the caller's own limit of pictures a frame.
        void configure(bool follows, double displayPeriod, double fieldPeriod, int most);
        // A picture's cost on its device as measured since the last frame (ms; the mean of the pictures done).
        void cost(double ms);
        // How long after a frame's end its first picture could be handed to the window, and how much later each
        // further one (ms; `eachMs` below zero: the frame had one picture). One call per frame with pictures.
        void ready(double firstMs, double eachMs);
        // A frame whose pictures are all accounted for.
        struct Before
        {
            int started = 0;     // pictures it started
            bool heldUp = false; // the game finished its next frame with less than its reserve, or missed its field
            bool cutOff = false; // a picture was cut off: still being drawn when the next frame's needed the device
            bool late = false;   // a picture was not ready at its instant: the window left it out
            // Not a frame but a moment: the window presented a field's own picture late, or not at all. It is
            // laid to the count of `turn` as a frame is in which the game was held up (the other fields but
            // `started` and `turn` are not read).
            bool ownLate = false;
            double room = 0.0;   // how long before the next frame's end its last picture could be handed to the window (ms)
            // How long after the frame's end its first picture could be handed to the window, and how much later
            // each further one (ms; below zero: not known, or the frame had one picture).
            double readyFirst = -1.0, readyEach = -1.0;
            int turn = -1;       // turn() when the frame was decided: it speaks for that count only (-1: for today's)
        };
        // What such a frame tells. One call for each, oldest first, before the decision they are to count for.
        void verdict(const Before &before);
        // Decides this frame: the pictures the device may draw for it. `untilLine`: from now (the frame's end) to
        // the start of the frame's stretch on the time line (ms).
        int decide(double untilLine);
        // Both: the frame before, then this frame's decision.
        int frame(const Before &before, double untilLine)
        {
            verdict(before);
            return decide(untilLine);
        }

        int pictures() const { return m_pictures; }    // the last decision
        bool measuring() const { return m_measuring; } // ... was a single measuring picture
        int count() const { return m_count; }          // the count in force (below zero: nothing decided yet)
        int turn() const { return m_turn; }            // goes up with every change of the count
        bool on() const { return m_pictures > 0; }
        int step() const { return m_step; } // fixed rate: a new picture every step-th refresh
        int perFrame() const { return m_follows ? m_pictures : 0; } // following display: in-between pictures a frame
        int mostPictures() const; // what the display's rate asks of the device at most
        double highCost() const { return m_high; }
        double highReady() const { return m_readyFirst; }
        // A raise to `count` asks for room for this many times the pictures it adds.
        double roomAsked(int count) const { return count >= 0 && static_cast<size_t>(count) < m_factors.size() ? m_factors[static_cast<size_t>(count)] : 1.0; }
        // Why the count last changed (for the log).
        enum class Why { None, First, HeldUp, OwnLate, Lost, Cost, Evidence };
        Why why() const { return m_why; }
        static const char *name(Why why);

      private:
        int byDisplay() const;
        int byCost() const;
        int largestStep() const;
        int batch(int step) const;
        int settle(int count) const;
        int stepOf(int count) const;
        int above(int count) const;
        int firstFit(int count, double untilLine) const;
        bool inTime(int pictures, int step, double untilLine, double first, double each) const;
        void lower(Why why);
        void changed();
        bool m_configured = false, m_follows = false;
        double m_displayPeriod = 0.0, m_fieldPeriod = 0.0;
        int m_most = 1;
        double m_mean = 0.0, m_high = 0.0; // a picture's cost: smoothed, and the highest lately
        double m_readyFirst = -1.0, m_readyEach = 0.0; // the longest lately (below zero: not known)
        double m_eachMean = 0.0;           // the time between two pictures of a frame, smoothed (0: not known)
        int m_count = -1;                  // the count in force
        int m_turn = 0;
        Why m_why = Why::None;
        std::deque<bool> m_recent;         // the last frames at this count: a picture was lost (newest last)
        int m_lost = 0;                    // ... in so many of them
        struct Evidence { double room, first, each; };
        std::deque<Evidence> m_evidence;   // the last frames at this count in a row without trouble: their room, and
                                           // when their pictures were ready
        std::vector<double> m_factors;     // per count: the room a raise to it asks for, in the cost of the pictures it adds
        bool m_raised = false;             // the count was raised and has not held kLostOf frames yet
        double m_meanAtLesson = 0.0;       // a picture's cost when a raise last failed (0: none to forget)
        bool m_heldUp = false;             // a frame told of since the last decision had the game held up
        int m_sinceMeasure = 0;
        int m_pictures = 0, m_step = 1;
        bool m_measuring = false;
    };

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
}
