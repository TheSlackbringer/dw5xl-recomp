#pragma once
// Which release of DW5XL is running, and where its code and data are.
//
// The native overrides are written against the PAL program (SLES_538.60). The US program (SLUS_212.99) is the same
// code, moved by small amounts; tools/us/pal_to_us.py measured the moves and tools/us/override_table.py wrote, for
// every address these overrides use, its US place (dw5xl_region_us.inc, checked against the US program). So an
// override keeps its PAL addresses and asks this header for the running program's:
//
//   constexpr dw5xl::region::Addr kFrameEnd{0x001425D0u};   // a PAL address; converts to the running one
//   runtime.memory().read32(kFrameEnd) ...
//
// An address missing from the US table converts to 0 and is logged once: the override's own code checks then
// decline, as they do for any unexpected program.
#include <cstdint>
#include <string_view>

class PS2Runtime;

namespace dw5xl::region {

enum class Release { Pal, Us };

inline constexpr const char *kPalSerial = "SLES_538.60";
inline constexpr const char *kUsSerial = "SLUS_212.99";

// The running release, from the loaded program's file name (PAL until a program is loaded).
Release current();
bool isUs();
const char *serial();

// PAL code or data address -> the running program's.
uint32_t at(uint32_t palAddress);
// A PAL instruction word expected at a PAL address -> the word the running program has there. Words that hold no
// address are the same in both releases; the others (calls, upper/lower halves of data addresses) are in the table.
uint32_t word(uint32_t palAddress, uint32_t palWord);
// A PAL byte offset into the executable file (data read straight from the disc file) -> the running program's.
uint32_t fileOffset(uint32_t palOffset);

// True when the running program has, at the place of a PAL address, the word PAL has there (moved as above).
bool expect(PS2Runtime &runtime, uint32_t palAddress, uint32_t palWord);

struct Addr
{
    uint32_t pal;
    operator uint32_t() const { return at(pal); }
};

} // namespace dw5xl::region
