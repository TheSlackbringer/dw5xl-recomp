#ifndef PS2_RENDER_GRID_H
#define PS2_RENDER_GRID_H
// DW5XL issue 055: which grid of samples per PS2 pixel an output scale draws, in one place for the renderer and its tests.
#include <cstdint>

namespace ps2x::grid
{
    struct Grid
    {
        uint32_t samples; // samples the scale needs
        uint32_t xLog2;   // the picture's width against the PS2's own, as a power of two
        uint32_t yLog2;   // and its height
    };
    // The most samples per pixel this card draws: all samples of a pixel are one group of the card's threads.
    constexpr uint32_t mostSamples(uint32_t largestGroup) { return largestGroup >= 64u ? 64u : largestGroup >= 32u ? 32u : largestGroup >= 16u ? 16u : largestGroup >= 8u ? 8u : 4u; }
    // The scale the player gets for the one asked for.
    constexpr uint32_t supportedScale(uint32_t wanted, uint32_t most)
    {
        return wanted == 16u && most >= 64u ? 16u : (wanted == 8u || wanted == 16u) && most >= 32u ? 8u :
            (wanted == 4u || wanted == 8u || wanted == 16u) && most >= 16u ? 4u : wanted >= 2u ? 2u : 1u;
    }
    // 8 lines per PS2 line come from 4 x 8 samples: the PS2's pixels are wide, so the picture gets more lines than columns.
    // 16 is 8 x 8: the same 8 lines with twice the columns, for 4K.
    // 1x reads two lines and shows the PS2's own width (issue 009 v4).
    constexpr Grid forScale(uint32_t scale)
    {
        return scale == 16u ? Grid{64u, 3u, 3u} : scale == 8u ? Grid{32u, 2u, 3u} : scale == 4u ? Grid{16u, 2u, 2u} : scale == 2u ? Grid{4u, 1u, 1u} : Grid{4u, 0u, 1u};
    }
}

#endif
