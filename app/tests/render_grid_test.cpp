// Issue 055: the grid of samples for each output scale, 1440p's 4 x 8 among them, and what a card with smaller groups gets.
#include "runtime/render_grid.h"

#include <cstdio>
#include <initializer_list>

using namespace ps2x::grid;
namespace {
int failures = 0, checks = 0;
void require(bool ok, const char *what, uint32_t a, uint32_t b)
{
    ++checks;
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s (%u, %u)\n", what, a, b);
    ++failures;
}
}

int main()
{
    constexpr uint32_t battleWidth = 640, battleLines = 224;

    // 1440p: a card with groups of 32 draws at least 1440 lines and 2560 columns in battle.
    require(mostSamples(32u) == 32u, "groups of 32 draw 32 samples", mostSamples(32u), 32u);
    require(supportedScale(8u, 32u) == 8u, "8 lines per PS2 line can be chosen", supportedScale(8u, 32u), 8u);
    const Grid high = forScale(8u);
    require((battleLines << high.yLog2) >= 1440u, "lines in battle", battleLines << high.yLog2, 1440u);
    require((battleWidth << high.xLog2) == 2560u, "columns in battle", battleWidth << high.xLog2, 2560u);
    require(high.samples == 32u, "samples", high.samples, 32u);

    // Every scale above 1x shows each of its samples once; the picture is never larger than its samples.
    for (const uint32_t scale : {2u, 4u, 8u}) {
        const Grid g = forScale(scale);
        require((1u << (g.xLog2 + g.yLog2)) == g.samples, "one sample per picture point", scale, g.samples);
        require((1u << g.yLog2) == scale, "the scale is the number of lines", scale, 1u << g.yLog2);
    }

    // 4K (test switch 16): 8 x 8 samples on cards with groups of 64; 32 samples stay the step below.
    require(mostSamples(64u) == 64u, "groups of 64 draw 64 samples", mostSamples(64u), 64u);
    require(supportedScale(16u, 64u) == 16u && supportedScale(8u, 64u) == 8u, "both steps can be chosen", supportedScale(16u, 64u), supportedScale(8u, 64u));
    const Grid highest = forScale(16u);
    require(highest.samples == 64u && highest.xLog2 == 3u && highest.yLog2 == 3u, "8 x 8 samples", highest.samples, 64u);
    require((512u << highest.xLog2) >= 3840u, "columns drawn in battle (512 on the PS2)", 512u << highest.xLog2, 3840u);
    require(supportedScale(16u, 32u) == 8u && supportedScale(16u, 16u) == 4u && supportedScale(16u, 8u) == 2u, "smaller groups get the best they can",
            supportedScale(16u, 32u), supportedScale(16u, 16u));

    // A card that cannot draw it gets the best it can, never more samples than its groups hold.
    require(supportedScale(8u, 16u) == 4u, "groups of 16 stay at 4x", supportedScale(8u, 16u), 4u);
    require(supportedScale(8u, 8u) == 2u && supportedScale(8u, 4u) == 2u, "smaller groups stay at 2x", 8u, 8u);
    for (const uint32_t group : {4u, 8u, 16u, 32u, 64u})
        for (const uint32_t wanted : {0u, 1u, 2u, 3u, 4u, 8u, 16u}) {
            const uint32_t most = mostSamples(group), got = supportedScale(wanted, most);
            require(most <= group && forScale(got).samples <= most, "samples fit the group", wanted, group);
            require(got <= (wanted < 1u ? 1u : wanted), "never more than asked for", wanted, got);
        }

    // 1x, 2x and 4x are as before, on every card.
    for (const uint32_t group : {4u, 8u, 16u, 32u, 64u})
        for (const uint32_t wanted : {0u, 1u, 2u, 3u, 4u}) {
            const uint32_t before = wanted == 4u && group >= 16u ? 4u : wanted >= 2u ? 2u : 1u;
            require(supportedScale(wanted, mostSamples(group)) == before, "the scales of today", wanted, group);
        }
    require(forScale(1u).samples == 4u && forScale(1u).xLog2 == 0u && forScale(1u).yLog2 == 1u, "1x: native width, full height", 1u, 4u);
    require(forScale(2u).samples == 4u && forScale(4u).samples == 16u, "samples of 2x and 4x", 2u, 4u);

    std::printf("render grid: %d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
