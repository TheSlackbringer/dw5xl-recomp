// DW5XL-TEST issue 068: the ANTI-ALIASING row of PC SETTINGS and the F3 key offer only the choices that have an
// effect, and show the one that is drawn (runtime/gs/gs_aa_choice.h). No game and no renderer: the rule alone,
// against the renderer's sample arithmetic restated here (gs_vulkan_backend.cpp: a picture is drawn with
// min(choice x needed, limit) samples a pixel; needed is 4 at 1x and 2x, 16 at 4x; the limit is 16, 8 or 4).
#include "runtime/gs/gs_aa_choice.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
int failures = 0;

void check(bool ok, const std::string &what)
{
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok)
        ++failures;
}

// The renderer's arithmetic, on its own: the samples a pixel is drawn with for a choice.
uint32_t drawnSamples(uint32_t choice, uint32_t needed, uint32_t limit) { return std::min(choice * needed, limit); }
uint32_t needs(uint32_t scale) { return scale == 4u ? 16u : 4u; }

std::string list(const std::vector<uint32_t> &values)
{
    std::string text;
    for (const uint32_t v : values)
        text += (text.empty() ? "" : ", ") + (v == 1u ? std::string("OFF") : std::to_string(v) + "X");
    return text;
}
} // namespace

int main()
{
    namespace aa = ps2x::gs::aa;
    const uint32_t kChoices[5] = {1u, 2u, 4u, 8u, 16u};

    // Criterion 1: for every render scale and every sample limit the row offers exactly OFF and the steps that
    // change the picture's sample count, and none where there is none.
    for (const uint32_t limit : {16u, 8u, 4u})
        for (const uint32_t scale : {1u, 2u, 4u})
        {
            const uint32_t needed = needs(scale);
            // What changes the picture, worked out from the renderer's arithmetic: OFF, then every choice drawn
            // with more samples than the one before it.
            std::vector<uint32_t> expected{1u};
            for (const uint32_t choice : kChoices)
                if (drawnSamples(choice, needed, limit) > drawnSamples(expected.back(), needed, limit))
                    expected.push_back(choice);
            // What the rule offers.
            const uint32_t most = aa::most(aa::samplesNeeded(scale), limit);
            std::vector<uint32_t> offered;
            for (int i = 0; i < aa::values(most); ++i)
                offered.push_back(aa::samplesOf(i));
            const std::string where = "render scale " + std::to_string(scale) + "X, " + std::to_string(limit) + " samples: ";
            check(aa::samplesNeeded(scale) == needed, where + "the samples the picture needs are the renderer's");
            check(offered == expected, where + "the row offers " + list(expected) + " (offered: " + list(offered) + ")");
            // Whatever is chosen, the value shown is one of those offered and is drawn as the choice itself is.
            bool shownRight = true;
            for (const uint32_t choice : kChoices)
            {
                const uint32_t shown = aa::inEffect(choice, most);
                shownRight = shownRight && std::find(offered.begin(), offered.end(), shown) != offered.end() &&
                             drawnSamples(shown, needed, limit) == drawnSamples(choice, needed, limit);
            }
            check(shownRight, where + "every choice is shown as the value that is drawn for it");
        }

    // The test PC's graphics card (16 samples).
    const uint32_t at2x = aa::most(aa::samplesNeeded(2u), 16u), at4x = aa::most(aa::samplesNeeded(4u), 16u);
    check(at2x == 4u && at4x == 1u, "16 samples: the most is 4X at 2X and nothing (OFF) at 4X");

    // Criterion 2: a choice made at 2X, then 4X chosen, then 2X again.
    uint32_t choice = aa::stepped(aa::stepped(1u, at2x, +1), at2x, +1);
    check(choice == 4u && aa::index(aa::inEffect(choice, at2x)) == 2, "at 2X two steps right from OFF: 4X chosen and shown");
    check(aa::inEffect(choice, at4x) == 1u && aa::values(at4x) == 1, "at 4X the row shows OFF and offers nothing else");
    check(aa::stepped(choice, at4x, +1) == choice && aa::stepped(choice, at4x, -1) == choice && aa::next(choice, at4x) == choice,
          "at 4X neither the row's steps nor F3 change the choice");
    check(aa::inEffect(choice, at2x) == 4u, "back at 2X the choice is drawn and shown again: 4X");

    // A settings file of before: 8 or 16 counts as 4 on a 16-sample card (they never drew another picture).
    const uint32_t ever16 = aa::most(aa::samplesNeeded(1u), 16u), ever8 = aa::most(aa::samplesNeeded(1u), 8u),
                   ever4 = aa::most(aa::samplesNeeded(1u), 4u);
    check(aa::counted(8u, ever16) == 4u && aa::counted(16u, ever16) == 4u, "a saved 8 or 16 counts as 4 on a 16-sample card");
    check(aa::counted(1u, ever16) == 1u && aa::counted(2u, ever16) == 2u && aa::counted(4u, ever16) == 4u,
          "a saved OFF, 2 or 4 counts as itself there");
    check(aa::counted(16u, ever8) == 2u && aa::counted(4u, ever4) == 1u, "on lesser cards a saved choice counts as the most they have");
    check(aa::counted(3u, ever16) == 1u && aa::counted(0u, ever16) == 1u, "a value that is no choice counts as OFF");

    // The row's steps, from the value that is drawn.
    check(aa::stepped(2u, at2x, -1) == 1u && aa::stepped(2u, at2x, +1) == 4u, "from 2X: left OFF, right 4X");
    check(aa::stepped(4u, at2x, +1) == 4u && aa::stepped(1u, at2x, -1) == 1u, "no step beyond the last value or below OFF");
    check(aa::stepped(16u, at2x, -1) == 2u, "a choice above the most steps from the value that is drawn (4X): left 2X");

    // F3: through the values that have an effect, then OFF again.
    check(aa::next(1u, at2x) == 2u && aa::next(2u, at2x) == 4u && aa::next(4u, at2x) == 1u, "F3 at 2X: OFF, 2X, 4X, OFF");
    check(aa::next(16u, at2x) == 1u, "F3 from a choice above the most: OFF (it was drawn as 4X)");
    const uint32_t most8 = aa::most(aa::samplesNeeded(2u), 8u);
    check(aa::next(1u, most8) == 2u && aa::next(2u, most8) == 1u, "F3 on an 8-sample card: OFF, 2X, OFF");

    // A value's place in the row and back.
    bool places = true;
    for (int i = 0; i < 5; ++i)
        places = places && aa::index(aa::samplesOf(i)) == i && aa::samplesOf(i) == kChoices[i];
    check(places && aa::samplesOf(-1) == 1u && aa::samplesOf(9) == 16u, "a value's place in the row and back");

    std::printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
