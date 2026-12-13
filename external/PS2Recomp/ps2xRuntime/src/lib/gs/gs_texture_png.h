// SPDX-License-Identifier: GPL-3.0-only
// DW5XL: PNG files for texture dumps and replacements (raylib, kept apart from Vulkan/Windows headers).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ps2x::gs {
bool loadPngRgba8(const std::string &path, std::vector<uint8_t> &rgba, int &width, int &height);
bool savePngRgba8(const std::string &path, const uint32_t *rgba, int width, int height);
}
