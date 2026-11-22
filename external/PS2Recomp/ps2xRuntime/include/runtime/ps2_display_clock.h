// Issue 049 Part 2, amendment v3.5 (change 2 and 9): the display's clock.
// When is each coming refresh on screen? Pure code: every time is passed in (milliseconds on the PC's steady
// clock); the platform code that reads the system's reports feeds an Estimator, a test run uses a test display.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

namespace ps2x::display_clock
{
    // A display as the window sees it.
    struct Grid
    {
        bool follows = false;  // it shows a picture when it is presented (variable refresh in effect, or VSYNC OFF)
        double periodMs = 0.0; // fixed rate: the time between two refreshes; follows: the shortest time between two
                               // pictures (its top rate), 0 = not known
        double originMs = 0.0; // fixed rate: the instant of refresh 0
    };

    inline double instantOf(const Grid &grid, int64_t refresh)
    {
        return grid.originMs + static_cast<double>(refresh) * grid.periodMs;
    }
    // The first refresh strictly after `ms` (fixed rate, periodMs > 0).
    int64_t refreshAfter(const Grid &grid, double ms);
    // The first refresh at or after `ms` (fixed rate, periodMs > 0).
    int64_t refreshAtOrAfter(const Grid &grid, double ms);

    // A test display (hidden test runs have none): "60", "120", "144", "240" or any other rate in Hz: a fixed-rate
    // display whose refresh 0 is at `nowMs`; "follow" or "follow:<top rate in Hz>": a display that follows the
    // window. False when the text is not understood.
    bool parseTestDisplay(const char *text, double nowMs, Grid &out);

    // A fixed-rate display's clock from reports of single refreshes: each report is the time at which a program
    // saw a refresh (a swap that waited for it returned, or the system named it). Reports are late by a varying
    // amount and some refreshes are not reported at all. The estimate is the straight line through the last
    // `window` reports (least squares over refresh numbers): its slope is the period, and a report's usual
    // lateness is part of the line, which moves every picture alike.
    class Estimator
    {
      public:
        explicit Estimator(double nominalPeriodMs, size_t window = 240);
        // A refresh seen at `ms`; its number is worked out from the time since the report before.
        void report(double ms);
        // The same when the system names the refresh (X11: the msc of a Present event).
        void report(int64_t number, double ms);
        size_t reports() const { return m_reports.size(); }
        // At least 8 reports and a period within 5 % of the nominal one.
        bool settled() const;
        Grid grid() const;
        // How far the reports lie from the line (root mean square, ms).
        double spreadMs() const { return m_spreadMs; }
        void reset();

      private:
        void fit();
        struct Report { double number, ms; };
        double m_nominalMs;
        size_t m_window;
        std::deque<Report> m_reports;
        double m_periodMs, m_originMs = 0.0, m_spreadMs = 0.0;
        double m_firstNumber = 0.0;
    };

    // ---- A real display's clock from the driver's reports (issue 049 amendment v3.12, step 5) ----

    // What the graphics driver reports of one presented picture.
    struct ShownReport
    {
        uint64_t present = 0;  // the present's number (growing)
        double calledMs = 0.0; // when the window handed the picture over (its present call)
        double outMs = 0.0;    // when its first pixel left for the display
        double meantMs = 0.0;  // above 0: the hand-over was aimed at a refresh; that refresh's instant on the grid
    };

    // The display the window presents on, worked out from those reports and the refresh time the driver names.
    //  - Fixed: the reports lie on the driver's refresh grid. The grid handed out is the grid of hand-over
    //    deadlines: the instant of refresh n is the latest time a picture can be handed over and still be shown by
    //    refresh n. The refresh itself comes leadMs() later, the same for every picture.
    //  - Follows: the reports follow the hand-overs and not a grid (variable refresh in effect, or no vsync where
    //    the system shows a picture at once). The grid says `follows`, with the driver's refresh time as the
    //    shortest time between two pictures.
    //  - Unknown: no reports, or too few (a hidden window, a screen that is off, a driver that has none).
    // On a display that follows, pictures handed over on whole refresh times look like a grid and are taken for
    // one; the fixed-rate rule is right on both kinds (spec, change 3).
    class RealDisplay
    {
      public:
        enum class Kind { Unknown, Fixed, Follows };
        // The driver's refresh time (0: not known). Another one (more than half a hundredth off) starts the clock
        // anew; the driver's own small corrections of it do not (measured: 4.1666 to 4.1668 ms within one run).
        void refresh(double periodMs);
        void report(const ShownReport &report);
        Kind kind() const { return m_kind; }
        // False while the display is not known well enough to make pictures for it.
        bool grid(Grid &out) const;
        // Fixed: the time from a hand-over deadline to its refresh. A picture handed over at any time is shown
        // between this lead and one refresh more after its hand-over, never sooner, and later only when the system
        // was slow. So the lead is taken from the short end of the last such times: their 10th hundredth, less a
        // tenth of a refresh (measured on a 240 Hz display: the times lie evenly between 4.7 and 8.9 ms). It is
        // learned from pictures handed over at any time (the game's own, field by field). Pictures aimed at a
        // refresh all come at one place between two deadlines and say nothing new about the lead, so they leave it
        // alone, unless most of them are not shown by the refresh they were aimed at: then the lead is wrong (the
        // window is shown another way now) and is taken from them: the middle of their times from the deadline
        // they were aimed at to the refresh that showed them.
        double leadMs() const { return m_leadMs; }
        size_t reports() const { return m_latencies.size() + m_aimed.size(); }
        // Of the last pictures aimed at a refresh (at most 32): how many another refresh showed.
        size_t aimedMissed() const;
        // Whether a picture aimed at the refresh of deadline `meantMs` was shown by that refresh.
        bool madeItsRefresh(double meantMs, double outMs) const;
        void reset();

      private:
        double m_nominalMs = 0.0;
        Estimator m_line{1.0};
        std::deque<double> m_offs;      // the last reports' distances from a whole number of refreshes, in refreshes
        std::deque<double> m_latencies; // hand-over to refresh, of the last pictures handed over at any time
        std::deque<double> m_aimed;     // of the last pictures aimed at a refresh: that refresh's deadline to the refresh that showed it
        std::deque<bool> m_missed;      // ... and whether another refresh showed them
        bool m_haveLead = false;
        Kind m_kind = Kind::Unknown;
        bool m_have = false;
        uint64_t m_lastPresent = 0;
        double m_lastOutMs = 0.0;
        double m_leadMs = 0.0;
    };

    // ---- Shared between the window and the code that decides which pictures to make (thread-safe) ----

    // Milliseconds on the PC's steady clock, as every time in this file.
    double toMs(std::chrono::steady_clock::time_point time);
    std::chrono::steady_clock::time_point fromMs(double ms);
    double nowMs();

    // The display the window presents on (window thread); false until one is published.
    void publish(const Grid &grid);
    bool published(Grid &out);
    // The display is not known any more (a real display whose reports stopped): nothing is published.
    void withdraw();

    // DW5XL issue 049 v3.18: whether in-between pictures are on (FRAME RATE above the game's 50, or the tests'
    // PS2X_SMOOTH_SHOW=1). The game sets it at a battle frame's start; the window's loop follows it (it asks the
    // driver for its reports and takes the pictures only while it is on).
    void setPicturesOn(bool on);
    bool picturesOn();

    // Where between two hand-over deadlines of a real fixed-rate display a picture is handed over: this part of a
    // refresh before its own deadline, so a fifth of a refresh after the deadline before. After a hand-over the
    // graphics card and the system can only add time, never take any away, so the picture gets as much room as
    // the clock allows; the fifth is twice what the lead may be off (a tenth of a refresh, see leadMs).
    // Measured 2026-11-14 (240 Hz display, normal window, light battle): handed over in the middle between two
    // deadlines, 17 % of the in-between pictures were shown one refresh late.
    constexpr double kAimBeforeDeadline = 0.8;

    // What the window's turns need from their start to their present, the longest of the last 32 (the window aims a
    // picture so its turn can be done by then). Issue 049 (fixed 2026-11-18 night, work log 22:53, cause 2): a turn
    // while the game is paused (the MENU, PC SETTINGS: their pages being built, 310 ms once) is no turn of the
    // running game and is not kept; it held the pictures after the MENU back by 300 ms each.
    class TurnTimes
    {
    public:
        void note(double ms, bool paused);
        double longest() const;

    private:
        double m_ms[32] = {};
        size_t m_at = 0;
    };

    // A timed picture: made for one instant on screen. The code that makes it announces it under the tag of its
    // picture read, before the read is started; the window takes it when the read arrives.
    struct Timed
    {
        double atMs = 0.0;    // the instant it is on screen
        int64_t refresh = -1; // fixed rate: the refresh it is made for
        uint32_t frame = 0;   // between game frames frame-1 and frame ...
        double t = 0.0;       // ... at t
        bool own = false;     // exactly the newer frame (t = 1)
        double instantMs = 0.0; // its newer frame's instant (the start of the field its list was sent in)
        double listMs = 0.0;  // when that list arrived (for the head start's measure)
        double queuedMs = 0.0; // when the picture was built and handed to the device
        double headStartMs = 0.0; // the head start in force when its instant was set
        bool isVoid = false;  // the time line moved on before it was shown
        // Issue 049, amendment v3.14: the game moment the picture shows: its newer frame's instant, less the share
        // of the frame's length it lies before it. The window shows moments in order: the game's own picture of
        // a frame stands for that frame's instant, and a picture of a moment at or before the one on screen is
        // not shown any more.
        double momentMs = 0.0;
        // Amendment v3.20: a picture of the loop (it has no instant until the window aims it: atMs 0), and the tag it
        // was announced under (set by announce()).
        bool loop = false;
        uint64_t tag = 0;
    };
    // Issue 049, amendment v3.14: the game's own pictures (the picture of the frame sent at a field's start is
    // there from the next field's start). Amendment v3.15 (approved 2026-11-16): each has its place on the time
    // line like every other picture, and the window shows it there, never before.
    //  - The earliest the window can show a field's own picture: how long after the field after its own began the
    //    window could have handed it over (noteOwnReady), the middle one of the last fifteen such times, so that one
    //    slow turn does not move it. On a display that follows the window the time line's head start is at least
    //    that.
    //  - The game's own picture held up: one that is presented more than a quarter field after its place
    //    (noteOwnShown; `fieldMs`: the length of a field, 0: nothing is counted), and a field whose own picture the
    //    window did not show at all (noteOwnLate). Counted, for the code that decides how many in-between pictures a
    //    frame gets.
    void noteOwnReady(double ms);
    double ownEarliestMs();
    void noteOwnShown(double lateMs, double fieldMs);
    void noteOwnLate(uint64_t pictures);
    uint64_t ownLateCount();
    // Amendment v3.16, step 3: the game's own pictures that were presented in time (noteOwnShown, not late).
    uint64_t ownInTimeCount();
    // Amendment v3.16, step 2: the graphics card's times as the window measures them (CardClock, below), for the
    // code that decides how many in-between pictures a frame gets: the card's time for the game's own drawing of
    // one frame (all its pieces and its picture), and for one in-between picture. takeCardTimes gives what was
    // noted since the last call, oldest first.
    void noteCardOwn(double ms);
    void noteCardPicture(double ms);
    void takeCardTimes(std::vector<double> &own, std::vector<double> &pictures);
    // The place on the time line of the own picture of the frame sent in field `field`: the instant it is to be
    // on screen (the code that keeps the time line announces it when the frame is finished; the window takes it
    // when the picture is there). A field without a place is shown as soon as it is there. Taking one forgets the
    // places of the fields before it.
    void announceOwn(uint64_t field, double atMs);
    bool takeOwnPlace(uint64_t field, double &atMs);
    // DW5XL issue 049, amendment v3.19: whether a field's own picture is shown when its turn comes: only when the
    // picture on screen shows an older moment than it (no in-between picture covered its moment). Off the grid its
    // turn is the place after the in-between picture that should cover it, so it stands in only for a missing one.
    bool ownStandsIn(double ownMomentMs, double momentOnScreenMs);
    // The place announced with whether it is on the grid (v3.19); announceOwn() alone: on the grid.
    void announceOwnPlace(uint64_t field, double atMs, bool onGrid);
    bool takeOwnPlace(uint64_t field, double &atMs, bool &onGrid);

    // ---- Issue 049, amendment v3.20 (approved 2026-11-18): the in-between pictures drawn in a loop ----
    // The window shows the loop's pictures in the order they come, each as soon as it may be shown. A number of FRAME
    // RATE is a frame limiter, as in games: `stepMs` (0: none, the screen's rate or UNLOCKED).
    //  - Each shown picture has a slot: the later of one step after the slot before and when the window can hand it
    //    over (`readyMs`: now plus what a turn takes). So no picture comes sooner than one step after the one before,
    //    and a late one moves the rhythm on from where it was shown.
    //  - Fixed rate: it is aimed at the first refresh at or after its slot (a step of whole refreshes keeps them: 80
    //    on 240 Hz is every third; 60 on 144 Hz lies 2 or 3 refreshes apart, 60 a second), and at least one refresh
    //    after the last one shown. A display that follows: at its slot, and no sooner than its shortest time between
    //    two pictures (`periodMs`, when known) after the last one.
    //  - The first picture (`last.have` false): its slot is `readyMs`.
    // Returns the instant to aim at (fixed rate: that refresh's instant) and sets `slotMs`; the caller keeps both
    // in `last` once the picture is shown. Pure.
    struct LoopLast
    {
        bool have = false;
        double slotMs = 0.0; // the slot of the picture shown last
        double atMs = 0.0;   // the instant it was aimed at
    };
    double loopDue(const Grid &grid, const LoopLast &last, double stepMs, double readyMs, double &slotMs);
    // The game's own picture while the loop draws: not shown for a frame the game said its pictures are drawn for
    // (`hidden`); otherwise shown when its moment is newer than the one on screen. No fallback (v3.20 takes it out).
    bool ownShownInLoop(bool hidden, double ownMomentMs, double momentOnScreenMs);
    // FRAME RATE's step for the window's limiter (ms; 0: none), set by the game at a battle frame's start.
    void setLoopStep(double stepMs);
    double loopStep();
    // UNLOCKED (set with the step): on a display that follows the window no top rate holds the pictures back (VSYNC
    // off: as many as the PC draws, above the screen's rate; amendments v3.18, v3.20).
    void setLoopUnlocked(bool unlocked);
    bool loopUnlocked();
    // The window's turn for the first of the loop's pictures (pure). As a game's frame limiter, the rhythm is kept
    // from slot to slot: a picture the card had finished in time (`pictureReadyMs`, plus what a turn takes,
    // `turnMs`) is aimed at its slot even when the window woke a little late; only a picture finished after its slot,
    // or a window that comes after the instant it was aimed at, moves the rhythm on (loopDue from that time).
    // `leadMs`: how long before its instant a turn starts. Present now (`present`, aimed at `aimedMs`, its slot
    // `slotMs`), or wake at `wakeMs`.
    struct LoopTurn
    {
        bool present = false;
        double aimedMs = 0.0, slotMs = 0.0, wakeMs = 0.0;
    };
    LoopTurn loopTurn(const Grid &grid, const LoopLast &last, double stepMs, bool unlocked, double pictureReadyMs,
                      double nowMs, double turnMs, double leadMs);
    // The loop's pictures on their way: announced (a Timed with `loop`) and not yet shown, left out or given up.
    // Every way out ends one: report() of its Outcome (shown, late, given up), or loopEnded() (a picture the window
    // could not take: void, another size, read back instead of handed over). The loop is woken at each end
    // (setLoopWake). One not heard of for kLoopLostMs is counted lost (`lost`), so a way out that was missed cannot
    // hold the loop up for ever; the log says how many.
    // A picture the window has handed to the screen (presented) is still on its way until its report; loopHanded()
    // marks it, and `notHanded` counts the others (a number of FRAME RATE starts the next picture only when there are
    // none: v3.20's text, fixed 2026-11-18 evening). The loop is woken then too.
    constexpr double kLoopLostMs = 250.0;
    void loopEnded(uint64_t tag);
    void loopHanded(uint64_t tag);
    int loopOnTheirWay(double nowMs, uint64_t *lost = nullptr, int *notHanded = nullptr);
    void loopForget();
    void setLoopWake(std::function<void()> wake);

    void announce(uint64_t tag, const Timed &timed);
    bool take(uint64_t tag, Timed &out);
    // Announced pictures for an instant at or after `atMs` are void (the time line moved on to a newer frame).
    void voidFrom(double atMs);
    // The latest instant any announced picture was made for (0: none yet).
    double latestAnnouncedMs();
    void forgetAnnounced();
    // How a timed picture fared (the window reports, the code that chooses head start and rate takes them).
    struct Outcome
    {
        Timed timed;
        double startedMs = 0.0; // its read was started: its drawing had left the device
        double readyMs = 0.0;   // its read was finished
        double handMs = 0.0;    // what the window needed from taking it to handing it over (a dropped one: the last such time)
        bool shown = false;     // false: it missed its instant
        bool givenUp = false;   // it was never drawn (issue 049 v3.7: the pictures' device gave it up); then not shown
        bool skipped = false;   // ... because its place had passed when its turn to start came (v3.17, fix 4)
    };
    void report(const Outcome &outcome);
    void takeOutcomes(std::vector<Outcome> &out);

    // Issue 049, amendment v3.16 (approved 2026-11-16): the graphics card's time for one piece of work (a field's
    // own picture with the frame's drawing behind it, or an in-between picture), from when each was sent to the card
    // and when the card had finished it. The card works its pieces off one after the other, so a piece took it from
    // when it was sent, or from when the piece before it was finished, whichever is later. Pure: no clock of its own.
    class CardClock
    {
      public:
        // A piece sent at `sentMs` and finished at `finishedMs`, told in the order the card finished them. Returns
        // how long it took the card (never below zero). A piece told after one that finished later (two watchers
        // tell their pieces on their own) is counted in disordered() and takes nothing: the sum of the times is
        // never more than the time gone by.
        double add(double sentMs, double finishedMs);
        uint64_t disordered() const { return m_disordered; }
        void reset();

      private:
        bool m_have = false;
        double m_last = 0.0; // when the piece told last was finished
        uint64_t m_disordered = 0u;
    };

    // DW5XL-DEBUG PS2X_SMOOTH_TIMELINE=1: the time-line log lines the 049 test reads ([smooth:list], [smooth:shown],
    // [smooth:game], [smooth:rate], [smooth:missed]).
    bool logTimeline();
}
