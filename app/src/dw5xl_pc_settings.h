#pragma once
// Issue 023 step 3S: the PC SETTINGS screen's state, shared by the game-thread hooks (dw5xl_pc_settings.cpp: the
// game's SCREEN ADJUST routine drives it in the Options menu) and the window thread (the doors during play, the rows,
// applying and saving the values).
#include <cstdint>

namespace dw5xl::pcsettings {
// PC SETTINGS is a menu of two pages. Rows: VSYNC (ON, OFF), RENDER SCALE (1x, 2x, 4x), ANTI-ALIASING (OFF, 2x, 4x, 8x, 16x),
// DISPLAY (WINDOW, FULLSCREEN), SHOW FPS (ON, OFF), ASPECT RATIO (4:3, 16:9, 21:9), FIELD OF VIEW (80 %..130 % in 5 % steps),
// SHARPEN (ON, OFF), FRAME RATE (issue 049 v3.18: the screen's row, dw5xl_frame_rate.h), DEFAULT (its page only).
// Values are indices into those lists.
enum Row { RowVsync, RowScale, RowAntiAliasing, RowDisplay, RowShowFps, RowAspect, RowFov, RowSharpen, RowFrameRate, RowDefault };
constexpr int kRows = RowDefault + 1, kFovValues = 11, kFovDefault = 4;
enum Page { PageMenu, PageGraphics, PageDisplay };
// Issue 049 v3.18: the DISPLAY page has six rows (FRAME RATE after VSYNC), GRAPHICS five; DEFAULT is a page's last row.
constexpr int kPageRows = 6, kMenuChoices = 2;
constexpr int kPageRowCount[2] = {5, 6};
constexpr Row kPages[2][kPageRows] = {{RowScale, RowAntiAliasing, RowSharpen, RowFov, RowDefault, RowDefault},
                                      {RowDisplay, RowAspect, RowVsync, RowFrameRate, RowShowFps, RowDefault}};
inline int pageRows(int page) { return page == PageMenu ? kMenuChoices : kPageRowCount[page - 1]; }
// defaults (vsync off for now); frameRate: an index into the screen's FRAME RATE row, 0 = the game's own 50
struct Values { int vsync = 1, resolution = 0, antiAliasing = 0, display = 0, showFps = 1, aspect = 0, fov = kFovDefault, sharpen = 1, frameRate = 0; };
// Options: opened from the game's Options menu (the game runs the screen). InPlay: opened with Esc or Back held
// during play; the game is paused and its input blocked, the window thread runs the screen.
enum class Mode { Closed, Options, InPlay };
struct Snapshot {
    Mode mode = Mode::Closed;
    bool needsInit = false, changed = false;
    int page = PageMenu;
    int row = 0;                                       // on the page: a choice in the menu, an index into kPages otherwise
    Values values;
    uint64_t version = 0;
    // Issue 068: the ANTI-ALIASING row offers only the values that have an effect at the render scale on this
    // graphics card (OFF and the steps above it; 1: only OFF), and `values.antiAliasing` is the one that is drawn
    // (syncAntiAliasingRow). `touched`: the rows whose value the player changed since the last apply (bit = Row).
    int antiAliasingValues = 5;
    uint32_t touched = 0;
    // Issue 049 v3.18: how many values the FRAME RATE row has on the screen the window is on now (syncFrameRateRow).
    int frameRateValues = 1;
};
enum class Input { Up, Down, Left, Right, Default, Enter, Leave };
void setOpen(bool open);                // game thread: the Options menu's screen opens / closes
bool isOpen();                          // the Options menu's screen is open (the game hooks act only then)
bool input(Input in);                   // true when the row or a value changed (the game's menus sound only then)
Snapshot snapshot();
void setValues(const Values &values);   // window thread: the current settings when the screen opens
void clearChanged();                    // window thread: after applying and saving
// Window thread, every frame the screen is shown (issue 068): the ANTI-ALIASING row as the renderer has it now: how
// many values have an effect and which one is drawn. The row follows it (the render scale may have changed), unless
// a change of the player's is still waiting to be applied.
void syncAntiAliasingRow(int values, int drawn);
// Window thread, every frame the screen is shown (issue 049 v3.18): the FRAME RATE row for the screen the window is on
// now: how many values it has and which one is in use for what is saved. A change of the player's that is still
// waiting to be applied is kept.
void syncFrameRateRow(int values, int inUse);
// Window thread, every frame (the overlay's check): the doors and the in-play input; true while the screen is shown.
// allowOpen is false while another host window (the disc prompt) is up.
bool frame(bool allowOpen);
// DW5XL-DEBUG issue 049 (criterion 9b): the script's step `discs` since the last call, once. The Discs window
// opens or closes on it as on its key, so a hidden test run can take a window picture of it.
bool takeDiscsStep();
// Window thread, inside the overlay's imgui frame: draws the screen over the game.
void drawOverlay();
}
