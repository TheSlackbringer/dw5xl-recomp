#pragma once
// DW5XL issue 049, amendment v3.18 (P2.5e): the first figure of the FPS line (SHOW FPS, F2). With in-between pictures
// on: the pictures on screen a second and the game's own rate beside it ("FPS: 120 (game 50)"); without them the
// game's rate, as before ("FPS: 50").
#include <cstdio>
#include <string>

namespace ps2x
{
    inline std::string fpsFigure(float pictures, float gameFps, bool inBetween)
    {
        char text[48];
        if (inBetween)
            std::snprintf(text, sizeof text, "FPS: %.0f (game %.0f)", pictures, gameFps);
        else
            std::snprintf(text, sizeof text, "FPS: %.0f", gameFps);
        return text;
    }
}
