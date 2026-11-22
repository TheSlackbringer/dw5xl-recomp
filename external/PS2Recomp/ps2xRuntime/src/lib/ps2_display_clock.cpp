// Issue 049 Part 2, amendment v3.5: the display's clock (see runtime/ps2_display_clock.h).
#include "runtime/ps2_display_clock.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <atomic>
#include <mutex>

namespace ps2x::display_clock
{
    int64_t refreshAfter(const Grid &grid, double ms)
    {
        if (!(grid.periodMs > 0.0))
            return 0;
        return static_cast<int64_t>(std::floor((ms + 1e-6 - grid.originMs) / grid.periodMs)) + 1;
    }

    int64_t refreshAtOrAfter(const Grid &grid, double ms)
    {
        if (!(grid.periodMs > 0.0))
            return 0;
        return static_cast<int64_t>(std::ceil((ms - 1e-6 - grid.originMs) / grid.periodMs));
    }

    bool parseTestDisplay(const char *text, double nowMs, Grid &out)
    {
        if (!text || !*text)
            return false;
        Grid grid;
        if (std::strncmp(text, "follow", 6) == 0)
        {
            grid.follows = true;
            if (text[6] == ':')
            {
                const double hz = std::atof(text + 7);
                if (!(hz > 0.0))
                    return false;
                grid.periodMs = 1000.0 / hz;
            }
            else if (text[6] != '\0')
                return false;
            out = grid;
            return true;
        }
        char *end = nullptr;
        const double hz = std::strtod(text, &end);
        if (end == text || *end != '\0' || !(hz >= 1.0) || hz > 2000.0)
            return false;
        grid.periodMs = 1000.0 / hz;
        grid.originMs = nowMs;
        out = grid;
        return true;
    }

    Estimator::Estimator(double nominalPeriodMs, size_t window)
        : m_nominalMs(nominalPeriodMs), m_window(window < 8 ? 8 : window), m_periodMs(nominalPeriodMs)
    {
    }

    void Estimator::reset()
    {
        m_reports.clear();
        m_periodMs = m_nominalMs;
        m_originMs = 0.0;
        m_spreadMs = 0.0;
    }

    void Estimator::report(double ms)
    {
        double number = 0.0;
        if (!m_reports.empty())
        {
            // Refreshes since the report before: from the period known so far, at least one.
            const double steps = std::round((ms - m_reports.back().ms) / m_periodMs);
            number = m_reports.back().number + (steps < 1.0 ? 1.0 : steps);
        }
        m_reports.push_back({number, ms});
        fit();
    }

    void Estimator::report(int64_t number, double ms)
    {
        if (m_reports.empty())
            m_firstNumber = static_cast<double>(number);
        const double n = static_cast<double>(number) - m_firstNumber;
        if (!m_reports.empty() && n <= m_reports.back().number)
            return; // an old or repeated report
        m_reports.push_back({n, ms});
        fit();
    }

    void Estimator::fit()
    {
        while (m_reports.size() > m_window)
            m_reports.pop_front();
        const double count = static_cast<double>(m_reports.size());
        if (m_reports.size() < 2)
        {
            m_originMs = m_reports.empty() ? 0.0 : m_reports.front().ms - m_reports.front().number * m_periodMs;
            return;
        }
        // Least squares around the means (the numbers grow without bound; the sums stay small this way).
        double meanN = 0.0, meanT = 0.0;
        for (const Report &r : m_reports)
        {
            meanN += r.number;
            meanT += r.ms;
        }
        meanN /= count;
        meanT /= count;
        double nn = 0.0, nt = 0.0;
        for (const Report &r : m_reports)
        {
            nn += (r.number - meanN) * (r.number - meanN);
            nt += (r.number - meanN) * (r.ms - meanT);
        }
        // With few reports the slope is not trustworthy yet: the nominal period holds until 8 are in.
        if (m_reports.size() >= 8 && nn > 0.0)
            m_periodMs = nt / nn;
        m_originMs = meanT - m_periodMs * meanN;
        double squares = 0.0;
        for (const Report &r : m_reports)
        {
            const double off = r.ms - (m_originMs + m_periodMs * r.number);
            squares += off * off;
        }
        m_spreadMs = std::sqrt(squares / count);
    }

    bool Estimator::settled() const
    {
        return m_reports.size() >= 8 && std::fabs(m_periodMs - m_nominalMs) <= 0.05 * m_nominalMs;
    }

    // ---- A real display's clock from the driver's reports ----
    namespace
    {
        const size_t kEnoughReports = 12; // before anything is said about the display
        const size_t kOffsKept = 32;
        const size_t kLatenciesKept = 128;
        const size_t kAimedKept = 32;

        // The value a given part of the way through the sorted values (0 = smallest, 1 = largest).
        double partOf(std::deque<double> values, double part)
        {
            std::sort(values.begin(), values.end());
            const double at = part * static_cast<double>(values.size() - 1);
            const size_t low = static_cast<size_t>(std::floor(at));
            const size_t high = std::min(low + 1, values.size() - 1);
            return values[low] + (values[high] - values[low]) * (at - static_cast<double>(low));
        }
    }

    void RealDisplay::reset()
    {
        m_line = Estimator(m_nominalMs > 0.0 ? m_nominalMs : 1.0);
        m_offs.clear();
        m_latencies.clear();
        m_aimed.clear();
        m_missed.clear();
        m_haveLead = false;
        m_kind = Kind::Unknown;
        m_have = false;
        m_lastPresent = 0;
        m_lastOutMs = 0.0;
        m_leadMs = 0.0;
    }

    void RealDisplay::refresh(double periodMs)
    {
        if (!(periodMs > 0.0))
            periodMs = 0.0;
        if (std::fabs(periodMs - m_nominalMs) <= 0.005 * m_nominalMs)
            return;
        m_nominalMs = periodMs;
        reset();
    }

    void RealDisplay::report(const ShownReport &report)
    {
        if (!(m_nominalMs > 0.0))
            return;
        if (m_have && report.present <= m_lastPresent)
            return; // an old or repeated report
        if (m_have)
        {
            const double gap = report.outMs - m_lastOutMs;
            // A long silence (a minimised window, a screen that was off): what was known may not hold any more.
            if (gap > 64.0 * m_nominalMs)
                reset();
            // Two pictures in one refresh: the earlier one was never on screen; this report says nothing new.
            else if (gap < 0.5 * m_nominalMs)
            {
                m_lastPresent = report.present;
                return;
            }
            else
            {
                const double steps = std::max(1.0, std::round(gap / m_nominalMs));
                m_offs.push_back(std::fabs(gap - steps * m_nominalMs) / m_nominalMs);
                while (m_offs.size() > kOffsKept)
                    m_offs.pop_front();
            }
        }
        m_have = true;
        m_lastPresent = report.present;
        m_lastOutMs = report.outMs;
        const bool aimed = report.meantMs > 0.0;
        if (aimed)
        {
            m_aimed.push_back(report.outMs - report.meantMs);
            m_missed.push_back(m_haveLead && !madeItsRefresh(report.meantMs, report.outMs));
            while (m_aimed.size() > kAimedKept)
            {
                m_aimed.pop_front();
                m_missed.pop_front();
            }
        }
        else
        {
            m_latencies.push_back(report.outMs - report.calledMs);
            while (m_latencies.size() > kLatenciesKept)
                m_latencies.pop_front();
        }

        // On a grid, the gaps are whole refreshes (measured on a 240 Hz display: within 0.02 of one); pictures that
        // are shown when handed over leave gaps of their own. In between, the kind stays what it was.
        Kind kind = m_kind;
        if (m_offs.size() >= kEnoughReports)
        {
            const double middle = partOf(m_offs, 0.5);
            if (middle <= 0.06)
                kind = Kind::Fixed;
            else if (middle >= 0.12)
                kind = Kind::Follows;
        }
        if (kind == Kind::Fixed && m_kind == Kind::Follows)
            m_line = Estimator(m_nominalMs); // the reports taken while it followed are not on this grid
        if (kind != Kind::Follows)
            m_line.report(report.outMs);
        m_kind = kind;
        const double period = m_kind == Kind::Fixed ? m_line.grid().periodMs : m_nominalMs;
        if (aimed)
        {
            // Aimed pictures leave the lead alone unless most of them missed their refresh.
            if (m_haveLead && m_missed.size() >= kAimedKept && aimedMissed() * 2 >= m_missed.size())
            {
                m_leadMs = partOf(m_aimed, 0.5);
                m_latencies.clear(); // taken when the window was shown the other way
                std::fill(m_missed.begin(), m_missed.end(), false);
            }
        }
        else if (m_latencies.size() >= kEnoughReports)
        {
            m_leadMs = partOf(m_latencies, 0.1) - 0.1 * period;
            m_haveLead = true;
        }
    }

    bool RealDisplay::madeItsRefresh(double meantMs, double outMs) const
    {
        return std::fabs(outMs - (meantMs + m_leadMs)) <= 0.5 * m_nominalMs;
    }

    size_t RealDisplay::aimedMissed() const
    {
        return static_cast<size_t>(std::count(m_missed.begin(), m_missed.end(), true));
    }

    bool RealDisplay::grid(Grid &out) const
    {
        if (m_kind == Kind::Follows)
        {
            Grid grid;
            grid.follows = true;
            grid.periodMs = m_nominalMs;
            out = grid;
            return true;
        }
        if (m_kind != Kind::Fixed || !m_line.settled() || !m_haveLead)
            return false;
        Grid grid = m_line.grid();
        // The line must be the driver's own grid: its refresh time, and the reports close to it.
        if (std::fabs(grid.periodMs - m_nominalMs) > 0.005 * m_nominalMs || m_line.spreadMs() > 0.1 * m_nominalMs)
            return false;
        grid.originMs -= m_leadMs;
        out = grid;
        return true;
    }

    namespace
    {
        std::mutex g_mutex;
        bool g_havePublished = false;
        Grid g_published;
        std::map<uint64_t, Timed> g_announced;
        struct OwnPlace
        {
            double atMs = 0.0;
            bool onGrid = true; // v3.19: on the rate's grid (off it the window shows it only where no in-between came)
        };
        std::map<uint64_t, OwnPlace> g_ownPlaces; // amendment v3.15: field -> the instant its own picture is to be on screen
        double g_latestMs = 0.0;
        std::vector<Outcome> g_outcomes;
        // Amendment v3.20: the loop's pictures on their way (tag -> when it was announced, and whether the window has
        // handed it to the screen), those counted lost, and who is woken when one ends or is handed.
        struct LoopWay
        {
            double queuedMs = 0.0;
            bool handed = false;
        };
        std::map<uint64_t, LoopWay> g_loopWay;
        uint64_t g_loopLost = 0;
        std::function<void()> g_loopWake;
        // Ends a loop picture (g_mutex held); true when it was on its way.
        bool endLoopLocked(uint64_t tag) { return g_loopWay.erase(tag) != 0u; }
        void wakeLoop()
        {
            std::function<void()> wake;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                wake = g_loopWake;
            }
            if (wake)
                wake();
        }
    }

    void TurnTimes::note(double ms, bool paused)
    {
        if (paused)
            return;
        m_ms[m_at++ % 32u] = ms;
    }

    double TurnTimes::longest() const
    {
        double most = 0.0;
        for (double ms : m_ms)
            most = std::max(most, ms);
        return most;
    }

    double toMs(std::chrono::steady_clock::time_point time)
    {
        return std::chrono::duration<double, std::milli>(time.time_since_epoch()).count();
    }

    std::chrono::steady_clock::time_point fromMs(double ms)
    {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(ms)));
    }

    double nowMs() { return toMs(std::chrono::steady_clock::now()); }

    void publish(const Grid &grid)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_published = grid;
        g_havePublished = true;
    }

    bool published(Grid &out)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_havePublished)
            out = g_published;
        return g_havePublished;
    }

    namespace
    {
        std::atomic<bool> g_picturesOn{false};
    }
    void setPicturesOn(bool on) { g_picturesOn.store(on, std::memory_order_release); }
    bool picturesOn() { return g_picturesOn.load(std::memory_order_acquire); }

    void withdraw()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_havePublished = false;
    }

    void announce(uint64_t tag, const Timed &timed)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // A read that never arrives leaves its entry behind: old ones go when the table grows (a loop picture has no
        // instant: it is aged by when it was built).
        const auto age = [](const Timed &t) { return std::max(t.atMs, t.queuedMs); };
        if (g_announced.size() >= 256u)
        {
            for (auto at = g_announced.begin(); at != g_announced.end();)
                at = age(at->second) < age(timed) - 1000.0 ? g_announced.erase(at) : std::next(at);
        }
        Timed &entry = g_announced[tag];
        entry = timed;
        entry.tag = tag;
        if (timed.loop)
            g_loopWay[tag] = LoopWay{timed.queuedMs, false};
        if (timed.atMs > g_latestMs)
            g_latestMs = timed.atMs;
    }

    void loopEnded(uint64_t tag)
    {
        bool ended = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ended = endLoopLocked(tag);
        }
        if (ended)
            wakeLoop();
    }

    void loopHanded(uint64_t tag)
    {
        bool marked = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto at = g_loopWay.find(tag);
            if (at != g_loopWay.end() && !at->second.handed)
            {
                at->second.handed = true;
                marked = true;
            }
        }
        if (marked)
            wakeLoop();
    }

    int loopOnTheirWay(double nowMs, uint64_t *lost, int *notHanded)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        int waiting = 0;
        for (auto at = g_loopWay.begin(); at != g_loopWay.end();)
        {
            if (nowMs - at->second.queuedMs > kLoopLostMs)
            {
                ++g_loopLost;
                at = g_loopWay.erase(at);
            }
            else
            {
                waiting += at->second.handed ? 0 : 1;
                ++at;
            }
        }
        if (lost)
            *lost = g_loopLost;
        if (notHanded)
            *notHanded = waiting;
        return static_cast<int>(g_loopWay.size());
    }

    void loopForget()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_loopWay.clear();
    }

    void setLoopWake(std::function<void()> wake)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_loopWake = std::move(wake);
    }

    bool take(uint64_t tag, Timed &out)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto at = g_announced.find(tag);
        if (at == g_announced.end())
            return false;
        out = at->second;
        g_announced.erase(at);
        return true;
    }

    void voidFrom(double atMs)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto &entry : g_announced)
        {
            if (entry.second.atMs >= atMs)
                entry.second.isVoid = true;
        }
        // The game's own pictures of those instants have no place any more: they are shown as soon as they are there.
        for (auto at = g_ownPlaces.begin(); at != g_ownPlaces.end();)
            at = at->second.atMs >= atMs ? g_ownPlaces.erase(at) : std::next(at);
    }

    double latestAnnouncedMs()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_latestMs;
    }

    void forgetAnnounced()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_announced.clear();
        g_ownPlaces.clear();
        g_latestMs = 0.0;
    }

    void announceOwn(uint64_t field, double atMs)
    {
        announceOwnPlace(field, atMs, true);
    }

    void announceOwnPlace(uint64_t field, double atMs, bool onGrid)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_ownPlaces.size() >= 64u) // fields whose pictures never came (a load, a pause): the oldest go
            g_ownPlaces.erase(g_ownPlaces.begin());
        g_ownPlaces[field] = OwnPlace{atMs, onGrid};
    }

    bool ownStandsIn(double ownMomentMs, double momentOnScreenMs)
    {
        return ownMomentMs > momentOnScreenMs + 0.01;
    }

    double loopDue(const Grid &grid, const LoopLast &last, double stepMs, double readyMs, double &slotMs)
    {
        const double step = stepMs > 0.0 ? stepMs : 0.0;
        const double slot = last.have ? std::max(last.slotMs + step, readyMs) : readyMs;
        slotMs = slot;
        constexpr double kOn = 1e-6; // a slot or instant exactly on a refresh is that refresh
        if (!grid.follows && grid.periodMs > 0.0)
        {
            int64_t refresh = refreshAtOrAfter(grid, slot - kOn);
            if (last.have)
                refresh = std::max(refresh, refreshAtOrAfter(grid, last.atMs - kOn) + 1);
            return instantOf(grid, refresh);
        }
        double at = slot;
        if (last.have && grid.periodMs > 0.0)
            at = std::max(at, last.atMs + grid.periodMs);
        return at;
    }

    bool ownShownInLoop(bool hidden, double ownMomentMs, double momentOnScreenMs)
    {
        return !hidden && ownStandsIn(ownMomentMs, momentOnScreenMs);
    }

    namespace
    {
        std::atomic<double> g_loopStep{0.0};
    }
    void setLoopStep(double stepMs) { g_loopStep.store(stepMs > 0.0 ? stepMs : 0.0, std::memory_order_relaxed); }
    double loopStep() { return g_loopStep.load(std::memory_order_relaxed); }
    namespace
    {
        std::atomic<bool> g_loopUnlocked{false};
    }
    void setLoopUnlocked(bool unlocked) { g_loopUnlocked.store(unlocked, std::memory_order_relaxed); }
    bool loopUnlocked() { return g_loopUnlocked.load(std::memory_order_relaxed); }

    LoopTurn loopTurn(const Grid &grid, const LoopLast &last, double stepMs, bool unlocked, double pictureReadyMs,
                      double nowMs, double turnMs, double leadMs)
    {
        Grid g = grid;
        if (unlocked && g.follows)
            g.periodMs = 0.0; // no top rate holds UNLOCKED back on a display that follows the window
        LoopTurn turn;
        turn.aimedMs = loopDue(g, last, stepMs, pictureReadyMs + turnMs, turn.slotMs);
        if (nowMs > turn.aimedMs) // the window itself came after that instant: the next one it can make
            turn.aimedMs = loopDue(g, last, stepMs, nowMs + turnMs, turn.slotMs);
        if (turn.aimedMs - leadMs <= nowMs)
            turn.present = true;
        else
            turn.wakeMs = turn.aimedMs - leadMs;
        return turn;
    }

    bool takeOwnPlace(uint64_t field, double &atMs)
    {
        bool onGrid = true;
        return takeOwnPlace(field, atMs, onGrid);
    }

    bool takeOwnPlace(uint64_t field, double &atMs, bool &onGrid)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto at = g_ownPlaces.find(field);
        const bool have = at != g_ownPlaces.end();
        if (have)
        {
            atMs = at->second.atMs;
            onGrid = at->second.onGrid;
        }
        g_ownPlaces.erase(g_ownPlaces.begin(), g_ownPlaces.upper_bound(field)); // this one and the fields before it
        return have;
    }

    // Issue 049, amendments v3.14 and v3.15 (see the header).
    namespace
    {
        // The middle one of the last times (2026-11-16; until then a smoothed mean, which a second of slow presents
        // at 4X took to 33 ms where the usual time was 3).
        constexpr size_t kOwnReadies = 15u;
        std::deque<double> g_ownReadies;
        double g_ownEarliestMs = 0.0;
        uint64_t g_ownLate = 0u, g_ownInTime = 0u;
        std::vector<double> g_cardOwn, g_cardPictures; // amendment v3.16: the card's times not taken yet
    }

    void noteOwnReady(double ms)
    {
        if (!(ms >= 0.0) || ms > 100.0)
            return; // not a field's own picture at its time (a pause, a load)
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ownReadies.push_back(ms);
        while (g_ownReadies.size() > kOwnReadies)
            g_ownReadies.pop_front();
        std::vector<double> sorted(g_ownReadies.begin(), g_ownReadies.end());
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2u), sorted.end());
        g_ownEarliestMs = sorted[sorted.size() / 2u];
    }

    double ownEarliestMs()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_ownEarliestMs;
    }

    void noteOwnShown(double lateMs, double fieldMs)
    {
        if (!(fieldMs > 0.0) || !(lateMs < 100.0) || !(lateMs > -100.0))
            return; // not judged, or not a picture at its time (a pause, a load)
        std::lock_guard<std::mutex> lock(g_mutex);
        if (lateMs > fieldMs / 4.0)
            ++g_ownLate;
        else
            ++g_ownInTime;
    }

    uint64_t ownInTimeCount()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_ownInTime;
    }

    void noteCardOwn(double ms)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_cardOwn.size() < 512u) // nobody takes them: stop collecting
            g_cardOwn.push_back(ms);
    }

    void noteCardPicture(double ms)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_cardPictures.size() < 512u)
            g_cardPictures.push_back(ms);
    }

    void takeCardTimes(std::vector<double> &own, std::vector<double> &pictures)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        own.insert(own.end(), g_cardOwn.begin(), g_cardOwn.end());
        pictures.insert(pictures.end(), g_cardPictures.begin(), g_cardPictures.end());
        g_cardOwn.clear();
        g_cardPictures.clear();
    }

    void noteOwnLate(uint64_t pictures)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ownLate += pictures;
    }

    uint64_t ownLateCount()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_ownLate;
    }

    double CardClock::add(double sentMs, double finishedMs)
    {
        if (m_have && finishedMs < m_last)
        {
            ++m_disordered;
            return 0.0;
        }
        const double from = m_have ? std::max(sentMs, m_last) : sentMs;
        m_have = true;
        m_last = finishedMs;
        return std::max(0.0, finishedMs - from);
    }

    void CardClock::reset()
    {
        m_have = false;
        m_last = 0.0;
        m_disordered = 0u;
    }

    void report(const Outcome &outcome)
    {
        bool ended = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_outcomes.size() < 4096u) // nobody takes them: stop collecting
                g_outcomes.push_back(outcome);
            if (outcome.timed.loop)
                ended = endLoopLocked(outcome.timed.tag);
        }
        if (ended)
            wakeLoop();
    }

    void takeOutcomes(std::vector<Outcome> &out)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        out.insert(out.end(), g_outcomes.begin(), g_outcomes.end());
        g_outcomes.clear();
    }

    bool logTimeline()
    {
        static const bool s_on = [] {
            const char *v = std::getenv("PS2X_SMOOTH_TIMELINE");
            return v && *v && *v != '0';
        }();
        return s_on;
    }

    Grid Estimator::grid() const
    {
        Grid grid;
        grid.periodMs = m_periodMs;
        // Refresh numbers of the grid are the estimator's own (0 = the first report), or the system's when it named them.
        grid.originMs = m_originMs - m_firstNumber * m_periodMs;
        return grid;
    }
}
