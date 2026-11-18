// Issue 049, amendment v3.18 (P2.5e): the FRAME RATE choice in the game: the settings file and the screen's rate
// (dw5xl_frame_rate.h, "In the game only").
#include "dw5xl_frame_rate.h"

#include "runtime/host_window.h"
#include "runtime/ps2_display_clock.h"
#include "runtime/ps2_settings.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>

namespace dw5xl::framerate {
namespace {
std::mutex g_mutex;
bool g_read = false;
Choice g_choice;                                      // guarded by g_mutex

void readOnce()
{
    if (g_read)
        return;
    g_read = true;
    std::string t;
    if (!ps2x::settings::loadText("frame_rate", t))
        return;                                       // missing: 50
    Choice c;
    if (parse(t, c))
        g_choice = c;
    else
        std::fprintf(stderr, "[dw5xl:frame-rate] frame_rate=%s is not a known value: 50 is used\n", t.c_str());
}
}

Choice current()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    readOnce();
    return g_choice;
}

void choose(const Choice &choice)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_read = true;
        g_choice = choice;
    }
    ps2x::settings::saveText("frame_rate", text(choice));
}

namespace {
std::atomic<int> g_screenHz{0};
}

void noteScreen()
{
    // The system's rate for the display the window is on (known with the driver's reports off, as at 50); a hidden
    // window has none: the test display's grid, as the window publishes it.
    int hz = ps2x::host::window().displayHz();
    if (hz <= 0) {
        ps2x::display_clock::Grid grid;
        if (ps2x::display_clock::published(grid) && grid.periodMs > 0.0)
            hz = wholeHz(1000.0 / grid.periodMs);
    }
    g_screenHz.store(std::max(0, hz), std::memory_order_relaxed);
}

int screenHz()
{
    if (const int hz = g_screenHz.load(std::memory_order_relaxed); hz > 0)
        return hz;
    // nothing noted (no window frame yet, or a hidden window): the display clock (any thread may read it)
    ps2x::display_clock::Grid grid;
    if (ps2x::display_clock::published(grid) && grid.periodMs > 0.0)
        return wholeHz(1000.0 / grid.periodMs);
    return 0;
}

Value inUseNow()
{
    const std::vector<Value> values = row(screenHz());
    const int i = inUse(current(), values);
    return values[static_cast<size_t>(std::max(0, std::min(i, static_cast<int>(values.size()) - 1)))];
}
}
