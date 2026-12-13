// SPDX-License-Identifier: GPL-3.0-only
#include "gs_texture_png.h"

#include "raylib.h"

#include <cstring>

namespace ps2x::gs {

bool loadPngRgba8(const std::string &path, std::vector<uint8_t> &rgba, int &width, int &height)
{
    Image img = LoadImage(path.c_str());
    if (!img.data || img.width <= 0 || img.height <= 0)
        return false;
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    width = img.width;
    height = img.height;
    rgba.resize(size_t(width) * size_t(height) * 4u);
    std::memcpy(rgba.data(), img.data, rgba.size());
    UnloadImage(img);
    return true;
}

bool savePngRgba8(const std::string &path, const uint32_t *rgba, int width, int height)
{
    Image img{const_cast<uint32_t *>(rgba), width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    return ExportImage(img, path.c_str());
}

} // namespace ps2x::gs
