#pragma once
#include "install_state.h"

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
// The game passes the DW5 disc of its own version; disc-free tests pass a synthetic one.
OriginalReadiness checkOriginal(const std::filesystem::path &data,
                                const DiscSpec &disc, const char *executable);
} // namespace dw5xl::setup
