#pragma once
// The versions of the game the setup can build (issue 068): PAL and US. A version is its two discs, the recompiler
// profiles of its code and the option its build is configured with. The XL disc decides it; there is no setting.
// Each version has its own folder for its game files, saves, code and build, so both can be installed side by side:
// PAL in the player data folder itself, as it always was, US in "us" below it.
#include "codegen.h"
#include "disc_setup.h"

#include <filesystem>
#include <span>
#include <string>

namespace dw5xl::setup {

struct GameVersion
{
    const char *name;                         // also the value of the build option DW5XL_RELEASE
    std::span<const DiscSpec> discs;          // [0] Xtreme Legends, [1] Dynasty Warriors 5 (for Load Original)
    std::span<const CodegenProfile> profiles; // [0] is the main program
    const char *recompFolder;                 // generated VU and IOP code goes below it, relative to the data folder
    const char *dataFolder;                   // this version's data folder, relative to the player data folder
};

// The names are also in the install marker (install_state.cpp): changing one asks those players for the disc again.
inline constexpr DiscSpec kPalDiscs[] = {
    {"Dynasty Warriors 5 Xtreme Legends (PAL)", "dw5xl", kDw5xlPal},
    {"Dynasty Warriors 5 (PAL, for Load Original)", "dw5", kDw5Pal},
};
inline constexpr DiscSpec kUsDiscs[] = {
    {"Dynasty Warriors 5 Xtreme Legends (US)", "dw5xl", kDw5xlUs},
    {"Dynasty Warriors 5 (US, for Load Original)", "dw5", kDw5Us},
};
inline constexpr GameVersion kGameVersions[] = {
    {"PAL", kPalDiscs, kCodegenProfiles, "recomp/dw5xl", ""},
    {"US", kUsDiscs, kCodegenProfilesUs, "recomp/dw5xl_us", "us"},
};
inline constexpr const GameVersion &kPalVersion = kGameVersions[0];
inline constexpr const GameVersion &kUsVersion = kGameVersions[1];

// The version `disc` (one of the discs of `versions`) belongs to; nullptr for another disc.
const GameVersion *versionOf(const DiscSpec *disc, std::span<const GameVersion> versions = kGameVersions);

// Where a version keeps everything it has, below the player data folder.
std::filesystem::path versionDataDir(const std::filesystem::path &playerDir, const GameVersion &version);

// True when this version's XL files are installed and complete in its folder.
bool versionInstalled(const std::filesystem::path &playerDir, const GameVersion &version);

// The game's Discs window asks for the launcher's version window at the next start: a file in the player data folder.
bool requestVersionChoice(const std::filesystem::path &playerDir);
bool takeVersionChoiceRequest(const std::filesystem::path &playerDir); // true once per request

// The version whose XL disc was copied into the data folder, complete or not; nullptr when there is none.
const GameVersion *installedVersion(const std::filesystem::path &dataDir,
                                    std::span<const GameVersion> versions = kGameVersions);

// Which disc of any of `versions` the image is; nullptr and the reason in `error` for another one.
const DiscSpec *identifyAnyDisc(const IsoImage &iso, std::string &error,
                                std::span<const GameVersion> versions = kGameVersions);

// Why `wanted` cannot go into a folder that holds `installed`; empty when it can.
std::string versionConflict(const GameVersion *installed, const GameVersion &wanted);

} // namespace dw5xl::setup
