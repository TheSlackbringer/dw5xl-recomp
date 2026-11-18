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
#include <utility>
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
        // The last call covered a stretch (not the line's first frame). Its end is the place of the game's own
        // picture of that frame (t = 1; amendment v3.15).
        bool haveStretch() const { return m_have && m_haveEnd; }

        // Amendment v3.19 (step 2 corrected, G, owner 2026-11-17): the game's own picture of the frame just placed has
        // its place at the stretch's end, and is on the grid when that end is one of the step's places (on a display
        // that follows the window always: its count's pictures are spaced evenly between two own pictures). Off the
        // grid the window shows it only where no in-between picture came (display_clock::ownTurn): no stand-in.
        struct OwnPlace
        {
            bool have = false;   // a stretch was placed
            bool onGrid = false;
            double atMs = 0.0;
        };
        OwnPlace ownPlace(const Display &display) const;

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
        // `count`: how many in-between pictures a frame were in force when the frame was decided (amendment v3.15).
        void add(double nowMs, uint32_t frame, double used, double spare, int count = 0);
        bool measured() const { return !m_frames.empty(); }
        // Measurements cover less than half a second so far: the line should take wanted() at once.
        bool warmingUp() const { return m_frames.empty() || m_lastMs - m_firstMs < 500.0; }
        // A picture was measured within the measure's window: what it wants is of now (amendment v3.15: without
        // pictures nothing is held for them).
        bool fresh(double nowMs) const { return m_any && nowMs - m_lastMs <= kWindowMs; }
        double wanted() const { return m_wanted; }
        // Amendment v3.15: what the frames decided at `count` pictures a frame or fewer needed, by the same rule.
        // The time line takes this for the count in force: what a higher count needed says nothing of this one, so
        // a count that was tried and taken back does not move the line (measured 2026-11-16 at 4X: three a frame
        // after a load put the line at its limit, and it took seconds to come back). False: no such frame in the
        // window.
        bool wantedAt(int count, double &out) const;
        // The largest need of the window (what one picture needed at most; the answer until v3.8): for logs.
        double largest() const { return m_largest; }

      private:
        struct Frame
        {
            double ms = 0.0; // when its first picture was reported
            uint32_t frame = 0;
            double need = 0.0;
            int count = 0;
        };
        // The rule: from the largest need down, the first that frames reached in kMoments separate moments or in
        // kFrames frames; else the largest. `row`: (frame, need) in the game's order. False: no frame.
        static bool rule(const std::vector<std::pair<uint32_t, double>> &row, double &wanted, double &largest);
        std::deque<Frame> m_frames; // one per game frame with a measured picture, oldest first
        double m_firstMs = 0.0, m_lastMs = 0.0, m_wanted = 0.0, m_largest = 0.0;
        bool m_any = false;
    };

    // Amendment v3.15 (approved 2026-11-16): the head start the time line is asked for. Every picture, the game's
    // own included, has its place on the line, so the line stands where the pictures need it:
    //  - `wanted`: what the in-between pictures need (HeadStartMeter);
    //  - a display that follows the window: at least `earliest`, the earliest the window can show the game's own
    //    picture (the in-between pictures lie between those; a line before it would ask for the game's own picture
    //    before it exists);
    //  - a fixed-rate display: the line may run ahead of the game's own pictures (every refresh has a picture of
    //    its own), so only `wanted` counts;
    //  - never more than one game frame (`field`): after that the next game picture is there.
    //    On a fixed-rate display the game's own picture is shown by the first refresh at or after its place, so
    //    the limit is one refresh (`period`) less there: that refresh is then within two game frames of the frame.
    double headStartFor(bool follows, double wanted, double earliest, double field, double period);

    // Amendment v3.17 (approved 2026-11-17): how many in-between pictures a game frame gets, decided for every frame
    // the way Zelda 64: Recompiled's renderer (RT64) does it, from the measured times alone. It replaces the count of
    // v3.14 to v3.16 and its lasting state (raises on ten clean frames, lowerings on five lost of fifty, a doubled
    // room after a failed raise, scenes, growth figures, a measuring picture every tenth frame at none). Measured
    // 2026-11-17 at 4X: with that state at none the graphics card idled, lowered its clock (2,475 to 1,401 MHz), took
    // 1.4 to 1.75 times as long for the same drawing, and the count stayed at none from frame 478 to the run's end.
    //  - Every frame asks for the display's full count: a picture for every refresh of a fixed-rate display, the top
    //    rate of a display that follows the window; never more than the caller's own limit.
    //  - Of those, as many as fit by the measured times: on the graphics card kShare of a game frame, less the card's
    //    time for the game's own drawing, divided by its time for an in-between picture; on the pictures' device
    //    kShare of a game frame divided by a picture's device time. Each time is the mean of what was measured in
    //    the last kFrames game frames (the last such mean while nothing was measured).
    //  - None only when the times leave no room for one picture.
    //  - One fewer for the next decision only, when the game was held up or the window presented one of the game's
    //    own pictures late or not at all (RT64's one-off reduction when its presenter fell behind).
    //  - Nothing else is remembered from frame to frame.
    // A picture whose place on the time line has passed when its turn to start comes is not started (the pictures'
    // device, PictureDevice::Picture::notAfterMs); on a fixed-rate display the step is chosen for the frame (stepFor).
    class FrameBudget
    {
      public:
        static constexpr double kShare = 0.9; // of a game frame: the graphics card has that long, and so has the pictures' device
        static constexpr int kFrames = 10;    // the times are the mean of the last this many game frames (0.2 s at 50)

        enum class Why { None, Display, Device, Card, HeldUp, OwnLate };

        // The display and the game; `most`: the caller's own limit of pictures a frame. The same display while its
        // times move by less than half a hundredth (2026-11-16: a real fixed-rate display's refresh time is measured
        // from the driver's reports and moves in its fourth decimal all the time).
        void configure(bool follows, double displayPeriod, double fieldPeriod, int most);
        // A picture's time on its device, as measured since the last frame (ms; the mean of the pictures done).
        void cost(double ms);
        // The graphics card's time (ms) for the game's own drawing of one frame, and for one in-between picture, as
        // the window measured them (display_clock::CardClock; v3.16).
        void cardOwn(double ms);
        void cardPicture(double ms);
        // The game was held up (Why::HeldUp), or the window presented one of the game's own pictures late or not at
        // all (Why::OwnLate): the next decision is one fewer. Several before one decision are one.
        void trouble(Why why);
        // Decides this frame: the pictures it gets.
        int decide();

        int pictures() const { return m_pictures; } // the last decision
        int count() const { return m_decided ? m_pictures : -1; } // ... below zero: nothing decided yet
        bool on() const { return m_pictures > 0; }
        int perFrame() const { return m_follows ? m_pictures : 0; } // following display: in-between pictures a frame
        int mostPictures() const; // what the display's rate asks of the device at most
        // Fixed rate: the largest step that still shows more pictures than the game makes (a picture every so many
        // refreshes).
        int largestStep() const;
        double deviceTime() const { return m_device; }      // the means the last decision was made from (ms; 0: not known)
        double cardOwnTime() const { return m_own; }
        double cardPictureTime() const { return m_picture; }
        Why why() const { return m_why; } // what decided the last count
        static const char *name(Why why);

      private:
        // What was measured in the last kFrames frames: per frame its sum and how many.
        struct Recent
        {
            std::deque<std::pair<double, int>> frames;
            double last = 0.0;  // the last mean (0: nothing measured yet)
            void add(double ms);
            double close();     // the mean of the frames kept (or the last one), and a new frame begins
        };
        int byDisplay() const;
        bool m_configured = false, m_follows = false, m_decided = false;
        double m_displayPeriod = 0.0, m_fieldPeriod = 0.0;
        int m_most = 1;
        Recent m_deviceTimes, m_ownTimes, m_pictureTimes;
        double m_device = 0.0, m_own = 0.0, m_picture = 0.0;
        bool m_reduce = false;
        Why m_reduceWhy = Why::None, m_why = Why::None;
        int m_pictures = 0;
    };

    // Amendment v3.17, fix 2: on a fixed-rate display, the smallest step (a new picture every `step`-th refresh)
    // whose pictures in this frame's stretch are no more than `pictures`, as the time line would make them (a copy
    // of `line` is asked, with the arguments of the frame() call to come). When even `largest` gives more, `largest`
    // (the caller keeps the last-due `pictures` of them). v3.18: no step below `smallest` (FRAME RATE's whole step of
    // the display, dw5xl_frame_rate.h).
    int stepFor(const TimeLine &line, uint32_t number, double instant, double field, const Display &display, int pictures,
                int largest, int smallest = 1);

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
