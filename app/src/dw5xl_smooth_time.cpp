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
        if (m_configured && follows == m_follows && std::fabs(displayPeriod - m_displayPeriod) < 1e-6 &&
            std::fabs(fieldPeriod - m_fieldPeriod) < 1e-6 && most == m_most)
            return;
        // Another display or another limit of the caller's: what a picture costs is still true; the count is
        // decided afresh.
        m_configured = true;
        m_follows = follows;
        m_displayPeriod = displayPeriod;
        m_fieldPeriod = fieldPeriod;
        m_most = most;
        m_count = -1;
        m_why = Why::None;
        m_factors.assign(static_cast<size_t>(most) + 2u, 1.0);
        m_growth.assign(static_cast<size_t>(most) + 2u, Growth{});
        m_growthFor = -1;
        m_raised = false;
        m_sceneAtLesson = 0.0;
        m_settling = false;
        m_heldUp = false;
        changed();
        m_sinceMeasure = 0;
        m_pictures = 0;
        m_step = 1;
        m_measuring = false;
    }

    const char *FrameBudget::name(Why why)
    {
        switch (why)
        {
        case Why::First: return "first";
        case Why::HeldUp: return "game-held-up";
        case Why::OwnLate: return "own-picture-late";
        case Why::Lost: return "pictures-lost";
        case Why::Cost: return "cost";
        case Why::Evidence: return "evidence";
        case Why::Card: return "card";
        default: return "none";
        }
    }

    void FrameBudget::changed()
    {
        ++m_turn;
        m_recent.clear();
        m_lost = 0;
        m_evidence.clear();
    }

    void FrameBudget::cost(double ms)
    {
        if (!(ms > 0.0))
            return;
        m_mean = m_mean > 0.0 ? m_mean + (ms - m_mean) * 0.1 : ms;
        m_high = std::max(m_high, ms);
        m_costs.push_back(ms);
        m_costSum += ms;
        while (m_costs.size() > static_cast<size_t>(kSceneCosts))
        {
            m_costSum -= m_costs.front();
            m_costs.pop_front();
        }
        m_scene = m_costSum / static_cast<double>(m_costs.size());
    }

    // The card's times: smoothed, and the highest the smoothed value was lately (one slow picture is not the scene).
    void FrameBudget::cardOwn(double ms)
    {
        if (!(ms >= 0.0))
            return;
        m_cardOwnMean = m_cardOwnHigh > 0.0 ? m_cardOwnMean + (ms - m_cardOwnMean) * 0.1 : ms;
        m_cardOwnHigh = std::max(m_cardOwnMean, m_cardOwnHigh * kDecay);
    }

    void FrameBudget::cardPicture(double ms)
    {
        if (!(ms > 0.0))
            return;
        m_cardPictureMean = m_cardPictureHigh > 0.0 ? m_cardPictureMean + (ms - m_cardPictureMean) * 0.1 : ms;
        m_cardPictureHigh = std::max(m_cardPictureMean, m_cardPictureHigh * kDecay);
    }

    void FrameBudget::ownInTime() { m_settling = false; }

    double FrameBudget::growthOwn(int count) const
    {
        return count >= 0 && static_cast<size_t>(count) < m_growth.size() ? m_growth[static_cast<size_t>(count)].own : 1.0;
    }

    double FrameBudget::growthPicture(int count) const
    {
        return count >= 0 && static_cast<size_t>(count) < m_growth.size() ? m_growth[static_cast<size_t>(count)].picture : 1.0;
    }

    // Whether `count` pictures a frame fit the card with room to spare (kRaiseShare of its limit), by the card's
    // times now made as much longer as they were at that count when it was last raised to.
    bool FrameBudget::cardHasRoomFor(int count) const
    {
        if (count <= 0 || !(m_cardPictureHigh > 0.0))
            return true;
        const double needs = m_cardOwnHigh * growthOwn(count) + static_cast<double>(count) * m_cardPictureHigh * growthPicture(count);
        return needs <= kRaiseShare * kShare * m_fieldPeriod + kEps;
    }

    // The count was raised to m_growthFor: how much longer the card's times are now than when that was decided.
    void FrameBudget::learnGrowth()
    {
        if (m_growthFor < 0 || static_cast<size_t>(m_growthFor) >= m_growth.size())
            return;
        Growth growth;
        if (m_cardOwnAtRaise > 0.0 && m_cardOwnHigh > 0.0)
            growth.own = std::clamp(m_cardOwnHigh / m_cardOwnAtRaise, 1.0, kMostGrowth);
        if (m_cardPictureAtRaise > 0.0 && m_cardPictureHigh > 0.0)
            growth.picture = std::clamp(m_cardPictureHigh / m_cardPictureAtRaise, 1.0, kMostGrowth);
        m_growth[static_cast<size_t>(m_growthFor)] = growth;
    }

    // What the display's rate asks for and the graphics card has time for: its share of a game frame (for a raise:
    // `share` of that), less the game's own drawing, in pictures.
    int FrameBudget::byCard(double share) const
    {
        int pictures = byDisplay();
        if (m_cardPictureHigh > 0.0)
        {
            const double left = share * kShare * m_fieldPeriod - m_cardOwnHigh;
            pictures = std::min(pictures, std::max(0, static_cast<int>(std::floor(left / m_cardPictureHigh + kEps))));
        }
        return pictures;
    }

    // A frame at this count: whether a picture was lost in it (the last kLostOf are kept).
    void FrameBudget::recent(bool lost)
    {
        m_recent.push_back(lost);
        m_lost += lost ? 1 : 0;
        while (m_recent.size() > static_cast<size_t>(kLostOf))
        {
            m_lost -= m_recent.front() ? 1 : 0;
            m_recent.pop_front();
        }
    }

    void FrameBudget::ready(double firstMs, double eachMs)
    {
        // The longest lately: each measurement brings the one before down a little. What is not measured (the
        // time between two pictures, while a frame has one) stays as it was.
        m_readyFirst = m_readyFirst < 0.0 ? firstMs : std::max(firstMs, m_readyFirst * kDecay);
        if (eachMs >= 0.0)
        {
            m_readyEach = std::max(eachMs, m_readyEach * kDecay);
            m_eachMean = m_eachMean > 0.0 ? m_eachMean + (eachMs - m_eachMean) * 0.1 : eachMs;
        }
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

    // What the display's rate asks for and the device draws in its share of a game frame, by the highest cost lately.
    int FrameBudget::byCost() const
    {
        int pictures = byDisplay();
        if (m_high > 0.0)
            pictures = std::min(pictures, static_cast<int>(std::floor(kShare * m_fieldPeriod / m_high + kEps)));
        return pictures;
    }

    // A count the time line can be asked for: on a display that follows, any up to its top; on a fixed-rate one
    // the largest batch of a step (none when even the largest step that shows the game's rate needs more).
    int FrameBudget::settle(int count) const
    {
        count = std::min(count, byDisplay());
        if (count <= 0)
            return 0;
        if (m_follows)
            return count;
        for (int step = 1, largest = largestStep(); step <= largest; ++step)
        {
            if (batch(step) <= count)
                return batch(step);
        }
        return 0;
    }

    int FrameBudget::stepOf(int count) const
    {
        const int largest = largestStep();
        if (m_follows)
            return 1;
        for (int step = 1; step <= largest; ++step)
        {
            if (batch(step) <= count)
                return step;
        }
        return largest;
    }

    // The next count above `count` (`count` itself: there is none).
    int FrameBudget::above(int count) const
    {
        for (int more = count + 1, top = byDisplay(); more <= top; ++more)
        {
            if (settle(more) > count)
                return settle(more);
        }
        return count;
    }

    // Whether each of a frame's pictures can be handed to the window before its instant, when the first is ready
    // `first` ms after the frame's end and each further one `each` ms later. Following display: `pictures` evenly
    // between two of the game's own. Fixed rate: every step-th refresh, the first taken at the start of the
    // frame's stretch (it is there or later).
    bool FrameBudget::inTime(int pictures, int step, double untilLine, double first, double each) const
    {
        if (first < 0.0)
            return true; // not known yet
        for (int i = 1; i <= pictures; ++i)
        {
            const double readyAt = first + static_cast<double>(i - 1) * each;
            const double due = m_follows ? untilLine + m_fieldPeriod * static_cast<double>(i) / static_cast<double>(pictures + 1)
                                         : untilLine + static_cast<double>(i - 1) * static_cast<double>(step) * m_displayPeriod;
            if (readyAt > due + kEps)
                return false;
        }
        return true;
    }

    // The first decision: the most of `count` that are each in time, by the longest times lately.
    int FrameBudget::firstFit(int count, double untilLine) const
    {
        if (m_follows)
        {
            while (count > 0 && !inTime(count, 1, untilLine, m_readyFirst, m_readyEach))
                --count;
            return count;
        }
        const int largest = largestStep();
        int step = 1;
        while (step <= largest && (batch(step) > count || !inTime(batch(step), step, untilLine, m_readyFirst, m_readyEach)))
            ++step;
        return step <= largest ? batch(step) : 0;
    }

    void FrameBudget::lower(Why why)
    {
        if (m_raised)
        {
            // The raise failed: twice the room the next time this count is tried.
            double &factor = m_factors[static_cast<size_t>(m_count)];
            factor = std::min(factor * 2.0, kMostRoom);
            m_sceneAtLesson = m_scene;
        }
        if (m_growthFor == m_count)
            learnGrowth(); // taken back before its times were measured: measured now
        m_growthFor = -1;
        m_raised = false;
        m_count = settle(m_count - 1);
        m_why = why;
        changed();
        m_settling = true; // until one of the game's own pictures is in time again
    }

    void FrameBudget::verdict(const Before &before)
    {
        m_heldUp = m_heldUp || before.heldUp || before.ownLate;
        if (!m_configured || m_count < 0 || before.started <= 0)
            return; // nothing decided yet, or a frame without pictures: it tells nothing of them
        if (before.turn >= 0 && before.turn != m_turn)
            return; // decided under another count
        if (before.ownLate)
        {
            // Not a frame: the game's own picture came late while this count's pictures were being drawn. Right
            // after a lowering it counts as a frame with a lost picture: the graphics card may still be working off
            // what the higher count left.
            m_evidence.clear();
            if (m_count > 0 && m_settling)
            {
                recent(true);
                if (m_lost >= kLost)
                    lower(Why::Lost);
            }
            else if (m_count > 0)
            {
                lower(Why::OwnLate);
            }
            return;
        }
        const bool lost = before.cutOff || before.late;
        if (m_count == 0)
        {
            // A measuring picture's frame: shown, and the game not held up: the evidence for the fewest pictures.
            m_evidence.clear();
            if (!lost && !before.heldUp)
                m_evidence.push_back(Evidence{before.room, before.readyFirst, before.readyEach});
            return;
        }
        recent(lost);
        if (before.heldUp)
        {
            lower(Why::HeldUp);
            return;
        }
        if (m_lost >= kLost)
        {
            lower(Why::Lost);
            return;
        }
        if (lost)
        {
            m_evidence.clear();
        }
        else
        {
            m_evidence.push_back(Evidence{before.room, before.readyFirst, before.readyEach});
            while (m_evidence.size() > static_cast<size_t>(kEvidence))
                m_evidence.pop_front();
        }
        if (m_raised && m_recent.size() >= static_cast<size_t>(kLostOf))
        {
            m_raised = false; // the raise held
            m_factors[static_cast<size_t>(m_count)] = 1.0;
        }
    }

    int FrameBudget::decide(double untilLine)
    {
        const bool heldUp = m_heldUp;
        m_heldUp = false;
        m_measuring = false;
        m_step = 1;
        if (!m_configured)
        {
            m_pictures = 0;
            return 0;
        }
        m_high = std::max(m_mean, m_high * kDecay);

        // Another scene: what failed raises taught no longer holds.
        if (m_scene > 0.0 && m_sceneAtLesson > 0.0 && (m_scene < m_sceneAtLesson * kChanged || m_scene > m_sceneAtLesson / kChanged))
        {
            std::fill(m_factors.begin(), m_factors.end(), 1.0);
            m_raised = false;
            m_sceneAtLesson = 0.0;
        }

        // The count was raised some frames ago and is still in force: what one more picture cost the card.
        if (m_growthFor >= 0)
        {
            if (m_count != m_growthFor)
                m_growthFor = -1;
            else if (++m_growthFrames >= kGrowthFrames)
            {
                learnGrowth();
                m_growthFor = -1;
            }
        }
        const int byDevice = settle(byCost()), byCardNow = settle(byCard());
        const int fits = std::min(byDevice, byCardNow);
        int fitsWithRoom = fits; // what a raise may go to: the most that fit the card with room to spare
        while (fitsWithRoom > 0 && !cardHasRoomFor(fitsWithRoom))
            fitsWithRoom = settle(fitsWithRoom - 1);
        if (m_count < 0)
        {
            m_count = firstFit(fitsWithRoom, untilLine);
            m_why = Why::First;
            m_raised = false;
            changed();
        }
        else if (fits < m_count)
        {
            if (m_raised)
            {
                // A raise that a limit takes back before it has held has failed, as one that trouble takes back.
                double &factor = m_factors[static_cast<size_t>(m_count)];
                factor = std::min(factor * 2.0, kMostRoom);
                m_sceneAtLesson = m_scene;
            }
            if (m_growthFor == m_count)
                learnGrowth(); // taken back before its times were measured: measured now
            m_growthFor = -1;
            m_count = fits;
            m_why = byCardNow < byDevice ? Why::Card : Why::Cost;
            m_raised = false;
            changed();
        }
        else
        {
            // One more, on evidence.
            const int next = above(m_count);
            const size_t frames = m_count == 0 ? 1u : static_cast<size_t>(kEvidence);
            if (next > m_count && next <= fitsWithRoom && m_evidence.size() >= frames && m_high > 0.0)
            {
                // The pictures the higher count adds to the frames the evidence is of (a measuring picture's frame had one).
                const int adds = m_count == 0 ? std::max(1, next - 1) : next - m_count;
                // The middle one of those frames: its room, and when its pictures were ready (of two middle ones the
                // tighter and the later). Where the frames had one picture, the time between two is the usual one
                // known. A further picture needs that time, or its work on the device where that is more.
                std::vector<double> rooms, firsts, eachs;
                for (const Evidence &e : m_evidence)
                {
                    rooms.push_back(e.room);
                    if (e.first >= 0.0)
                        firsts.push_back(e.first);
                    if (e.each >= 0.0)
                        eachs.push_back(e.each);
                }
                const auto middle = [](std::vector<double> &values, bool larger) {
                    std::sort(values.begin(), values.end());
                    return values[larger ? values.size() / 2u : (values.size() - 1u) / 2u];
                };
                const double room = middle(rooms, false);
                const double first = firsts.empty() ? -1.0 : middle(firsts, true);
                const double each = eachs.empty() ? m_eachMean : middle(eachs, true);
                const double needs = std::max(m_high, each);
                // A measuring picture that was shown was in time: nothing is foretold from older pictures.
                if (room >= roomAsked(next) * needs * static_cast<double>(adds) &&
                    (m_count == 0 || inTime(next, stepOf(next), untilLine, first, std::max(each, 0.0))))
                {
                    // What one more picture costs the card is measured from here (not from none: there the card's
                    // times are those of single measuring pictures).
                    m_growthFor = m_count > 0 ? next : -1;
                    m_growthFrames = 0;
                    m_cardOwnAtRaise = m_cardOwnHigh;
                    m_cardPictureAtRaise = m_cardPictureHigh;
                    m_count = next;
                    m_why = Why::Evidence;
                    m_raised = true;
                    changed();
                }
            }
            if (m_count == 0)
                m_evidence.clear(); // a measuring picture's frame is evidence for the decision after it only
        }

        int pictures = m_count;
        if (!m_follows && pictures > 0)
            m_step = stepOf(pictures);
        if (pictures > 0)
        {
            m_sinceMeasure = 0;
        }
        else if (byDisplay() > 0)
        {
            // None: nothing would be measured. One measuring picture every kEvidence-th frame, unless the game was
            // held up in the frame before.
            if (++m_sinceMeasure >= kEvidence && !heldUp)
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
