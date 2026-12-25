// Issue 056: the CPU decides what the game is compiled for. No game data needed.
//   (no argument)  the choice for made-up CPUs, and this PC's own CPU read without a fault
//   rebuild        a release's finished build on a PC with another CPU: built once more without the disc, then ready
#include "cpu_level.h"
#include "install_state.h"
#include "setup_cache.h"
#include "setup_pipeline.h"
#include "synthetic_iso.h"
#include "test_scratch.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace dw5xl::setup;
using namespace dw5xl::setup::test;
namespace fs = std::filesystem;

namespace {
void require(bool ok, const std::string &what)
{
    if (!ok)
        throw std::runtime_error(what);
}

bool contains(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

CpuFeatures newCpu()
{
    CpuFeatures f;
    for (bool *has : {&f.sse3, &f.ssse3, &f.sse41, &f.sse42, &f.popcnt, &f.cx16, &f.lahf, &f.avx, &f.avx2, &f.bmi1, &f.bmi2,
                      &f.f16c, &f.fma, &f.lzcnt, &f.movbe, &f.osSavesAvx})
        *has = true;
    return f;
}

// Xeon E3-1230 V2 (GitHub #4): AVX and F16C, none of what x86-64-v3 adds besides.
CpuFeatures reportersCpu()
{
    CpuFeatures f = newCpu();
    f.avx2 = f.bmi1 = f.bmi2 = f.fma = f.lzcnt = f.movbe = false;
    return f;
}

void choices()
{
    const auto v3 = chooseCpu(newCpu());
    require(v3.level == kCpuLevelV3 && v3.note.empty() && v3.problem.empty(), "a new CPU: as always, and nothing said");
    const auto old = chooseCpu(reportersCpu());
    require(old.level == kCpuLevelAvx && old.problem.empty() && contains(old.note, "no AVX2") && contains(old.note, "slower"),
            "AVX without AVX2: the version for older CPUs, and the player is told");

    bool CpuFeatures::*const onlyV3[] = {&CpuFeatures::avx2, &CpuFeatures::bmi1,  &CpuFeatures::bmi2, &CpuFeatures::f16c,
                                         &CpuFeatures::fma,  &CpuFeatures::lzcnt, &CpuFeatures::movbe};
    for (const auto feature : onlyV3)
    { // AVX2 without BMI2, say: the version for new CPUs would still stop
        auto f = newCpu();
        f.*feature = false;
        require(chooseCpu(f).level == kCpuLevelAvx, "one part of x86-64-v3 missing: the version for older CPUs");
    }
    bool CpuFeatures::*const needed[] = {&CpuFeatures::sse3,   &CpuFeatures::ssse3, &CpuFeatures::sse41, &CpuFeatures::sse42,
                                         &CpuFeatures::popcnt, &CpuFeatures::cx16,  &CpuFeatures::lahf,  &CpuFeatures::avx};
    for (const auto feature : needed)
    {
        auto f = reportersCpu();
        f.*feature = false;
        const auto c = chooseCpu(f);
        require(c.level.empty() && c.note.empty() && contains(c.problem, "cannot run"), "less than the older version needs: refused");
    }
    auto noAvx = reportersCpu();
    noAvx.avx = false;
    require(contains(chooseCpu(noAvx).problem, "no AVX."), "the message names what is missing");
    auto off = newCpu();
    off.osSavesAvx = false;
    require(chooseCpu(off).level.empty() && contains(chooseCpu(off).problem, "switched off"), "AVX the system does not allow: refused");
    require(chooseCpu({}).level.empty(), "a CPU that reports nothing: refused");

    const auto here = chooseCpu(readCpu());
    std::cout << "this PC: " << (here.level.empty() ? here.problem : here.level) << "\n";
#if defined(__GNUC__) || defined(__clang__)
    __builtin_cpu_init();
    const bool avx2 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
                      __builtin_cpu_supports("fma");
    require((here.level == kCpuLevelV3) == avx2, "this PC's CPU: the compiler's own check agrees");
#endif
}

void put(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    write(path, std::vector<uint8_t>(text.begin(), text.end()));
}

// A release package in small: what the launcher looks for before it builds.
void package(const fs::path &root)
{
    put(root / "BUILD_ID", "056-test\n");
    put(root / "app" / "CMakeLists.txt", "app");
    put(root / "external" / "input", "source");
    put(root / "recomp" / "input", "source");
#ifdef _WIN32
    const std::string exe = ".exe";
    put(root / "tools" / "llvm-mingw" / "clang.exe", "tool");
#else
    const std::string exe;
    for (const char *tool : {"clang/bin/clang", "clang/bin/clang++", "cmake/bin/cmake", "ninja", "ffmpeg/include/libavcodec/avcodec.h"})
        put(root / "tools" / tool, "tool");
#endif
    put(root / "tools" / ("ps2_recomp" + exe), "tool");
}

void rebuild()
{
    const DiscSpec discs[] = {{"test disc", "test", kTestFiles}};
    const fs::path dir = fs::temp_directory_path() / scratchName("dw5xl_setup_cpu_test");
    fs::remove_all(dir);
    package(dir / "release");
    write(dir / "disc.iso", buildImage());
    SetupOptions o;
    o.root = dir / "release";
    o.dataDir = dir / "data";
    o.xlIso = dir / "disc.iso";
    o.discs = discs;
    o.releaseId = "056-test";
    o.usePersistentBuilder = true;
    std::vector<std::string> built;
    const auto run = [&](const std::string &level, bool works = true) {
        o.cpuLevel = level;
        o.cpuNote = level == kCpuLevelAvx ? "the line for the player" : "";
        SetupSteps s;
        s.generate = s.liftVu1 = [](const SetupOptions &, StepContext &, std::string &) { return true; };
        s.build = [&](const SetupOptions &options, StepContext &, fs::path &exe, std::string &error) {
            built.push_back(options.cpuLevel);
            exe = options.effectiveBuildDir() / "game";
            return works || (error = "boom", false);
        };
        SetupRun setup(o, s);
        setup.start();
        const bool finished = setup.wait();
        const auto status = setup.status();
        require(finished == works, "the run ends as it should: " + status.error);
        bool said = false;
        for (const auto &line : status.log)
            said |= line == "the line for the player";
        require(said == (level == kCpuLevelAvx), "setup says it for an older CPU, and only then");
    };
    const fs::path build = o.effectiveBuildDir();
    const auto ready = [&](const std::string &level) {
        std::string error;
        return buildReady(o.root, build, o.releaseId, error, level);
    };

    run(kCpuLevelV3);
    require(ready(kCpuLevelV3) && !ready(kCpuLevelAvx) && !ready(""), "built for a new CPU: ready there, and nowhere else");
    fs::remove(build / "cpu-level.record");
    require(ready(kCpuLevelV3) && !ready(kCpuLevelAvx), "a build from before 056 has no record: it is one for a new CPU, no rebuild");

    o.xlIso.clear(); // the data folder moved to a PC with an older CPU; the disc is not asked for
    run(kCpuLevelAvx);
    require(built == std::vector<std::string>{kCpuLevelV3, kCpuLevelAvx}, "one more build, for the older CPU");
    require(ready(kCpuLevelAvx) && !ready(kCpuLevelV3), "the next start there goes straight to the game");

    run(kCpuLevelV3, false); // back on the new CPU, and that build fails
    require(!ready(kCpuLevelV3) && !ready(kCpuLevelAvx), "a failed build is ready for no CPU");
    run(kCpuLevelV3);
    require(ready(kCpuLevelV3) && builtCpuLevel(build) == kCpuLevelV3, "and the next one that works is");
    fs::remove_all(dir);
}
} // namespace

int main(int argc, char **argv)
{
    try
    {
        if (argc > 1 && std::string(argv[1]) == "rebuild")
            rebuild();
        else
            choices();
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
    std::cout << "setup cpu: PASS\n";
    return 0;
}
