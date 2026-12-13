// SPDX-License-Identifier: GPL-3.0-only
// DW5XL: texture dumping and replacement for the Vulkan GS, with PCSX2's texture names.
//
// A texture is named like PCSX2 names it (GSTextureCache::HashCacheKey / GSTextureReplacements):
//   <TEX0 hash>-<bits>.png               textures without a palette
//   <TEX0 hash>-<CLUT hash>-<bits>.png    palette textures
// where the TEX0 hash is XXH3-64 over the texture's GS memory (whole blocks for 32-bit and 8/4-bit indexed formats;
// the expanded texels for 24/16-bit, 8H/4HL/4HH and textures smaller than a block), the CLUT hash is XXH3-64 over
// the 16 or 256 palette colours expanded to 32 bits, and bits packs PSM, TW, TH and (16/24-bit only) TEXA. So a
// texture pack made with PCSX2 for the same disc can be used as it is, and our dumps can be edited with the same tools.
//
// The GPU renderer keeps GS memory on the GPU, so this keeps its own copy of what the game uploads (image
// transfers and local copies). Memory the GS draws into is marked unknown: textures that read it (render targets
// used as textures) are left alone, as PCSX2 does.
//
// Folders (PCSX2's layout): <textures>/<SERIAL>/replacements (searched recursively) and <textures>/<SERIAL>/dumps,
// <textures> = PS2X_TEXTURES or "textures" next to the game files, SERIAL like "SLUS-21299". PS2X_TEXTURE_DUMP=1
// writes every new texture. Only PNG replacements of whole, single-level textures are used for now.
#pragma once

#include "runtime/gs/gs_types.h"
#include "image.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Vulkan { class Device; }

namespace ps2x::gs {

struct TextureName
{
    uint64_t tex0Hash = 0;
    uint64_t clutHash = 0;   // 0 without a palette
    uint32_t bits = 0;       // PSM:6 TW:4 TH:4 (unused:1) TA0:8 AEM:1 TA1:8
    bool operator==(const TextureName &o) const { return tex0Hash == o.tex0Hash && clutHash == o.clutHash && bits == o.bits; }
};
struct TextureNameHash
{
    size_t operator()(const TextureName &n) const { return size_t(n.tex0Hash ^ (n.clutHash * 31u) ^ (uint64_t(n.bits) << 7)); }
};

// The GS memory of the textures, as the game uploaded it.
class GSMemoryShadow
{
public:
    static constexpr uint32_t kBytes = 4u << 20;
    static constexpr uint32_t kBlocks = kBytes / 256u;

    GSMemoryShadow();
    void reset(const uint8_t *vram);                       // all of memory known (start, loaded state)
    void beginTransfer(const GSTransferCommand &c);
    void upload(const uint8_t *data, uint32_t bytes);      // host -> local image data, in order
    void localCopy(const GSTransferCommand &c);            // local -> local
    void noteDraw(const GSDrawState &s);                   // marks the render target (and Z) unknown

    // Texel access in a format, at (x, y) of a buffer (base block, width in 64-texel units).
    uint32_t read(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) const;
    void write(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    // Byte address of the block holding (x, y), and whether all blocks of a rectangle are known.
    static uint32_t blockAddress(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y);
    bool known(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t w, uint32_t h) const;
    const uint8_t *data() const { return m_mem.data(); }

private:
    void markRect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool dirty);
    std::vector<uint8_t> m_mem;
    std::vector<uint8_t> m_unknown;    // per 256-byte block: 1 = written by the GS (not by the game's uploads)
    GSTransferCommand m_transfer{};
    std::vector<uint8_t> m_pending;    // image bytes of the current transfer
    uint64_t m_lastTarget = ~0ull, m_lastZ = ~0ull;
};

class GSTextureReplacer
{
public:
    // nullptr when neither replacements nor dumping are wanted (no cost then).
    static std::unique_ptr<GSTextureReplacer> createFromEnvironment();
    // For tests: a replacer over the given folders (nothing scanned, nothing written).
    static std::unique_ptr<GSTextureReplacer> createForTest()
    {
        return std::unique_ptr<GSTextureReplacer>(new GSTextureReplacer({}, {}, false));
    }

    GSMemoryShadow &memory() { return m_memory; }

    // TEX0 / TEXA register bits of a texture about to be decoded -> its replacement image, or null.
    Vulkan::ImageHandle lookup(Vulkan::Device &device, uint64_t tex0, uint64_t texa);

    // Exposed for tests: the PCSX2 name of a texture in the shadowed memory (false: unsupported or unknown memory).
    bool name(uint64_t tex0, uint64_t texa, TextureName &out, std::vector<uint32_t> *rgba = nullptr) const;
    static std::string fileName(const TextureName &n);
    static bool parseFileName(const std::string &file, TextureName &out);

private:
    GSTextureReplacer(std::filesystem::path replacements, std::filesystem::path dumps, bool dump);
    void scan();
    Vulkan::ImageHandle load(Vulkan::Device &device, const std::filesystem::path &file);

    GSMemoryShadow m_memory;
    std::filesystem::path m_replacements, m_dumps;
    bool m_dump = false;
    std::unordered_map<TextureName, std::filesystem::path, TextureNameHash> m_files;
    std::unordered_map<TextureName, Vulkan::ImageHandle, TextureNameHash> m_loaded;
    std::unordered_set<TextureName, TextureNameHash> m_dumped, m_failed;
    uint64_t m_lookups = 0, m_hits = 0;
};

} // namespace ps2x::gs
