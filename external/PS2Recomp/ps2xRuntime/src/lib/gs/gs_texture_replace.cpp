// SPDX-License-Identifier: GPL-3.0-only
// DW5XL: texture dumping and replacement with PCSX2's texture names (see gs_texture_replace.h).
#include "gs_texture_replace.h"

#include "ps2_runtime.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "device.hpp"
#include "gs_texture_png.h"

#define XXH_INLINE_ALL
#include "third_party/xxhash.h"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>

namespace ps2x::gs {
namespace {

enum Psm : uint32_t
{
    CT32 = 0x00, CT24 = 0x01, CT16 = 0x02, CT16S = 0x0A, T8 = 0x13, T4 = 0x14, T8H = 0x1B, T4HL = 0x24, T4HH = 0x2C,
    Z32 = 0x30, Z24 = 0x31, Z16 = 0x32, Z16S = 0x3A,
};

struct Format
{
    uint32_t bsx = 8, bsy = 8;   // block size in texels
    uint32_t pw = 64, ph = 32;   // page size in texels
    uint32_t bits = 32;          // transfer bits per pixel
    uint32_t pal = 0;            // palette entries (indexed formats)
    bool fullMask = true;        // PCSX2 fmsk == 0xFFFFFFFF: hashed as raw blocks
    bool expandsWithTexa = false; // PCSX2 psm.fmt 24/16-bit: TEXA is part of the name
    bool supported = false;
};

Format format(uint32_t psm)
{
    Format f;
    switch (psm)
    {
    case CT32: f.supported = true; break;
    case CT24: f.supported = true; f.bits = 24; f.fullMask = false; f.expandsWithTexa = true; break;
    case CT16: case CT16S: f.supported = true; f.bsx = 16; f.ph = 64; f.bits = 16; f.fullMask = false; f.expandsWithTexa = true; break;
    case T8: f.supported = true; f.bsx = 16; f.bsy = 16; f.pw = 128; f.ph = 64; f.bits = 8; f.pal = 256; break;
    case T4: f.supported = true; f.bsx = 32; f.bsy = 16; f.pw = 128; f.ph = 128; f.bits = 4; f.pal = 16; break;
    case T8H: f.supported = true; f.bits = 8; f.pal = 256; f.fullMask = false; break;
    case T4HL: case T4HH: f.supported = true; f.bits = 4; f.pal = 16; f.fullMask = false; break;
    case Z32: f.bits = 32; break;
    case Z24: f.bits = 24; break;
    case Z16: case Z16S: f.bsx = 16; f.ph = 64; f.bits = 16; break;
    default: f.bits = 0; break;
    }
    return f;
}

constexpr uint32_t kMask = GSMemoryShadow::kBytes - 1u;

// PCSX2 GSClut::Expand16 / GSBlock::ExpandBlock16: 5 bits per channel shifted up, alpha TA1 with the top bit set,
// else TA0, and with AEM a fully zero colour gets alpha 0.
uint32_t expand16(uint32_t c, uint32_t ta0, bool aem, uint32_t ta1)
{
    const uint32_t rgb = ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19);
    uint32_t a = (c & 0x8000u) ? ta1 : ta0;
    if (aem && (c & 0xFFFFu) == 0u) a = 0u;
    return rgb | (a << 24);
}
uint32_t expand24(uint32_t c, uint32_t ta0, bool aem)
{
    const uint32_t rgb = c & 0xFFFFFFu;
    return rgb | ((aem && rgb == 0u) ? 0u : ta0 << 24);
}

std::string lower(std::string s)
{
    for (char &c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------
GSMemoryShadow::GSMemoryShadow() : m_mem(kBytes, 0), m_unknown(kBlocks, 1) {}

void GSMemoryShadow::reset(const uint8_t *vram)
{
    if (vram) std::memcpy(m_mem.data(), vram, kBytes);
    std::fill(m_unknown.begin(), m_unknown.end(), vram ? 0 : 1);
    m_pending.clear();
    m_lastTarget = m_lastZ = ~0ull;
}

uint32_t GSMemoryShadow::blockAddress(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
{
    switch (psm)
    {
    case CT16: return GSPSMCT16::addrPSMCT16(bp, bw, x, y) & kMask & ~0xFFu;
    case CT16S: return GSPSMCT16::addrPSMCT16S(bp, bw, x, y) & kMask & ~0xFFu;
    case T8: return GSPSMT8::addrPSMT8(bp, bw, x, y) & kMask & ~0xFFu;
    case T4: return (GSPSMT4::addrPSMT4(bp, bw, x, y) >> 1) & kMask & ~0xFFu;
    default: return GSPSMCT32::addrPSMCT32(bp, bw, x, y) & kMask & ~0xFFu;
    }
}

uint32_t GSMemoryShadow::read(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) const
{
    const uint8_t *m = m_mem.data();
    auto rd32 = [&](uint32_t a) { uint32_t v; std::memcpy(&v, m + (a & kMask & ~3u), 4); return v; };
    auto rd16 = [&](uint32_t a) { uint16_t v; std::memcpy(&v, m + (a & kMask & ~1u), 2); return uint32_t(v); };
    switch (psm)
    {
    case CT32: return rd32(GSPSMCT32::addrPSMCT32(bp, bw, x, y));
    case CT24: return rd32(GSPSMCT32::addrPSMCT32(bp, bw, x, y)) & 0xFFFFFFu;
    case CT16: return rd16(GSPSMCT16::addrPSMCT16(bp, bw, x, y));
    case CT16S: return rd16(GSPSMCT16::addrPSMCT16S(bp, bw, x, y));
    case T8: return m[GSPSMT8::addrPSMT8(bp, bw, x, y) & kMask];
    case T4:
    {
        const uint32_t a = GSPSMT4::addrPSMT4(bp, bw, x, y);
        return (m[(a >> 1) & kMask] >> ((a & 1u) * 4u)) & 0xFu;
    }
    case T8H: return rd32(GSPSMCT32::addrPSMCT32(bp, bw, x, y)) >> 24;
    case T4HL: return (rd32(GSPSMCT32::addrPSMCT32(bp, bw, x, y)) >> 24) & 0xFu;
    case T4HH: return rd32(GSPSMCT32::addrPSMCT32(bp, bw, x, y)) >> 28;
    default: return 0;
    }
}

void GSMemoryShadow::write(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v)
{
    uint8_t *m = m_mem.data();
    auto wr = [&](uint32_t a, const void *src, size_t n) { std::memcpy(m + (a & kMask), src, n); };
    switch (psm)
    {
    case CT32: wr(GSPSMCT32::addrPSMCT32(bp, bw, x, y), &v, 4); break;
    case CT24: wr(GSPSMCT32::addrPSMCT32(bp, bw, x, y), &v, 3); break;
    case CT16: { const uint16_t h = uint16_t(v); wr(GSPSMCT16::addrPSMCT16(bp, bw, x, y), &h, 2); break; }
    case CT16S: { const uint16_t h = uint16_t(v); wr(GSPSMCT16::addrPSMCT16S(bp, bw, x, y), &h, 2); break; }
    case T8: m[GSPSMT8::addrPSMT8(bp, bw, x, y) & kMask] = uint8_t(v); break;
    case T4:
    {
        const uint32_t a = GSPSMT4::addrPSMT4(bp, bw, x, y);
        uint8_t &b = m[(a >> 1) & kMask];
        b = (a & 1u) ? uint8_t((b & 0x0Fu) | (v << 4)) : uint8_t((b & 0xF0u) | (v & 0xFu));
        break;
    }
    case T8H: m[(GSPSMCT32::addrPSMCT32(bp, bw, x, y) + 3u) & kMask] = uint8_t(v); break;
    case T4HL: { uint8_t &b = m[(GSPSMCT32::addrPSMCT32(bp, bw, x, y) + 3u) & kMask]; b = uint8_t((b & 0xF0u) | (v & 0xFu)); break; }
    case T4HH: { uint8_t &b = m[(GSPSMCT32::addrPSMCT32(bp, bw, x, y) + 3u) & kMask]; b = uint8_t((b & 0x0Fu) | (v << 4)); break; }
    default: break;
    }
}

void GSMemoryShadow::markRect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool dirty)
{
    // Page granular: covers every format's own block arrangement inside a page.
    const Format f = format(psm);
    const uint32_t pagesPerRow = std::max(1u, (bw * 64u) / f.pw);
    for (uint32_t py = y0 / f.ph; py <= y1 / f.ph; ++py)
        for (uint32_t px = x0 / f.pw; px <= x1 / f.pw; ++px)
        {
            const uint32_t page = (bp / 32u + py * pagesPerRow + px) % (kBlocks / 32u);
            std::fill_n(m_unknown.begin() + page * 32u, 32u, uint8_t(dirty ? 1 : 0));
        }
}

void GSMemoryShadow::beginTransfer(const GSTransferCommand &c)
{
    m_transfer = c;
    m_pending.clear();
    if (c.direction == 2) localCopy(c);
}

void GSMemoryShadow::upload(const uint8_t *data, uint32_t bytes)
{
    if (m_transfer.direction != 0 || !data) return;
    const auto &b = m_transfer.bitbltbuf;
    const Format f = format(b.dpsm);
    const uint32_t w = m_transfer.trxreg.rrw, h = m_transfer.trxreg.rrh;
    if (!f.bits || !w || !h) return;
    m_pending.insert(m_pending.end(), data, data + bytes);
    const uint64_t total = uint64_t(w) * h;
    if (uint64_t(m_pending.size()) * 8u < total * f.bits) return;   // the whole image first
    const uint32_t x0 = m_transfer.trxpos.dsax, y0 = m_transfer.trxpos.dsay;
    if (!f.supported)
    {
        markRect(b.dpsm, b.dbp, b.dbw, x0, y0, x0 + w - 1u, y0 + h - 1u, true);   // Z formats: not texture data
    }
    else
    {
        const uint8_t *s = m_pending.data();
        for (uint64_t i = 0; i < total; ++i)
        {
            uint32_t v = 0;
            switch (f.bits)
            {
            case 32: std::memcpy(&v, s + i * 4u, 4); break;
            case 24: v = s[i * 3u] | (s[i * 3u + 1u] << 8) | (s[i * 3u + 2u] << 16); break;
            case 16: v = s[i * 2u] | (s[i * 2u + 1u] << 8); break;
            case 8: v = s[i]; break;
            case 4: v = (s[i >> 1] >> ((i & 1u) * 4u)) & 0xFu; break;
            }
            const uint32_t x = x0 + uint32_t(i % w), y = y0 + uint32_t(i / w);
            write(b.dpsm, b.dbp, b.dbw, x, y, v);
            m_unknown[blockAddress(b.dpsm == T8H || b.dpsm == T4HL || b.dpsm == T4HH || b.dpsm == CT24 ? CT32 : b.dpsm,
                                   b.dbp, b.dbw, x, y) >> 8] = 0;
        }
    }
    m_pending.clear();
    m_transfer.direction = 3;
}

void GSMemoryShadow::localCopy(const GSTransferCommand &c)
{
    const auto &b = c.bitbltbuf;
    const uint32_t w = c.trxreg.rrw, h = c.trxreg.rrh;
    if (!w || !h) return;
    const uint32_t sx = c.trxpos.ssax, sy = c.trxpos.ssay, dx = c.trxpos.dsax, dy = c.trxpos.dsay;
    const Format fs = format(b.spsm), fd = format(b.dpsm);
    if (!fs.supported || !fd.supported)
    {
        markRect(b.dpsm, b.dbp, b.dbw, dx, dy, dx + w - 1u, dy + h - 1u, true);
        return;
    }
    bool sourceKnown = true;
    for (uint32_t y = 0; y < h && sourceKnown; y += fs.bsy)
        for (uint32_t x = 0; x < w && sourceKnown; x += fs.bsx)
            sourceKnown = !m_unknown[blockAddress(b.spsm, b.sbp, b.sbw, sx + x, sy + y) >> 8];
    std::vector<uint32_t> tmp(size_t(w) * h);   // copy through a buffer: source and destination may overlap
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) tmp[size_t(y) * w + x] = read(b.spsm, b.sbp, b.sbw, sx + x, sy + y);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) write(b.dpsm, b.dbp, b.dbw, dx + x, dy + y, tmp[size_t(y) * w + x]);
    markRect(b.dpsm, b.dbp, b.dbw, dx, dy, dx + w - 1u, dy + h - 1u, !sourceKnown);
}

void GSMemoryShadow::noteDraw(const GSDrawState &s)
{
    const auto &c = s.context;
    const uint64_t target = uint64_t(c.frame.fbp) | (uint64_t(c.frame.fbw) << 9) | (uint64_t(c.frame.psm) << 15) |
                            (uint64_t(c.scissor.x1) << 21) | (uint64_t(c.scissor.y1) << 32) | (uint64_t(c.frame.fbmsk == ~0u) << 43);
    if (target != m_lastTarget)
    {
        m_lastTarget = target;
        if (c.frame.fbmsk != 0xFFFFFFFFu)
            markRect(c.frame.psm, c.frame.fbp * 32u, c.frame.fbw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1, true);
    }
    const uint64_t z = uint64_t(c.zbuf.zbp) | (uint64_t(c.zbuf.psm) << 9) | (uint64_t(c.frame.fbw) << 15) |
                       (uint64_t(c.scissor.x1) << 21) | (uint64_t(c.scissor.y1) << 32) | (uint64_t(c.zbuf.zmask) << 43);
    if (!c.zbuf.zmask && z != m_lastZ)
    {
        m_lastZ = z;
        markRect(c.zbuf.psm | 0x30u, c.zbuf.zbp * 32u, c.frame.fbw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1, true);
    }
}

bool GSMemoryShadow::known(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t w, uint32_t h) const
{
    const Format f = format(psm == T8H || psm == T4HL || psm == T4HH || psm == CT24 ? CT32 : psm);
    for (uint32_t y = 0; y < h; y += f.bsy)
        for (uint32_t x = 0; x < w; x += f.bsx)
            if (m_unknown[blockAddress(psm, bp, bw, x, y) >> 8]) return false;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
std::unique_ptr<GSTextureReplacer> GSTextureReplacer::createFromEnvironment()
{
    namespace fs = std::filesystem;
    const auto &io = PS2Runtime::getIoPaths();
    // PCSX2 folder names: the serial with a dash, e.g. SLUS_212.99 -> SLUS-21299.
    std::string serial = fs::path(io.elfPath).filename().string();
    for (char &c : serial) c = char(std::toupper(static_cast<unsigned char>(c)));
    serial.erase(std::remove(serial.begin(), serial.end(), '.'), serial.end());
    std::replace(serial.begin(), serial.end(), '_', '-');
    const char *root = std::getenv("PS2X_TEXTURES");
    const fs::path base = (root && *root) ? fs::path(root) : io.elfDirectory / "textures";
    const fs::path folder = base / serial;
    const char *dumpEnv = std::getenv("PS2X_TEXTURE_DUMP");
    const bool dump = dumpEnv && *dumpEnv && *dumpEnv != '0';
    std::error_code ec;
    const bool replace = fs::is_directory(folder / "replacements", ec);
    if (!dump && !replace)
        return nullptr;
    std::unique_ptr<GSTextureReplacer> r(new GSTextureReplacer(folder / "replacements", folder / "dumps", dump));
    r->scan();
    std::fprintf(stderr, "[gs:textures] %s: %zu replacement textures%s\n", folder.string().c_str(), r->m_files.size(),
                 dump ? ", dumping new textures" : "");
    if (!dump && r->m_files.empty())
        return nullptr;
    return r;
}

GSTextureReplacer::GSTextureReplacer(std::filesystem::path replacements, std::filesystem::path dumps, bool dump)
    : m_replacements(std::move(replacements)), m_dumps(std::move(dumps)), m_dump(dump)
{
    if (m_dump)
    {
        std::error_code ec;
        std::filesystem::create_directories(m_dumps, ec);
    }
}

void GSTextureReplacer::scan()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(m_replacements, ec)) return;
    size_t skipped = 0;
    for (auto it = fs::recursive_directory_iterator(m_replacements, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        if (!it->is_regular_file(ec)) continue;
        TextureName n;
        if (lower(it->path().extension().string()) == ".png" && parseFileName(it->path().filename().string(), n))
            m_files.emplace(n, it->path());
        else
            ++skipped;
    }
    if (skipped)
        std::fprintf(stderr, "[gs:textures] %zu files not used (only whole-texture PNG replacements are supported: no "
                             "DDS, region or mip-level files yet)\n", skipped);
}

std::string GSTextureReplacer::fileName(const TextureName &n)
{
    char buf[96];
    if (n.clutHash)
        std::snprintf(buf, sizeof(buf), "%" PRIx64 "-%" PRIx64 "-%08x.png", n.tex0Hash, n.clutHash, n.bits);
    else
        std::snprintf(buf, sizeof(buf), "%" PRIx64 "-%08x.png", n.tex0Hash, n.bits);
    return buf;
}

bool GSTextureReplacer::parseFileName(const std::string &file, TextureName &out)
{
    // PCSX2's TEXTURE_FILENAME_FORMAT_STRING / _CLUT_FORMAT_STRING; region ("-r") and mip ("-mip") names are not used.
    const std::string name = lower(file.substr(0, file.find('.')));
    if (name.find("-r") != std::string::npos || name.find("-mip") != std::string::npos) return false;
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t pos; (pos = name.find('-', start)) != std::string::npos; start = pos + 1) parts.push_back(name.substr(start, pos - start));
    parts.push_back(name.substr(start));
    const auto hex = [](const std::string &s, uint64_t &v, size_t maxDigits) {
        if (s.empty() || s.size() > maxDigits) return false;
        for (char c : s) if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        v = std::strtoull(s.c_str(), nullptr, 16);
        return true;
    };
    uint64_t a = 0, b = 0, bits = 0;
    if (parts.size() == 2 && hex(parts[0], a, 16) && parts[1].size() == 8 && hex(parts[1], bits, 8))
    {
        out = {a, 0, uint32_t(bits)};
        return true;
    }
    if (parts.size() == 3 && hex(parts[0], a, 16) && hex(parts[1], b, 16) && parts[2].size() == 8 && hex(parts[2], bits, 8))
    {
        out = {a, b, uint32_t(bits)};
        return true;
    }
    return false;
}

bool GSTextureReplacer::name(uint64_t tex0, uint64_t texa, TextureName &out, std::vector<uint32_t> *rgba) const
{
    const uint32_t tbp = uint32_t(tex0 & 0x3FFFu), tbw = uint32_t((tex0 >> 14) & 0x3Fu), psm = uint32_t((tex0 >> 20) & 0x3Fu);
    const uint32_t twl = uint32_t((tex0 >> 26) & 0xFu), thl = uint32_t((tex0 >> 30) & 0xFu);
    const uint32_t cbp = uint32_t((tex0 >> 37) & 0x3FFFu), cpsm = uint32_t((tex0 >> 51) & 0xFu), csm = uint32_t((tex0 >> 55) & 1u);
    const uint32_t ta0 = uint32_t(texa & 0xFFu), ta1 = uint32_t((texa >> 32) & 0xFFu);
    const bool aem = ((texa >> 15) & 1u) != 0;
    const Format f = format(psm);
    if (!f.supported || twl > 10 || thl > 10) return false;
    const uint32_t tw = 1u << twl, th = 1u << thl;
    if (!m_memory.known(psm, tbp, tbw, tw, th)) return false;

    // the palette, 32-bit, in index order (PCSX2 GSClut::Read32 -> m_buff32)
    std::vector<uint32_t> pal;
    if (f.pal)
    {
        if (csm != 0 || (cpsm != CT32 && cpsm != CT16 && cpsm != CT16S)) return false;   // CSM2: not used
        const bool wide = f.pal == 256;
        if (!m_memory.known(cpsm, cbp, 1, 16, wide ? 16 : 2)) return false;
        pal.resize(f.pal);
        for (uint32_t i = 0; i < f.pal; ++i)
        {
            uint32_t x, y;
            if (wide)
            {
                const uint32_t p = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);   // CSM1: bits 3 and 4 swap
                x = p & 15u;
                y = p >> 4;
            }
            else
            {
                x = i & 7u;
                y = i >> 3;
            }
            const uint32_t c = m_memory.read(cpsm, cbp, 1, x, y);
            pal[i] = cpsm == CT32 ? c : expand16(c, ta0, aem, ta1);
        }
    }

    XXH3_state_t st;
    XXH3_64bits_reset(&st);
    const bool raw = f.fullMask && tw >= f.bsx && th >= f.bsy;
    if (raw)
    {
        // whole GS blocks in block order (PCSX2: blocks of the texture rectangle, rows of blocks)
        for (uint32_t y = 0; y < th; y += f.bsy)
            for (uint32_t x = 0; x < tw; x += f.bsx)
                XXH3_64bits_update(&st, m_memory.data() + GSMemoryShadow::blockAddress(psm, tbp, tbw, x, y), 256u);
    }
    else
    {
        // expanded texels, row by row: indices as bytes, other formats as RGBA8 with TEXA
        std::vector<uint8_t> row(size_t(tw) * (f.pal ? 1u : 4u));
        for (uint32_t y = 0; y < th; ++y)
        {
            for (uint32_t x = 0; x < tw; ++x)
            {
                const uint32_t v = m_memory.read(psm, tbp, tbw, x, y);
                if (f.pal)
                    row[x] = uint8_t(v);
                else
                {
                    const uint32_t c = psm == CT32 ? v : psm == CT24 ? expand24(v, ta0, aem) : expand16(v, ta0, aem, ta1);
                    std::memcpy(&row[size_t(x) * 4u], &c, 4);
                }
            }
            XXH3_64bits_update(&st, row.data(), row.size());
        }
    }
    out.tex0Hash = XXH3_64bits_digest(&st);
    out.clutHash = f.pal ? XXH3_64bits(pal.data(), pal.size() * 4u) : 0u;
    out.bits = psm | (twl << 6) | (thl << 10);
    if (f.expandsWithTexa) out.bits |= (ta0 << 15) | (uint32_t(aem) << 23) | (ta1 << 24);

    if (rgba)
    {
        rgba->resize(size_t(tw) * th);
        for (uint32_t y = 0; y < th; ++y)
            for (uint32_t x = 0; x < tw; ++x)
            {
                const uint32_t v = m_memory.read(psm, tbp, tbw, x, y);
                (*rgba)[size_t(y) * tw + x] = f.pal ? pal[v & (f.pal - 1u)]
                                            : psm == CT32 ? v : psm == CT24 ? expand24(v, ta0, aem) : expand16(v, ta0, aem, ta1);
            }
    }
    return true;
}

Vulkan::ImageHandle GSTextureReplacer::load(Vulkan::Device &device, const std::filesystem::path &file)
{
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!loadPngRgba8(file.string(), rgba, w, h))
    {
        std::fprintf(stderr, "[gs:textures] cannot read %s\n", file.string().c_str());
        return {};
    }
    auto info = Vulkan::ImageCreateInfo::immutable_2d_image(unsigned(w), unsigned(h), VK_FORMAT_R8G8B8A8_UNORM);
    info.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;   // ParallelGS::GSInterface::kReplacementImageUsage
    Vulkan::ImageInitialData initial = {};
    initial.data = rgba.data();
    return device.create_image(info, &initial);
}

Vulkan::ImageHandle GSTextureReplacer::lookup(Vulkan::Device &device, uint64_t tex0, uint64_t texa)
{
    ++m_lookups;
    TextureName n;
    if (!name(tex0, texa, n)) return {};
    if (m_dump && m_dumped.insert(n).second)
    {
        std::vector<uint32_t> rgba;
        if (name(tex0, texa, n, &rgba))
        {
            const uint32_t tw = 1u << ((tex0 >> 26) & 0xFu), th = 1u << ((tex0 >> 30) & 0xFu);
            const auto path = m_dumps / fileName(n);
            std::error_code ec;
            if (!std::filesystem::exists(path, ec) && !savePngRgba8(path.string(), rgba.data(), int(tw), int(th)))
                std::fprintf(stderr, "[gs:textures] cannot write %s\n", path.string().c_str());
        }
    }
    const auto file = m_files.find(n);
    if (file == m_files.end() || m_failed.count(n)) return {};
    auto loaded = m_loaded.find(n);
    if (loaded == m_loaded.end())
    {
        Vulkan::ImageHandle image = load(device, file->second);
        if (!image)
        {
            m_failed.insert(n);
            return {};
        }
        loaded = m_loaded.emplace(n, std::move(image)).first;
        std::fprintf(stderr, "[gs:textures] replaced %s (%ux%u)\n", file->second.filename().string().c_str(),
                     loaded->second->get_width(), loaded->second->get_height());
    }
    ++m_hits;
    return loaded->second;
}

} // namespace ps2x::gs
