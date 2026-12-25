#pragma once
// Which CPU the game is compiled for on this PC (issue 056). The game is always compiled here, on the player's own
// PC, so a CPU without AVX2 can get its own version without the version for newer CPUs changing at all. The launcher
// reads the CPU once when it starts; the game itself checks nothing.
// Used by the launcher only: the game's own compile commands stay what they were.
#include "build_game.h" // kCpuLevelV3, kCpuLevelAvx

#include <string>

namespace dw5xl::setup {

// What the CPU reports, and whether the operating system (or a virtual machine) lets programs use AVX.
struct CpuFeatures
{
    // x86-64-v2
    bool sse3 = false, ssse3 = false, sse41 = false, sse42 = false, popcnt = false, cx16 = false, lahf = false;
    bool avx = false;
    // x86-64-v3 on top of AVX
    bool avx2 = false, bmi1 = false, bmi2 = false, f16c = false, fma = false, lzcnt = false, movbe = false;
    bool osSavesAvx = false; // XCR0: the upper halves of the registers survive a change of thread
};

struct CpuChoice
{
    std::string level;   // kCpuLevelV3, kCpuLevelAvx, or empty: the game cannot run on this CPU
    std::string note;    // kCpuLevelAvx: the line setup shows
    std::string problem; // empty level: why, for the player
};

CpuFeatures readCpu();
CpuChoice chooseCpu(const CpuFeatures &cpu);

// The choice for this PC. DW5XL-DEBUG: DW5XL_TEST_CPU_LEVEL=x86-64-v3|avx|none is used instead of the CPU (issue 056's
// tests and the owner's look at the version for older CPUs on a newer one).
CpuChoice thisPcsCpu();

} // namespace dw5xl::setup
