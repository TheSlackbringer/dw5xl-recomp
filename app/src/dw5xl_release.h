#pragma once
// Which disc this program was built from: PAL (SLES_538.60) or US (SLUS_212.99), chosen when building (DW5XL_RELEASE
// in app/CMakeLists.txt). The game code is translated from one disc, so the release never changes while it runs.
//
// A patch gives both values where it uses them; the build keeps one, and a PAL build compiles exactly as without US:
//   constexpr uint32_t kFrameEnd = palUs(0x001425D0u, 0x00142590u);
// One value alone means it is the same in both releases. tools/us/check_patch_addresses.py compares the two against
// the player's PAL and US programs.
#include <cstdint>

namespace dw5xl {
#ifdef DW5XL_US
inline constexpr bool kUs = true;
#define DW5XL_SERIAL "SLUS_212.99"      // Dynasty Warriors 5 Xtreme Legends
#define DW5XL_DW5_SERIAL "SLUS_211.53"  // Dynasty Warriors 5, for Load Original
#else
inline constexpr bool kUs = false;
#define DW5XL_SERIAL "SLES_538.60"
#define DW5XL_DW5_SERIAL "SLES_533.39"
#endif

template <class T>
constexpr T palUs(T pal, T us) { return kUs ? us : pal; }
} // namespace dw5xl
