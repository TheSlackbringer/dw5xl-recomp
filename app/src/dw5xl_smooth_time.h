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

    // "Never slower" (v3.5, change 6): how many pictures per game frame this PC makes without holding the game up.
    // The choice is one of a few levels, from the fewest pictures (a fixed-rate display: the largest step that
    // still shows at least the game's own rate; a following display: one picture per game frame) to the most
    // (every refresh; as many per frame as the display's top rate and the caller allow).
    // The measure of harm is the game's own spare time: how long before the field in which it sends a list the
    // game had finished building it. A level fits while the game keeps its reserve. Measured 2026-11-11: with no
    // pictures the game has 13-16 ms to spare in the light battle and never comes near its reserve; pictures that
    // run a few milliseconds past the field's start do not hurt it; a single short moment can be a hiccup of the
    // PC. So only repeated trouble counts.
    //  - It starts at the fewest.
    //  - Up one level: after kWindow frames without the game held up and without a picture that did not fit, and
    //    only when the pictures the next level
    //    adds to a frame's largest batch fit before the next field's start in the tightest frame since this level
    //    began. (Measured 2026-11-11: a guess from the game's spare time let the rate climb to three pictures in a
    //    frame, which then cost the game fields. A level that only makes the largest batch more frequent needs
    //    no more room.)
    //  - Down one level: when the game was held up in kHeldUpMoments separate moments, or in kHeldUpFrames
    //    frames, of the last kWindow. Below the fewest: off (no pictures; the window shows the game's own).
    //  - Pictures that did not fit (v3.8, change 3; the pictures' own device): a frame with a picture that was cut
    //    off, because it was still being drawn when the next frame's pictures needed the device. It counts as the
    //    game held up does: two separate moments, or ten frames, bring the rate down one level. At the fewest
    //    pictures they pause ("off") and are tried again after the wait. Nothing foretold counts: a picture that
    //    ran to its end, however late, is the head start's matter.
    //  - After every change the next kSettle frames are not judged (the game needs a few frames to recover).
    //  - A level that did not fit is tried again only after a wait that doubles each time.
    class RateChoice
    {
      public:
        // The numbers of the rule (frames are game frames):
        static constexpr int kWindow = 100;        // the frames looked at (2 s at 50 a second)
        static constexpr int kHeldUpMoments = 2;   // "down": the game was held up in this many separate moments of them
        static constexpr int kHeldUpFrames = 10;   // ... or in this many of them
        static constexpr int kSettle = 25;         // frames not judged after a change
        static constexpr int kFirstWait = 1000;    // a level that did not fit waits 1000 frames (20 s), then twice
        static constexpr int kLongestWait = 16000; // that each time, at most 16000 (about five minutes)

        // One game frame as measured.
        struct Frame
        {
            bool heldUp = false; // the game finished its next frame with less than its reserve to spare, or missed its field
            bool cutOff = false; // v3.8, the pictures' own device: a picture of the frame was cut off (it was still
                                 // being drawn when the next frame's pictures needed the device)
            double spare = 0.0;  // the game's spare time in that frame
            double reserve = 0.0; // the spare time the game is to keep
            double room = 0.0;   // how long before the next field began the frame's last picture left the device
                                 // (below zero: after it); a frame without pictures: the length of a field
            double cost = 0.0;   // the device time of one picture (0: not known)
        };

        // The display and the game: a change starts the choice afresh. `mostPerFrame`: the caller's own limit.
        void configure(bool follows, double displayPeriod, double fieldPeriod, int mostPerFrame);
        void frame(const Frame &frame);

        bool on() const { return m_level >= 0; }
        int step() const;     // fixed rate: a new picture every step-th refresh
        int perFrame() const; // following display: pictures per game frame
        int level() const { return m_level; }
        int levels() const { return m_levels; }
        double picturesPerFrame(int level) const;
        // The most pictures one frame gets at a level (a frame's share of the refreshes is not a whole number).
        int largestBatch(int level) const;

      private:
        void changed();
        bool m_configured = false, m_follows = false;
        double m_displayPeriod = 0.0, m_fieldPeriod = 0.0;
        int m_most = 1, m_levels = 1, m_level = 0;
        std::deque<Frame> m_frames;      // since the last change, newest last, at most kWindow
        int m_settle = 0;                // frames still not judged after a change
        double m_leastRoom = 1e18;       // the tightest frame since this level began
        double m_leastSpare = 1e18;      // the game's least spare time since this level began
        int64_t m_count = 0;             // frames seen
        std::vector<int64_t> m_notBefore; // per level: not tried again before this frame count
        std::vector<int> m_wait;         // per level: the wait its next failure gets
    };

    // Amendment v3.14 (approved 2026-11-15): how many in-between pictures a game frame gets is decided for every
    // frame from what the last pictures cost, straight for the display's rate. It replaces the rate choice of
    // v3.5 and v3.8 (levels climbed one by one; a level that did not fit waited 20 seconds to five minutes).
    //  - Not known yet what a picture costs: as many as the display's rate asks for (no climb).
    //  - Known: as many as the pictures' device draws in nine tenths of a game frame, by the highest cost a picture
    //    had lately (the next frame's pictures need the device after one frame), and no more than can each be
    //    handed to the window before its instant, by the longest time that took lately.
    //  - Trouble in the frame before (the game lost its reserve, or a picture was cut off): one fewer than that
    //    frame started, at once: a limit.
    //  - The limit goes up by one when the last kEvidence frames at it had no trouble and, in the tightest of
    //    them, room on the device for another picture at the highest cost. If that raise makes trouble, the next
    //    one asks for twice the room (and so on): a count that does not fit is not tried over and over.
    //  - What trouble taught is forgotten when a picture's cost has changed by a tenth (another scene).
    //  - While none fits there are no pictures to measure. Then one picture is started every kEvidence-th frame,
    //    unless the game was held up in the frame before; the next frames decide from what it measured.
    // Nothing here counts time: every step is taken on measurements of frames.
    // The number is turned into the time line's terms: on a display that follows the window, that many in-between
    // pictures a game frame beside the game's own picture, not faster than the display's top rate; on a
    // fixed-rate display the smallest step between refreshes whose largest batch of a frame is that many (none
    // when even the largest step that still shows the game's rate needs more).
    class FrameBudget
    {
      public:
        static constexpr double kShare = 0.9;   // of a game frame: the pictures' device has that long
        static constexpr double kDecay = 0.98;  // the highest values lately: each frame they come down by this
        static constexpr double kChanged = 0.9; // another scene: a picture's cost below this share, or above 1 / it
        static constexpr int kEvidence = 10;    // frames a raise is decided from; a measuring picture every so many
        static constexpr double kMostRoom = 64.0; // the room asked for doubles up to this many pictures' cost

        // The display and the game; `most`: the caller's own limit of pictures a frame.
        void configure(bool follows, double displayPeriod, double fieldPeriod, int most);
        // A picture's cost on its device as measured since the last frame (ms; the mean of the pictures done).
        void cost(double ms);
        // How long after a frame's end its first picture could be handed to the window, and how much later each
        // further one (ms; `eachMs` below zero: the frame had one picture). One call per frame with pictures.
        void ready(double firstMs, double eachMs);
        // The frame before.
        struct Before
        {
            int started = 0;     // pictures it started
            bool heldUp = false; // the game finished its next frame with less than its reserve, or missed its field
            bool cutOff = false; // a picture was cut off: still being drawn when the next frame's needed the device
            double room = 0.0;   // how long before the next frame's end its last picture left the device (ms)
        };
        // Decides this frame: the pictures the device may draw for it. `untilLine`: from now (the frame's end) to
        // the start of the frame's stretch on the time line (ms).
        int frame(const Before &before, double untilLine);

        int pictures() const { return m_pictures; }    // the last decision
        bool measuring() const { return m_measuring; } // ... was a single measuring picture
        int limit() const { return m_limit; }          // from trouble: at most so many (-1: none)
        bool on() const { return m_pictures > 0; }
        int step() const { return m_step; } // fixed rate: a new picture every step-th refresh
        int perFrame() const { return m_follows ? m_pictures : 0; } // following display: in-between pictures a frame
        int mostPictures() const; // what the display's rate asks of the device at most
        double highCost() const { return m_high; }
        double highReady() const { return m_readyFirst; }

      private:
        int byDisplay() const;
        int largestStep() const;
        int batch(int step) const;
        bool inTime(int pictures, int step, double untilLine) const;
        bool m_configured = false, m_follows = false;
        double m_displayPeriod = 0.0, m_fieldPeriod = 0.0;
        int m_most = 1;
        double m_mean = 0.0, m_high = 0.0; // a picture's cost: smoothed, and the highest lately
        double m_readyFirst = -1.0, m_readyEach = 0.0; // the longest lately (below zero: not known)
        int m_limit = -1;
        double m_meanAtLimit = 0.0;
        double m_factor = 1.0;             // the room a raise asks for, in pictures' cost
        bool m_raised = false;             // the limit was raised and has not held kEvidence frames yet
        std::deque<double> m_rooms;        // the frames at the limit without trouble: their room, newest last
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
