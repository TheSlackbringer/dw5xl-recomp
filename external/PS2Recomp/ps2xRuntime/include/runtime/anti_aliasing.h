#ifndef PS2_ANTI_ALIASING_H
#define PS2_ANTI_ALIASING_H
// DW5XL issue 069: which anti-aliasing the renderer can give, in one place for the renderer, the settings menu and F3.
// The renderer has at most 16 samples per PS2 pixel (8 or 4 on some GPUs), shared by the output scale and anti-aliasing.
#include <algorithm>
#include <cstdint>

namespace ps2x::aa
{
    // Samples the output scale itself needs: 4x uses all 16.
    constexpr uint32_t samplesForScale(uint32_t scale) { return scale == 4u ? 16u : 4u; }
    // What the renderer gives for a choice (1 = off).
    constexpr uint32_t effective(uint32_t choice, uint32_t scale, uint32_t maxSamples)
    {
        return std::max(1u, std::min(choice * samplesForScale(scale), maxSamples) / samplesForScale(scale));
    }
    // The highest choice that works at a scale: 4 at 1x and 2x, 1 (none) at 4x, with 16 samples.
    constexpr uint32_t highest(uint32_t scale, uint32_t maxSamples) { return std::max(1u, maxSamples / samplesForScale(scale)); }
    // F3: the next choice that works; where none does (4x), the choice is kept for the other scales.
    constexpr uint32_t next(uint32_t choice, uint32_t scale, uint32_t maxSamples)
    {
        const uint32_t top = highest(scale, maxSamples);
        return top == 1u ? choice : choice >= top ? 1u : choice * 2u;
    }
    // The menu's row: the player's choice, also at 4x (the menu greys it out there). 8 and 16 in older files gave 4.
    constexpr uint32_t menuValue(uint32_t choice, uint32_t maxSamples) { return std::min(choice, highest(1u, maxSamples)); }
    // The player's choice after a change in the menu; a row that was not touched keeps it.
    constexpr uint32_t choiceFromMenu(uint32_t row, uint32_t choice, uint32_t maxSamples)
    {
        return row == menuValue(choice, maxSamples) ? choice : row;
    }
}

#endif
