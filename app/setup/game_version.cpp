#include "game_version.h"
#include "install_state.h"

namespace dw5xl::setup {
namespace fs = std::filesystem;

const GameVersion *versionOf(const DiscSpec *disc, std::span<const GameVersion> versions)
{
    for (const auto &version : versions)
        for (const auto &candidate : version.discs)
            if (disc == &candidate)
                return &version;
    return nullptr;
}

const GameVersion *installedVersion(const fs::path &dataDir, std::span<const GameVersion> versions)
{
    for (const auto &version : versions)
        if (installState(dataDir, version.discs[0]) != InstallState::Missing)
            return &version;
    // No marker: files copied by hand (developer tree) or by a copy that stopped. The main program names the version.
    std::error_code ec;
    for (const auto &version : versions)
        if (fs::exists(dataDir / version.profiles[0].input, ec))
            return &version;
    return nullptr;
}

const DiscSpec *identifyAnyDisc(const IsoImage &iso, std::string &error, std::span<const GameVersion> versions)
{
    for (const auto &version : versions)
        for (const auto &disc : version.discs)
            if (identifyDisc(iso, std::span<const DiscSpec>(&disc, 1), error))
                return &disc;
    return nullptr;
}

std::string versionConflict(const GameVersion *installed, const GameVersion &wanted)
{
    if (!installed || installed == &wanted)
        return {};
    return std::string("the ") + installed->name + " version is installed here and this is a " + wanted.name +
           " disc. One install holds one version; for both, start with another data folder (DW5XL_DATA_DIR)";
}

} // namespace dw5xl::setup
