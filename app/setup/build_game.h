#pragma once
// Setup wizard step "compile the game" (issue 011): configures and builds app/ with CMake + Ninja from the
// generated code, with the same settings as the Linux build and CI. Windows: the bundled llvm-mingw toolchain.
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include "stage_timing.h"

namespace dw5xl::setup {

struct BuildTools
{
    std::filesystem::path cmake = "cmake";      // bundled cmake.exe on Windows
    std::filesystem::path ninja;                // empty: Ninja on PATH
    std::filesystem::path llvmMingwRoot;        // Windows: bundled llvm-mingw (empty on Linux)
    std::filesystem::path ffmpegArchive;        // Windows: bundled FFmpeg zip (empty: CMake downloads it)
    std::filesystem::path linuxToolchainRoot;   // Linux release: clang, libc++, sysroot and linker
    std::filesystem::path ffmpegRoot;           // Linux release: prebuilt include/ and lib/
};

// The CPU the game is compiled for (issue 056; DW5XL_CPU_LEVEL in app/cmake/Dw5xlPlatform.cmake). cpu_level.h picks it.
inline constexpr const char *kCpuLevelV3 = "x86-64-v3"; // AVX2: every PC until 056
inline constexpr const char *kCpuLevelAvx = "avx";      // older CPUs: x86-64-v2 with AVX

struct BuildProgress
{
    int done = 0, total = 0; // Ninja's [done/total]; total 0 while configuring
    std::string phase;       // "configure" / "build" / "link"
};

// The CMake arguments used to configure the game build (also used by the test and CI).
// `recompRoot`: where the generated code is (empty: the project's recomp/; a release: <data>/recomp).
// `version` (PAL or US) and `cpuLevel` are always given so that a build folder never keeps another setting.
std::vector<std::string> gameConfigureArgs(const std::filesystem::path &root, const std::filesystem::path &buildDir,
                                           const BuildTools &tools, const std::filesystem::path &recompRoot = {},
                                           const std::string &version = "PAL",
                                           const std::string &cpuLevel = kCpuLevelV3);

// A release in a new folder (a newer version unzipped elsewhere): CMake refuses a build folder configured for
// another source folder. If `buildDir` was configured for a different `sourceDir`, its CMake configuration
// (CMakeCache.txt, CMakeFiles/) is removed so the next configure starts fresh; compiled files stay. Returns true if
// it reset the configuration.
bool resetBuildIfMoved(const std::filesystem::path &buildDir, const std::filesystem::path &sourceDir);
std::string toolchainIdentity(const std::filesystem::path &root,const BuildTools &tools,std::string &error);

// Ninja's progress in a build log: the last "[done/total]" (0/0 if none yet).
BuildProgress parseNinjaProgress(const std::string &logText);

// Configures and builds the game (`dw5xl` target) in `buildDir`; the log goes to `logFile`. `progress` is called
// about twice a second while CMake runs. On success `executable` is the built game. Setting `cancel` stops the
// build (CMake, Ninja and the compilers).
bool buildGame(const std::filesystem::path &root, const std::filesystem::path &buildDir, const BuildTools &tools,
               const std::filesystem::path &logFile, const std::function<void(const BuildProgress &)> &progress,
               std::filesystem::path &executable, std::string &error, const std::atomic<bool> *cancel = nullptr,
               const std::filesystem::path &recompRoot = {}, ps2recomp::timing::Session *timing = nullptr,
               uint64_t timingParent = 0, const std::string &version = "PAL",
               const std::string &cpuLevel = kCpuLevelV3);

} // namespace dw5xl::setup
