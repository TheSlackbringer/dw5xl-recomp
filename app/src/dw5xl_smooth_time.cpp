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

    void HeadStartMeter::add(double nowMs, uint32_t frame, double used, double spare)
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
            m_frames.push_back(Frame{nowMs, frame, need});

        // The frames in the game's order, each with its place in that row. Then from the largest need down: the
        // first need that the frames at or above it reached in kMoments separate moments (frames in a row are one
        // moment), or in kFrames frames. Frames with the same need count together.
        std::vector<std::pair<uint32_t, double>> row; // (frame, need)
        row.reserve(m_frames.size());
        for (const Frame &f : m_frames)
            row.emplace_back(f.frame, f.need);
        std::stable_sort(row.begin(), row.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        std::vector<size_t> order(row.size());
        std::iota(order.begin(), order.end(), size_t{0});
        std::stable_sort(order.begin(), order.end(), [&row](size_t a, size_t b) { return row[a].second > row[b].second; });
        std::vector<char> counted(row.size(), 0);
        m_largest = row[order.front()].second;
        m_wanted = m_largest; // nothing was reached often enough: the largest need
        int moments = 0;
        for (size_t i = 0; i < order.size(); ++i)
        {
            const size_t at = order[i];
            const bool before = at > 0u && counted[at - 1u] != 0, after = at + 1u < counted.size() && counted[at + 1u] != 0;
            moments += 1 - (before ? 1 : 0) - (after ? 1 : 0); // a new moment, one that grew, or two that became one
            counted[at] = 1;
            if (i + 1u < order.size() && row[order[i + 1u]].second == row[at].second)
                continue;
            if (moments >= kMoments || static_cast<int>(i + 1u) >= kFrames)
            {
                m_wanted = row[at].second;
                break;
            }
        }
    }

    void RateChoice::configure(bool follows, double displayPeriod, double fieldPeriod, int mostPerFrame)
    {
        const int most = mostPerFrame < 1 ? 1 : mostPerFrame;
        if (m_configured && follows == m_follows && std::fabs(displayPeriod - m_displayPeriod) < 1e-6 &&
            std::fabs(fieldPeriod - m_fieldPeriod) < 1e-6 && most == m_most)
            return;
        m_configured = true;
        m_follows = follows;
        m_displayPeriod = displayPeriod;
        m_fieldPeriod = fieldPeriod;
        m_most = most;
        if (follows)
        {
            // One to `most` pictures per frame, not faster than the display's top rate.
            int top = most;
            while (top > 1 && displayPeriod > 0.0 && fieldPeriod / static_cast<double>(top) < displayPeriod - kEps)
                --top;
            m_levels = top;
        }
        else
        {
            // Steps from the largest that still shows the game's own rate down to every refresh; no more pictures
            // per frame than `most` (rounded up: a frame's share of the refreshes is not a whole number).
            const double perFrame = displayPeriod > 0.0 ? fieldPeriod / displayPeriod : 1.0;
            int largest = static_cast<int>(std::floor(perFrame + kEps));
            if (largest < 1)
                largest = 1;
            int smallest = 1;
            while (smallest < largest && std::ceil(perFrame / static_cast<double>(smallest) - kEps) > static_cast<double>(most))
                ++smallest;
            m_levels = largest - smallest + 1;
        }
        m_level = 0;
        m_count = 0;
        m_frames.clear();
        m_notBefore.assign(static_cast<size_t>(m_levels) + 1u, 0);
        m_wait.assign(static_cast<size_t>(m_levels) + 1u, kFirstWait);
    }

    int RateChoice::step() const
    {
        if (m_follows || m_level < 0)
            return 1;
        const double perFrame = m_displayPeriod > 0.0 ? m_fieldPeriod / m_displayPeriod : 1.0;
        int largest = static_cast<int>(std::floor(perFrame + kEps));
        if (largest < 1)
            largest = 1;
        return largest - m_level;
    }

    int RateChoice::perFrame() const { return m_follows && m_level >= 0 ? m_level + 1 : 1; }

    double RateChoice::picturesPerFrame(int level) const
    {
        if (level < 0)
            return 0.0;
        if (m_follows)
            return static_cast<double>(level + 1);
        const double perFrame = m_displayPeriod > 0.0 ? m_fieldPeriod / m_displayPeriod : 1.0;
        int largest = static_cast<int>(std::floor(perFrame + kEps));
        if (largest < 1)
            largest = 1;
        return perFrame / static_cast<double>(largest - level);
    }

    int RateChoice::largestBatch(int level) const
    {
        return level < 0 ? 0 : static_cast<int>(std::ceil(picturesPerFrame(level) - kEps));
    }

    void RateChoice::changed()
    {
        m_frames.clear();
        m_settle = kSettle;
        m_leastRoom = 1e18;
        m_leastSpare = 1e18;
    }

    void RateChoice::frame(const Frame &frame)
    {
        if (!m_configured)
            return;
        ++m_count;
        if (m_level < 0)
        {
            // Off: the fewest pictures are tried again when their wait is over.
            if (m_count >= m_notBefore[0])
            {
                m_level = 0;
                changed();
            }
            return;
        }
        if (m_settle > 0)
        {
            --m_settle;
            return;
        }
        m_frames.push_back(frame);
        while (m_frames.size() > static_cast<size_t>(kWindow))
            m_frames.pop_front();

        m_leastRoom = std::min(m_leastRoom, frame.room);
        m_leastSpare = std::min(m_leastSpare, frame.spare);

        // Down: the game was held up, or pictures were cut off (v3.8), repeatedly in the last frames.
        int heldUp = 0, moments = 0;
        bool before = false;
        for (const Frame &f : m_frames)
        {
            const bool trouble = f.heldUp || f.cutOff;
            heldUp += trouble ? 1 : 0;
            moments += trouble && !before ? 1 : 0;
            before = trouble;
        }
        if (moments >= kHeldUpMoments || heldUp >= kHeldUpFrames)
        {
            const size_t failed = static_cast<size_t>(m_level);
            m_notBefore[failed] = m_count + m_wait[failed];
            m_wait[failed] = m_wait[failed] * 2 > kLongestWait ? kLongestWait : m_wait[failed] * 2;
            --m_level; // below the fewest: off
            changed();
            return;
        }

        // Up: a full window without any of that, the next level's wait over, and room before the field's start
        // in the tightest frame since this level began for the pictures the next level adds to a frame's largest batch.
        if (m_level + 1 >= m_levels || m_frames.size() < static_cast<size_t>(kWindow) || heldUp != 0 ||
            m_count < m_notBefore[static_cast<size_t>(m_level) + 1u])
            return;
        const int more = largestBatch(m_level + 1) - largestBatch(m_level);
        if (more > 0)
        {
            std::vector<double> costs;
            for (const Frame &f : m_frames)
            {
                if (f.cost > 0.0)
                    costs.push_back(f.cost);
            }
            if (costs.empty())
                return; // what a picture costs is not known yet
            std::nth_element(costs.begin(), costs.begin() + static_cast<std::ptrdiff_t>(costs.size() / 2u), costs.end());
            if (m_leastRoom - static_cast<double>(more) * costs[costs.size() / 2u] < 0.0)
                return;
        }
        ++m_level;
        changed();
    }

    void FrameBudget::configure(bool follows, double displayPeriod, double fieldPeriod, int most)
    {
        most = most < 1 ? 1 : most;
        if (m_configured && follows == m_follows && std::fabs(displayPeriod - m_displayPeriod) < 1e-6 &&
            std::fabs(fieldPeriod - m_fieldPeriod) < 1e-6 && most == m_most)
            return;
        // Another display or another limit of the caller's: what a picture costs is still true; what trouble
        // taught is not.
        m_configured = true;
        m_follows = follows;
        m_displayPeriod = displayPeriod;
        m_fieldPeriod = fieldPeriod;
        m_most = most;
        m_limit = -1;
        m_factor = 1.0;
        m_raised = false;
        m_rooms.clear();
        m_sinceMeasure = 0;
        m_pictures = 0;
        m_step = 1;
        m_measuring = false;
    }

    void FrameBudget::cost(double ms)
    {
        if (!(ms > 0.0))
            return;
        m_mean = m_mean > 0.0 ? m_mean + (ms - m_mean) * 0.1 : ms;
        m_high = std::max(m_high, ms);
    }

    void FrameBudget::ready(double firstMs, double eachMs)
    {
        m_readyFirst = std::max(m_readyFirst, firstMs);
        if (eachMs >= 0.0)
            m_readyEach = std::max(m_readyEach, eachMs);
    }

    int FrameBudget::largestStep() const
    {
        const double perFrame = m_displayPeriod > 0.0 ? m_fieldPeriod / m_displayPeriod : 1.0;
        return std::max(1, static_cast<int>(std::floor(perFrame + kEps)));
    }

    // Fixed rate: the largest batch of pictures a frame gets at a step (a frame's share of the refreshes is not a
    // whole number).
    int FrameBudget::batch(int step) const
    {
        const double perFrame = m_displayPeriod > 0.0 ? m_fieldPeriod / m_displayPeriod : 1.0;
        return static_cast<int>(std::ceil(perFrame / static_cast<double>(step) - kEps));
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
        return std::min(m_most, batch(1)); // every refresh
    }

    int FrameBudget::mostPictures() const { return m_configured ? byDisplay() : 0; }

    // Whether each of a frame's pictures can be handed to the window before its instant, by the longest times
    // lately. Following display: `pictures` evenly between two of the game's own. Fixed rate: every step-th refresh,
    // the first taken at the start of the frame's stretch (it is there or later).
    bool FrameBudget::inTime(int pictures, int step, double untilLine) const
    {
        if (m_readyFirst < 0.0)
            return true; // not known yet
        for (int i = 1; i <= pictures; ++i)
        {
            const double readyAt = m_readyFirst + static_cast<double>(i - 1) * m_readyEach;
            const double due = m_follows ? untilLine + m_fieldPeriod * static_cast<double>(i) / static_cast<double>(pictures + 1)
                                         : untilLine + static_cast<double>(i - 1) * static_cast<double>(step) * m_displayPeriod;
            if (readyAt > due + kEps)
                return false;
        }
        return true;
    }

    int FrameBudget::frame(const Before &before, double untilLine)
    {
        m_measuring = false;
        m_step = 1;
        if (!m_configured)
        {
            m_pictures = 0;
            return 0;
        }
        m_high = std::max(m_mean, m_high * kDecay);
        if (m_readyFirst >= 0.0)
        {
            m_readyFirst *= kDecay;
            m_readyEach *= kDecay;
        }

        // Another scene: what trouble taught no longer holds.
        if (m_limit >= 0 && m_mean > 0.0 && m_meanAtLimit > 0.0 &&
            (m_mean < m_meanAtLimit * kChanged || m_mean > m_meanAtLimit / kChanged))
        {
            m_limit = -1;
            m_factor = 1.0;
            m_raised = false;
            m_rooms.clear();
        }

        // What the display's rate and the device allow without any limit from trouble.
        int pictures = byDisplay();
        if (m_high > 0.0)
            pictures = std::min(pictures, static_cast<int>(std::floor(kShare * m_fieldPeriod / m_high + kEps)));

        const bool trouble = (before.heldUp || before.cutOff) && before.started > 0;
        if (trouble)
        {
            // One fewer than the frame started, from this frame on. A raise that made it: twice the room next time.
            if (m_raised)
                m_factor = std::min(m_factor * 2.0, kMostRoom);
            m_limit = before.started - 1;
            m_meanAtLimit = m_mean;
            m_raised = false;
            m_rooms.clear();
        }
        else if (m_limit >= 0 && before.started == std::max(m_limit, 1))
        {
            // A frame at the limit without trouble: evidence. (At no pictures at all: the measuring picture's frame.)
            m_rooms.push_back(before.room);
            while (m_rooms.size() > static_cast<size_t>(kEvidence))
                m_rooms.pop_front();
            const bool enough = m_limit == 0 || m_rooms.size() >= static_cast<size_t>(kEvidence);
            if (enough && m_raised)
            {
                m_raised = false; // the raise held
                m_factor = 1.0;
            }
            if (enough && !m_raised && m_limit < pictures && m_high > 0.0 &&
                *std::min_element(m_rooms.begin(), m_rooms.end()) >= m_factor * m_high)
            {
                ++m_limit;
                m_meanAtLimit = m_mean;
                m_raised = true;
                m_rooms.clear();
            }
        }
        if (m_limit >= 0 && m_limit >= pictures && !m_raised)
        {
            m_limit = -1; // the limit is no limit any more (a raise first has to hold its frames)
            m_rooms.clear();
        }
        if (m_limit >= 0)
            pictures = std::min(pictures, m_limit);

        // The time line's terms, and each picture in time for its instant.
        if (m_follows)
        {
            while (pictures > 0 && !inTime(pictures, 1, untilLine))
                --pictures;
        }
        else
        {
            int step = 1;
            const int largest = largestStep();
            while (step <= largest && (batch(step) > pictures || !inTime(batch(step), step, untilLine)))
                ++step;
            pictures = step <= largest ? batch(step) : 0;
            m_step = step <= largest ? step : largest;
        }

        if (pictures > 0)
        {
            m_sinceMeasure = 0;
        }
        else if (byDisplay() > 0)
        {
            // None fits, so nothing would be measured: one measuring picture every kEvidence-th frame, unless the
            // game was held up in the frame before.
            if (++m_sinceMeasure >= kEvidence && !before.heldUp)
            {
                m_sinceMeasure = 0;
                m_measuring = true;
                pictures = 1;
                m_step = largestStep();
            }
        }
        m_pictures = pictures;
        return pictures;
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
