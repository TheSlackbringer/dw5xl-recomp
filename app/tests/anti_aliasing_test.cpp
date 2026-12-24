// Issue 069 (GitHub #9): the anti-aliasing choice stays what the player chose, and only real choices are offered.
#include "runtime/anti_aliasing.h"

#include <cstdio>

using namespace ps2x::aa;
namespace {
int failures = 0;
void require(bool ok, const char *what, uint32_t choice, uint32_t scale, uint32_t samples)
{
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s (choice %u, scale %u, GPU samples %u)\n", what, choice, scale, samples);
    ++failures;
}
}

int main()
{
    for (const uint32_t samples : {16u, 8u, 4u})
        for (const uint32_t scale : {1u, 2u, 4u}) {
            if (scale == 4u && samples < 16u) continue;           // the renderer refuses 4x there
            const uint32_t top = highest(scale, samples);
            for (uint32_t c = 1; c <= top; c *= 2) {
                require(effective(c, scale, samples) == c, "an offered value is what the renderer gives", c, scale, samples);
                require(menuValue(c, samples) == c, "the menu opens on the choice", c, scale, samples);
            }
            require(top >= 16u || effective(top * 2u, scale, samples) == top, "nothing that works is left out", top, scale, samples);
            uint32_t c = 1;                                       // F3 passes every offered value, then starts again
            for (uint32_t want = 2; want <= top; want *= 2) { c = next(c, scale, samples); require(c == want, "F3's next value", want, scale, samples); }
            if (top > 1u) require(next(top, scale, samples) == 1u, "F3 goes back to off", top, scale, samples);
        }

    // 4x and back: the choice is kept, through the menu and with F3 at 4x.
    for (const uint32_t back : {1u, 2u})
        for (uint32_t choice = 1; choice <= highest(back, 16u); choice *= 2) {
            uint32_t now = choiceFromMenu(menuValue(choice, 16u), choice, 16u);      // to 4x
            now = choiceFromMenu(menuValue(now, 16u), now, 16u);         // reopened at 4x, another row changed
            now = next(now, 4u, 16u);
            now = choiceFromMenu(menuValue(now, 16u), now, 16u);         // and back
            require(now == choice && menuValue(now, 16u) == choice, "the choice comes back from 4x", choice, back, 16u);
        }

    // Files of older versions can hold 8 and 16, which gave 4x; a card with fewer samples keeps the file's choice.
    for (const uint32_t old : {8u, 16u})
        require(menuValue(old, 16u) == 4u && effective(old, 1u, 16u) == 4u, "an old 8x or 16x counts as 4x", old, 1u, 16u);
    require(menuValue(4u, 8u) == 2u && choiceFromMenu(2u, 4u, 8u) == 4u, "an untouched row does not rewrite the choice", 4u, 1u, 8u);
    require(choiceFromMenu(1u, 4u, 16u) == 1u && choiceFromMenu(2u, 1u, 16u) == 2u, "a changed row is the new choice", 4u, 1u, 16u);

    // The picture is as before: effective samples for every scale and choice.
    for (const uint32_t samples : {16u, 8u, 4u})
        for (const uint32_t scale : {1u, 2u, 4u})
            for (const uint32_t c : {1u, 2u, 4u, 8u, 16u}) {
                const uint32_t per = scale == 4u ? 16u : 4u, before = std::max(1u, std::min(c * per, samples) / per);
                require(effective(c, scale, samples) == before, "the renderer's result is unchanged", c, scale, samples);
            }

    if (!failures) std::puts("anti-aliasing choices: PASS");
    return failures ? 1 : 0;
}
