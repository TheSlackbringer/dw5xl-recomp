// Issue 049 Part 2: the in-between pictures' timing (see dw5xl_smooth_time.h).
#include "dw5xl_smooth_time.h"

#include <algorithm>
#include <cmath>

namespace dw5xl::smooth
{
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

    bool fieldClockBroke(uint64_t beforeField, double beforeStart, uint64_t field, double start, double fieldMs)
    {
        if (!(fieldMs > 0.0))
            return false;
        if (field <= beforeField)
            return true;
        const double expected = static_cast<double>(field - beforeField) * fieldMs;
        return std::fabs((start - beforeStart) - expected) > fieldMs / 2.0;
    }

    double loopT(double nowMs, double frameEndMs, double fieldMs)
    {
        if (!(fieldMs > 0.0))
            return 1.0;
        return std::clamp((nowMs - frameEndMs) / fieldMs, 0.0, 1.0);
    }

    bool loopRoom(int onTheirWay, int notHanded, bool number, int inTheMaking)
    {
        if (onTheirWay >= kLoopOnTheirWay)
            return false;
        return number ? notHanded == 0 : inTheMaking == 0;
    }

    std::shared_ptr<std::atomic<int>> InTheMaking::of(uint64_t frame)
    {
        if (!m_count || frame != m_frame)
        {
            m_frame = frame;
            m_count = std::make_shared<std::atomic<int>>(0);
        }
        return m_count;
    }

    bool loopFits(double nowMs, double turnEndMs, double expectedMs, bool first)
    {
        if (!(expectedMs >= 0.0))
            return false; // no time known: nothing is started (v3.23, M4)
        return nowMs + (first ? 2.0 : 1.0) * expectedMs <= turnEndMs;
    }

    double loopExpected(double picturesMs, double deviceMs)
    {
        if (picturesMs > 0.0)
            return picturesMs;
        return deviceMs >= 0.0 ? deviceMs : kNoTime;
    }

    double GameDeviceTimes::atFrameEnd(uint64_t frame, uint64_t busyNs)
    {
        const bool follows = m_have && frame == m_frame + 1u && busyNs >= m_busyNs;
        const double ms = follows ? static_cast<double>(busyNs - m_busyNs) / 1e6 : kNoTime;
        m_have = true;
        m_frame = frame;
        m_busyNs = busyNs;
        return ms;
    }

    Start loopStart(double nowMs, double turnEndMs, double picturesMs, bool deviceRead, double deviceMs, bool first)
    {
        if (!(picturesMs > 0.0) && !deviceRead)
            return Start::Wait;
        return loopFits(nowMs, turnEndMs, loopExpected(picturesMs, deviceMs), first) ? Start::Yes : Start::No;
    }

    void PictureTimes::add(uint64_t frame, double ms)
    {
        if (frame > m_frame)
        {
            // A newer frame: the newest becomes the one before (if it is), older ones are forgotten.
            const bool next = frame == m_frame + 1u;
            m_sum[1] = next ? m_sum[0] : 0.0;
            m_count[1] = next ? m_count[0] : 0;
            m_sum[0] = 0.0;
            m_count[0] = 0;
            m_frame = frame;
        }
        const uint64_t back = m_frame - frame;
        if (back > 1u)
            return; // older than the frame before: forgotten
        m_sum[back] += ms;
        ++m_count[back];
    }

    double PictureTimes::expected(uint64_t frame) const
    {
        double sum = 0.0;
        int count = 0;
        // The pictures of `frame` and of the frame before it, of what is kept (frames m_frame and m_frame - 1).
        for (int i = 0; i < 2; ++i)
        {
            const uint64_t kept = m_frame - static_cast<uint64_t>(i);
            if (m_frame >= static_cast<uint64_t>(i) && (kept == frame || kept + 1u == frame))
            {
                sum += m_sum[i];
                count += m_count[i];
            }
        }
        return count > 0 ? sum / count : 0.0;
    }

    uint64_t FramesWithout::newPair(uint64_t frame, uint64_t field, uint64_t olderField)
    {
        (void)field; // v3.24: the pair decides its older frame's own picture
        const uint64_t tell = m_have && m_started == 0 && !m_told ? m_field : 0u;
        m_have = true;
        m_told = false;
        m_frame = frame;
        m_field = olderField;
        m_started = 0;
        return tell;
    }

    uint64_t FramesWithout::started()
    {
        if (m_told)
            return 0u;
        return m_started++ == 0 ? m_field : 0u;
    }

    uint64_t FramesWithout::noRoom()
    {
        if (!m_have || m_started > 0 || m_told)
            return 0u;
        m_told = true;
        return m_field;
    }

    // ---- Amendment v3.25 (approved 2026-11-22) ----
    unsigned keepFrames(bool unlocked) { return unlocked ? 2u : 1u; }

    PagesByTurns::Pages PagesByTurns::atFrameEnd(uint64_t frame, const Pages &gameWritten, const Pages &memoryWritten)
    {
        const unsigned memory = pictureMemoryFor(frame);
        const bool next = m_have && frame == m_lastFrame + 1u;
        const bool twoBefore = frame >= 2u && m_copied[memory] == frame - 2u;
        Pages out;
        if (next && twoBefore)
            out = m_lastGame | gameWritten | memoryWritten;
        else
            out.set();
        m_have = true;
        m_lastFrame = frame;
        m_lastGame = gameWritten;
        m_copied[memory] = frame;
        return out;
    }

    void MakingAcrossPairs::started(uint64_t frame)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_byFrame[frame];
        // Frames long given up are forgotten (their ends may never come).
        while (!m_byFrame.empty() && m_byFrame.begin()->first + 8u < frame)
            m_byFrame.erase(m_byFrame.begin());
    }

    void MakingAcrossPairs::ended(uint64_t frame)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_byFrame.find(frame);
        if (it == m_byFrame.end())
            return;
        if (--it->second <= 0)
            m_byFrame.erase(it);
    }

    unsigned MakingAcrossPairs::count(uint64_t newestFrame, unsigned keep) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        unsigned n = 0;
        for (const auto &[frame, making] : m_byFrame)
            if (frame + keep > newestFrame && making > 0)
                n += static_cast<unsigned>(making);
        return n;
    }

    bool loopStartUnlocked(int makers, int inTheMaking, int onTheirWay, double sinceLastStartMs, double expectedMs)
    {
        if (onTheirWay >= loopOnTheirWayUnlocked(makers) || inTheMaking >= makers)
            return false;
        if (makers <= 1 || expectedMs <= 0.0)
            return inTheMaking == 0;
        return sinceLastStartMs < 0.0 || sinceLastStartMs >= expectedMs / makers;
    }

    int loopMakers(bool unlocked, unsigned readyDevices)
    {
        if (!unlocked || readyDevices < 1u)
            return 1;
        return static_cast<int>(readyDevices);
    }

    double loopSpacedFromMs(int makers, double lastStartMs, double expectedMs)
    {
        if (makers <= 1 || lastStartMs < 0.0 || expectedMs <= 0.0)
            return -1.0;
        return lastStartMs + expectedMs / makers;
    }
}
