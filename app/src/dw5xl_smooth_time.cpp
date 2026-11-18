// Issue 049 Part 2, amendment v3.5: the time line of the in-between pictures (see dw5xl_smooth_time.h).
#include "dw5xl_smooth_time.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace dw5xl::smooth
{
    namespace
    {
        constexpr double kEps = 1e-6; // ms: two instants closer than this are the same instant
    }

    void TimeLine::reset()
    {
        m_have = false;
        m_length = 0.0;
        m_haveEnd = false;
        m_haveHead = false;
        m_haveRefresh = false;
    }

    FinishedFrames::Coming FinishedFrames::finished(uint32_t list, uint64_t hash, uint64_t lastField, double lastStart,
                                                    double period)
    {
        if (m_waiting && m_list == list)
        {
            Coming again = m_coming;
            again.again = true;
            return again;
        }
        // A frame that was finished and never sent as a new frame keeps its number; this one gets the next.
        m_waiting = true;
        m_list = list;
        m_hash = hash;
        m_coming.number = ++m_count;
        m_coming.field = lastField + 1u;
        m_coming.instant = lastStart + period;
        m_coming.again = false;
        return m_coming;
    }

    FinishedFrames::Sent FinishedFrames::sent(uint32_t list, uint64_t hash, uint64_t field)
    {
        Sent sent;
        if (m_waiting && m_list == list)
        {
            sent.number = m_coming.number;
            sent.finished = true;
            sent.sameField = m_coming.field == field;
            sent.sameList = hash == 0u || m_hash == 0u || hash == m_hash;
            sent.instant = m_coming.instant;
        }
        else
        {
            sent.number = ++m_count; // a frame that did not come through the frame end
        }
        m_waiting = false;
        return sent;
    }

    bool HeadStartMeter::rule(const std::vector<std::pair<uint32_t, double>> &row, double &wanted, double &largest)
    {
        if (row.empty())
            return false;
        // From the largest need down: the first need that the frames at or above it reached in kMoments separate
        // moments (frames in a row, by their numbers, are one moment), or in kFrames frames. Frames with the same
        // need count together.
        std::vector<size_t> order(row.size());
        std::iota(order.begin(), order.end(), size_t{0});
        std::stable_sort(order.begin(), order.end(), [&row](size_t a, size_t b) { return row[a].second > row[b].second; });
        std::vector<char> counted(row.size(), 0);
        largest = row[order.front()].second;
        wanted = largest; // nothing was reached often enough: the largest need
        int moments = 0;
        for (size_t i = 0; i < order.size(); ++i)
        {
            const size_t at = order[i];
            const bool before = at > 0u && counted[at - 1u] != 0 && row[at - 1u].first + 1u == row[at].first;
            const bool after = at + 1u < counted.size() && counted[at + 1u] != 0 && row[at].first + 1u == row[at + 1u].first;
            moments += 1 - (before ? 1 : 0) - (after ? 1 : 0); // a new moment, one that grew, or two that became one
            counted[at] = 1;
            if (i + 1u < order.size() && row[order[i + 1u]].second == row[at].second)
                continue;
            if (moments >= kMoments || static_cast<int>(i + 1u) >= kFrames)
            {
                wanted = row[at].second;
                break;
            }
        }
        return true;
    }

    bool HeadStartMeter::wantedAt(int count, double &out) const
    {
        std::vector<std::pair<uint32_t, double>> row; // (frame, need) of the frames decided at `count` or fewer
        row.reserve(m_frames.size());
        for (const Frame &f : m_frames)
        {
            if (f.count <= count)
                row.emplace_back(f.frame, f.need);
        }
        std::stable_sort(row.begin(), row.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        double largest = 0.0;
        return rule(row, out, largest);
    }

    void HeadStartMeter::add(double nowMs, uint32_t frame, double used, double spare, int count)
    {
        const double need = used - spare;
        if (!m_any)
        {
            m_any = true;
            m_firstMs = nowMs;
        }
        m_lastMs = nowMs;
        while (!m_frames.empty() && m_frames.front().ms < nowMs - kWindowMs)
            m_frames.pop_front();
        // The frame's entry: a frame's pictures are reported close together, so it is among the newest.
        const auto entry = std::find_if(m_frames.rbegin(), m_frames.rend(), [frame](const Frame &f) { return f.frame == frame; });
        if (entry != m_frames.rend())
            entry->need = std::max(entry->need, need);
        else
            m_frames.push_back(Frame{nowMs, frame, need, count});

        std::vector<std::pair<uint32_t, double>> row; // (frame, need), in the game's order
        row.reserve(m_frames.size());
        for (const Frame &f : m_frames)
            row.emplace_back(f.frame, f.need);
        std::stable_sort(row.begin(), row.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        rule(row, m_wanted, m_largest);
    }

    double headStartFor(bool follows, double wanted, double earliest, double field, double period)
    {
        const double asked = follows ? std::max(wanted, earliest) : wanted;
        if (!(field > 0.0))
            return asked;
        return std::min(asked, follows ? field : field - std::clamp(period, 0.0, field));
    }

    void FrameBudget::configure(bool follows, double displayPeriod, double fieldPeriod, int most)
    {
        most = most < 1 ? 1 : most;
        // The same display while its times move by less than half a hundredth: a real fixed-rate display's refresh
        // time is measured from the driver's reports and moves in its fourth decimal all the time (the display's
        // clock allows for the same, RealDisplay::refresh). Found on the real display on 2026-11-16: taken for
        // another display each time, the count was decided afresh about 215 times in 27 seconds, and the
        // in-between pictures stayed off. (A test display's refresh time never moves.)
        const auto same = [](double now, double before) { return std::fabs(now - before) <= 0.005 * std::fabs(before) + 1e-9; };
        if (m_configured && follows == m_follows && same(displayPeriod, m_displayPeriod) && same(fieldPeriod, m_fieldPeriod) &&
            most == m_most)
        {
            m_displayPeriod = displayPeriod;
            m_fieldPeriod = fieldPeriod;
            return;
        }
        // Another display or another limit of the caller's: what a picture costs is still true.
        m_configured = true;
        m_follows = follows;
        m_displayPeriod = displayPeriod;
        m_fieldPeriod = fieldPeriod;
        m_most = most;
    }

    const char *FrameBudget::name(Why why)
    {
        switch (why)
        {
        case Why::Display: return "display";
        case Why::Device: return "device";
        case Why::Card: return "card";
        case Why::HeldUp: return "game-held-up";
        case Why::OwnLate: return "own-picture-late";
        default: return "none";
        }
    }

    void FrameBudget::Recent::add(double ms)
    {
        if (frames.empty())
            frames.emplace_back(0.0, 0);
        frames.back().first += ms;
        ++frames.back().second;
    }

    double FrameBudget::Recent::close()
    {
        double sum = 0.0;
        int n = 0;
        for (const auto &frame : frames)
        {
            sum += frame.first;
            n += frame.second;
        }
        if (n > 0)
            last = sum / static_cast<double>(n);
        frames.emplace_back(0.0, 0);
        while (frames.size() > static_cast<size_t>(kFrames))
            frames.pop_front();
        return last;
    }

    void FrameBudget::cost(double ms)
    {
        if (ms > 0.0)
            m_deviceTimes.add(ms);
    }

    void FrameBudget::cardOwn(double ms)
    {
        if (ms >= 0.0)
            m_ownTimes.add(ms);
    }

    void FrameBudget::cardPicture(double ms)
    {
        if (ms > 0.0)
            m_pictureTimes.add(ms);
    }

    void FrameBudget::trouble(Why why)
    {
        if (!m_reduce || why == Why::HeldUp)
            m_reduceWhy = why; // the game held up is the one told when both came
        m_reduce = true;
    }

    int FrameBudget::largestStep() const
    {
        const double perFrame = m_displayPeriod > 0.0 ? m_fieldPeriod / m_displayPeriod : 1.0;
        return std::max(1, static_cast<int>(std::floor(perFrame + kEps)));
    }

    // The most pictures a frame the display's rate asks of the device.
    int FrameBudget::byDisplay() const
    {
        if (m_follows)
        {
            // In-between pictures beside the game's own: k of them put k + 1 pictures into a game frame.
            int top = m_most;
            while (top > 0 && m_displayPeriod > 0.0 && m_fieldPeriod / static_cast<double>(top + 1) < m_displayPeriod - kEps)
                --top;
            return top;
        }
        // Every refresh: a frame's stretch holds at most this many (its share of the refreshes is not a whole number).
        const double perFrame = m_displayPeriod > 0.0 ? m_fieldPeriod / m_displayPeriod : 1.0;
        return std::min(m_most, static_cast<int>(std::ceil(perFrame - kEps)));
    }

    int FrameBudget::mostPictures() const { return m_configured ? byDisplay() : 0; }

    int FrameBudget::decide()
    {
        const bool reduce = m_reduce;
        m_reduce = false;
        m_device = m_deviceTimes.close();
        m_own = m_ownTimes.close();
        m_picture = m_pictureTimes.close();
        m_decided = true;
        if (!m_configured)
        {
            m_pictures = 0;
            m_why = Why::None;
            return 0;
        }
        const double share = kShare * m_fieldPeriod;
        int pictures = byDisplay();
        Why why = Why::Display;
        if (m_device > 0.0)
        {
            const int fit = static_cast<int>(std::floor(share / m_device + kEps));
            if (fit < pictures)
            {
                pictures = fit;
                why = Why::Device;
            }
        }
        if (m_picture > 0.0)
        {
            const int fit = std::max(0, static_cast<int>(std::floor((share - m_own) / m_picture + kEps)));
            if (fit < pictures)
            {
                pictures = fit;
                why = Why::Card;
            }
        }
        if (reduce && pictures > 0)
        {
            --pictures;
            why = m_reduceWhy;
        }
        m_pictures = std::max(0, pictures);
        m_why = why;
        return m_pictures;
    }

    int stepFor(const TimeLine &line, uint32_t number, double instant, double field, const Display &display, int pictures,
                int largest, int smallest)
    {
        smallest = std::max(1, smallest);
        largest = std::max(smallest, largest);
        std::vector<Picture> out;
        for (int step = smallest; step < largest; ++step)
        {
            TimeLine copy = line;
            copy.setStep(step);
            out.clear();
            copy.frame(number, instant, field, display, out);
            if (static_cast<int>(out.size()) <= pictures)
                return step;
        }
        return largest;
    }

    TimeLine::OwnPlace TimeLine::ownPlace(const Display &display) const
    {
        OwnPlace own;
        if (!haveStretch())
            return own;
        own.have = true;
        own.atMs = m_end;
        if (display.follows || !(display.period > 0.0))
        {
            own.onGrid = true; // the count's pictures lie evenly between two own pictures
            return own;
        }
        // On the grid when the stretch's last picture is the game's own (t = 1, on one of the step's places). Off it
        // (v3.19 corrected, G): its place stays the stretch's end; the window shows it only where no in-between picture
        // came (display_clock::ownTurn).
        const auto instantOf = [&](int64_t refresh) { return display.origin + static_cast<double>(refresh) * display.period; };
        own.onGrid = m_haveRefresh && std::fabs(instantOf(m_lastRefresh) - m_end) < kEps;
        return own;
    }

    bool fieldClockBroke(uint64_t beforeField, double beforeStart, uint64_t field, double start, double fieldMs)
    {
        if (!(fieldMs > 0.0))
            return false;
        if (field <= beforeField)
            return true;
        const double expected = static_cast<double>(field - beforeField) * fieldMs;
        return std::fabs((start - beforeStart) - expected) > fieldMs / 2.0;
    }

    double TimeLine::frame(uint32_t number, double instant, double field, const Display &display, std::vector<Picture> &out)
    {
        if (!m_have || number != m_number + 1u || !(instant > m_instant) || !(field > 0.0))
        {
            // The first frame, or a break in the frames (another scene in between): the line starts again with it.
            reset();
            m_have = true;
            m_number = number;
            m_instant = instant;
            return -1.0;
        }
        const double length = instant - m_instant;

        // The head start moves towards the wanted one, slowly.
        if (!m_haveHead)
        {
            m_headStart = m_wanted;
            m_haveHead = true;
        }
        else
        {
            const double most = kHeadStartRate * length;
            m_headStart += std::clamp(m_wanted - m_headStart, -most, most);
        }

        // How long this stretch is on screen: one field; when the last two frames were both longer, their length
        // (the game runs steadily below its rate, and the next frame is expected as late as these came).
        const long fields = std::max(1L, std::lround(length / field));
        const long before = m_length > 0.0 ? std::max(1L, std::lround(m_length / field)) : 1L;
        const double shown = static_cast<double>(fields >= 2 && before >= 2 ? std::min(fields, before) : 1L) * field;

        double start = instant + m_headStart;
        const double end = start + shown;
        double voidFrom = -1.0;
        if (m_haveEnd)
        {
            if (std::fabs(m_end - start) < field / 4.0)
                start = m_end; // on schedule: one unbroken line (the head start's small moves are taken up here)
            else if (m_end > start)
                voidFrom = start; // the frame came sooner than the line expected: the line moves on to it
            // else: the game missed fields; nothing is made for the gap and the last picture stays
        }
        const double span = end - start;

        if (span > kEps)
        {
            if (!display.follows && display.period > 0.0)
            {
                const double period = display.period;
                const auto instantOf = [&](int64_t refresh) { return display.origin + static_cast<double>(refresh) * period; };
                int64_t refresh;
                if (m_haveRefresh && m_lastStep == m_step)
                {
                    // Keep the same refreshes of the step across stretches and gaps.
                    const double stride = period * static_cast<double>(m_step);
                    const auto steps = static_cast<int64_t>(std::floor((start + kEps - instantOf(m_lastRefresh)) / stride)) + 1;
                    refresh = m_lastRefresh + steps * m_step;
                }
                else
                {
                    refresh = static_cast<int64_t>(std::floor((start + kEps - display.origin) / period)) + 1;
                }
                for (; instantOf(refresh) <= end + kEps; refresh += m_step)
                {
                    Picture p;
                    p.at = instantOf(refresh);
                    p.refresh = refresh;
                    p.frame = number;
                    p.t = std::clamp((p.at - start) / span, 0.0, 1.0);
                    p.own = p.t >= 1.0 - 1e-9;
                    if (p.own)
                        p.t = 1.0;
                    out.push_back(p);
                    m_haveRefresh = true;
                    m_lastRefresh = refresh;
                }
                m_lastStep = m_step;
            }
            else
            {
                // An even cadence of our own between two of the game's own pictures, which the window shows itself
                // (amendment v3.14): `count` in-between pictures make count + 1 pictures a game frame; not faster
                // than the display's top rate.
                int count = m_perFrame;
                while (count > 0 && display.period > 0.0 && span / static_cast<double>(count + 1) < display.period - kEps)
                    --count;
                for (int i = 1; i <= count; ++i)
                {
                    Picture p;
                    p.t = static_cast<double>(i) / static_cast<double>(count + 1);
                    p.at = start + span * p.t;
                    p.frame = number;
                    out.push_back(p);
                }
                m_haveRefresh = false;
            }
        }

        m_start = start;
        m_end = end;
        m_haveEnd = true;
        m_length = length;
        m_number = number;
        m_instant = instant;
        return voidFrom;
    }
}
