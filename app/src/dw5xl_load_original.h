#pragma once
#include "dw5xl_release.h"
#include "game_version.h"
#include <filesystem>

// The version this program was built for (DW5XL_RELEASE): its discs are the only ones it installs, plays and unlocks.
inline constexpr const dw5xl::setup::GameVersion &kThisVersion = dw5xl::palUs(&dw5xl::setup::kPalVersion, &dw5xl::setup::kUsVersion)[0];

// Called only by installed boot. Developer ELF runs never start a check or install the hook.
void dw5xlStartOriginalCheck(const std::filesystem::path &data);
