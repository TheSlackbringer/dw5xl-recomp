#pragma once
#include "install_state.h"
#include <string>

namespace dw5xl::setup {
enum class OriginalCheck { skipped, valid, unsupported };
struct OriginalReadiness {
    InstallState installed = InstallState::Missing;
    OriginalCheck check = OriginalCheck::skipped;
    double milliseconds = 0;
    bool allowed() const { return installed == InstallState::Installed && check == OriginalCheck::valid; }
};

// Every way DW5 reaches the port (wizard, Insert-disc, F10, --add-disc) is the same verified extraction,
// which leaves the install marker. Marker, file sizes and the executable's hash earn the unlock.
// The optional manifest/executable arguments let disc-free tests exercise the same checks.
// Player entry points always use the supported PAL DW5 manifest and executable below.
OriginalReadiness checkOriginal(const std::filesystem::path &data,
                                const DiscSpec &disc = kSupportedDiscs[1], const char *executable = "SLES_533.39");
// The US release (SLUS_212.99): the US Dynasty Warriors 5 disc (SLUS-21153) as a disc image the player keeps next to
// the game. Looked for, in order: PS2X_DW5_ISO (a file), then *.iso in the game folder, its parent, and <parent>/dw5.
// An image counts when its SYSTEM.CNF boots SLUS_211.53, that file is a PS2 executable, and (once kUsOriginalSha256
// is filled in) the executable's SHA-256 matches. Only the directory, SYSTEM.CNF and the executable are read.
struct UsOriginal {
    OriginalReadiness readiness;
    std::filesystem::path image;   // the image that was accepted, or the last one looked at
    std::string executableSha256;  // of SLUS_211.53 in that image (logged, so it can be pinned below)
    std::string note;              // why an image was not accepted
};
inline constexpr const char *kUsOriginalExecutable = "SLUS_211.53";
inline constexpr const char *kUsOriginalSha256 = ""; // empty: not pinned yet (serial + executable checks only)
UsOriginal checkUsOriginal(const std::filesystem::path &gameFolder);
// One image, for tests and for the search above.
UsOriginal checkUsOriginalImage(const std::filesystem::path &image);
} // namespace dw5xl::setup
