#include "cpu_level.h"

#include <cstdint>
#include <cstdlib>
#if defined(_MSC_VER)
#include <immintrin.h>
#include <intrin.h>
#else
#include <cpuid.h>
#endif

namespace dw5xl::setup {

namespace {
struct Registers { uint32_t a = 0, b = 0, c = 0, d = 0; };

Registers cpuid(uint32_t leaf)
{
    Registers r;
#if defined(_MSC_VER)
    int v[4];
    __cpuidex(v, int(leaf), 0);
    r = {uint32_t(v[0]), uint32_t(v[1]), uint32_t(v[2]), uint32_t(v[3])};
#else
    __cpuid_count(leaf, 0, r.a, r.b, r.c, r.d);
#endif
    return r;
}

// Only allowed when the CPU reports OSXSAVE.
uint32_t xcr0()
{
#if defined(_MSC_VER)
    return uint32_t(_xgetbv(0));
#else
    uint32_t low = 0, high = 0;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return low;
#endif
}

constexpr bool bit(uint32_t value, int n) { return (value >> n) & 1u; }

CpuChoice compatibility()
{
    return {kCpuLevelAvx, "This CPU has no AVX2: the game is built in compatibility mode and may run slower in big fights.", {}};
}

CpuChoice refused(const std::string &why)
{
    return {{}, {}, "The game cannot run on this CPU: " + why + " It needs a CPU with AVX (Intel Core or AMD FX from 2011, or newer). "
                    "Nothing was installed or compiled."};
}
} // namespace

CpuFeatures readCpu()
{
    CpuFeatures f;
    const uint32_t last = cpuid(0).a, lastExtended = cpuid(0x80000000u).a;
    if (last >= 1)
    {
        const uint32_t c = cpuid(1).c;
        f.sse3 = bit(c, 0);
        f.ssse3 = bit(c, 9);
        f.fma = bit(c, 12);
        f.cx16 = bit(c, 13);
        f.sse41 = bit(c, 19);
        f.sse42 = bit(c, 20);
        f.movbe = bit(c, 22);
        f.popcnt = bit(c, 23);
        f.avx = bit(c, 28);
        f.f16c = bit(c, 29);
        f.osSavesAvx = bit(c, 27) && (xcr0() & 6u) == 6u;
    }
    if (last >= 7)
    {
        const uint32_t b = cpuid(7).b;
        f.bmi1 = bit(b, 3);
        f.avx2 = bit(b, 5);
        f.bmi2 = bit(b, 8);
    }
    if (lastExtended >= 0x80000001u)
    {
        const uint32_t c = cpuid(0x80000001u).c;
        f.lahf = bit(c, 0);
        f.lzcnt = bit(c, 5);
    }
    return f;
}

CpuChoice chooseCpu(const CpuFeatures &f)
{
    std::string missing;
    const auto need = [&](bool has, const char *name) {
        if (!has)
            missing += (missing.empty() ? "" : ", ") + std::string(name);
    };
    need(f.sse3, "SSE3");
    need(f.ssse3, "SSSE3");
    need(f.sse41, "SSE4.1");
    need(f.sse42, "SSE4.2");
    need(f.popcnt, "POPCNT");
    need(f.cx16, "CMPXCHG16B");
    need(f.lahf, "LAHF");
    need(f.avx, "AVX");
    if (!missing.empty())
        return refused("it has no " + missing + ".");
    if (!f.osSavesAvx)
        return refused("it has AVX, but the operating system or the virtual machine has it switched off.");
    if (f.avx2 && f.bmi1 && f.bmi2 && f.f16c && f.fma && f.lzcnt && f.movbe)
        return {kCpuLevelV3, {}, {}};
    return compatibility();
}

CpuChoice thisPcsCpu()
{
    if (const char *forced = std::getenv("DW5XL_TEST_CPU_LEVEL"); forced && *forced)
    {
        const std::string level = forced;
        if (level == kCpuLevelV3)
            return {kCpuLevelV3, {}, {}};
        if (level == kCpuLevelAvx)
            return compatibility();
        if (level == "none")
            return refused("it has no AVX.");
    }
    return chooseCpu(readCpu());
}

} // namespace dw5xl::setup
