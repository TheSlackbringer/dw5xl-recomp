#pragma once
// Where the VU programs of vu1_inputs.h sit in the US files (SLUS_212.99): checksums and distances only.
// Written by tools/us/make_us_profile.py; the bytes at each place are the same on both discs.
#include "vu1_inputs.h"

namespace dw5xl::vu1lift {

// From this PAL offset on, up to the next entry of the same file, US has the same data `distance` bytes further.
struct UsShift
{
    const char *source; // nullptr: the executable
    uint32_t fromOffset;
    int32_t distance;
};
inline constexpr const char *kUsElfSha256 = "890237e6bbee0f2bc3a1eb72dc4d5414c0df17b78d2591dcd4012d04eb639398";
inline constexpr SourceFile kUsSourceFiles[] = {
    {"OVL_00.BIN", "0e60abb29f5f1c7ada39017347e4636c1aaea95e88905a2af347954a9fc5710d"},
};
inline constexpr UsShift kUsShifts[] = {
    {nullptr, 2155144u, -6144},
    {"OVL_00.BIN", 406424u, -128},
};

} // namespace dw5xl::vu1lift
