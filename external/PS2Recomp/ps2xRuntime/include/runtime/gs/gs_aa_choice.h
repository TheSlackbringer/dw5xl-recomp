// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// DW5XL (issue 068): which anti-aliasing choices have an effect.
//
// The renderer draws with a limited number of samples a pixel (16, 8 or 4 by the graphics card). A picture of the
// render scale needs some of them to be built at all: 4 at 1x and 2x (a 2x2 grid), 16 at 4x (a 4x4 grid).
// Anti-aliasing is what is left on top of that: N times the needed samples, as far as the limit allows. A choice
// above that draws the same picture as the highest one that fits, so the settings page and the F3 key offer only
// OFF and the steps that fit, and show the one that is drawn. The player's choice itself is kept (the settings
// file, the renderer's request): at a render scale that leaves nothing for it the row shows OFF, and the choice is
// drawn and shown again when the render scale allows it.
//
// Values are samples per output pixel on top of the needed ones: 1 (off), 2, 4, 8, 16.

#include <cstdint>

namespace ps2x::gs::aa
{
    // The samples a pixel of a picture of this render scale needs (the renderer's own numbers).
    constexpr uint32_t samplesNeeded(uint32_t scale) { return scale >= 4u ? 16u : 4u; }

    // The most anti-aliasing that has an effect: the largest of 1, 2, 4, 8, 16 that fits the limit on top of the
    // needed samples; 1 (off) where nothing fits.
    constexpr uint32_t most(uint32_t needed, uint32_t limit)
    {
        uint32_t fits = 1u;
        while (fits < 16u && needed != 0u && fits * 2u * needed <= limit)
            fits *= 2u;
        return fits;
    }

    // A choice as it counts on this graphics card: `mostEver` is the most at the render scale that needs the
    // fewest samples (most(samplesNeeded(1), limit)). A settings file of before issue 068 may hold 8 or 16, which
    // never drew another picture than 4; a value that is no choice counts as off.
    constexpr uint32_t counted(uint32_t choice, uint32_t mostEver)
    {
        const bool isChoice = choice == 1u || choice == 2u || choice == 4u || choice == 8u || choice == 16u;
        return !isChoice ? 1u : choice > mostEver ? mostEver : choice;
    }

    // What is drawn for a choice where `mostNow` is the most at the render scale as it is.
    constexpr uint32_t inEffect(uint32_t choice, uint32_t mostNow) { return counted(choice, mostNow); }

    // The row: how many values it offers (OFF and the steps up to the most), and a value's place in it.
    constexpr int values(uint32_t mostNow)
    {
        int n = 1;
        for (uint32_t v = 1u; v < mostNow; v *= 2u)
            ++n;
        return n;
    }
    constexpr int index(uint32_t samples)
    {
        int i = 0;
        for (uint32_t v = 1u; v < samples && i < 4; v *= 2u)
            ++i;
        return i;
    }
    constexpr uint32_t samplesOf(int index) { return 1u << (index < 0 ? 0 : index > 4 ? 4 : index); }

    // The player's choice after a step of the row, left (-1) or right (+1), from the value that is drawn. Where
    // nothing has an effect there is nothing to step to, and the choice stays as it is.
    constexpr uint32_t stepped(uint32_t choice, uint32_t mostNow, int direction)
    {
        if (mostNow <= 1u)
            return choice;
        const uint32_t shown = inEffect(choice, mostNow);
        if (direction < 0)
            return shown > 1u ? shown / 2u : shown;
        return shown < mostNow ? shown * 2u : shown;
    }

    // The F3 key: the next value of those that have an effect, and after the last one OFF again. Where nothing has
    // an effect the choice stays as it is.
    constexpr uint32_t next(uint32_t choice, uint32_t mostNow)
    {
        if (mostNow <= 1u)
            return choice;
        const uint32_t shown = inEffect(choice, mostNow);
        return shown >= mostNow ? 1u : shown * 2u;
    }
} // namespace ps2x::gs::aa
