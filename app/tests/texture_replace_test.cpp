// DW5XL: the texture replacement module's GS memory copy and PCSX2-style names (no GPU, no game data).
#include "gs_texture_replace.h"

#include <cstdio>
#include <cstring>
#include <vector>

using ps2x::gs::GSTextureReplacer;
using ps2x::gs::TextureName;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static GSTransferCommand upload(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    GSTransferCommand c{};
    c.bitbltbuf.dbp = dbp; c.bitbltbuf.dbw = uint8_t(dbw); c.bitbltbuf.dpsm = uint8_t(dpsm);
    c.trxpos.dsax = uint16_t(x); c.trxpos.dsay = uint16_t(y);
    c.trxreg.rrw = uint16_t(w); c.trxreg.rrh = uint16_t(h);
    c.direction = 0;
    return c;
}

static uint64_t tex0(uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t tw, uint32_t th, uint32_t cbp = 0, uint32_t cpsm = 0)
{
    return tbp | (uint64_t(tbw) << 14) | (uint64_t(psm) << 20) | (uint64_t(tw) << 26) | (uint64_t(th) << 30) |
           (uint64_t(cbp) << 37) | (uint64_t(cpsm) << 51);
}

int main()
{
    // names: PCSX2's file name forms, both ways
    {
        TextureName n{0x1234abcdull, 0, 0x00004d93u}, back;
        CHECK(GSTextureReplacer::fileName(n) == "1234abcd-00004d93.png");
        CHECK(GSTextureReplacer::parseFileName("1234abcd-00004d93.png", back) && back == n);
        TextureName p{0xffeeddccbbaa9988ull, 0x0102030405060708ull, 0x00002513u};
        CHECK(GSTextureReplacer::fileName(p) == "ffeeddccbbaa9988-102030405060708-00002513.png");
        CHECK(GSTextureReplacer::parseFileName(GSTextureReplacer::fileName(p), back) && back == p);
        CHECK(!GSTextureReplacer::parseFileName("1234abcd-r64x64-00004d93.png", back));   // region names: not used
        CHECK(!GSTextureReplacer::parseFileName("1234abcd-00004d93-mip1.png", back));
    }

    // an 8-bit texture (32x32 at block 0x1000, width 1) with a 256-colour CT32 palette (at block 0x2000)
    auto r = GSTextureReplacer::createForTest();
    std::vector<uint8_t> blank(4u << 20, 0);
    r->memory().reset(blank.data());
    std::vector<uint8_t> indices(32 * 32);
    for (size_t i = 0; i < indices.size(); ++i) indices[i] = uint8_t((i * 7u + i / 32u) & 0xFF);
    r->memory().beginTransfer(upload(0x1000, 2, 0x13, 0, 0, 32, 32));
    r->memory().upload(indices.data(), uint32_t(indices.size()));
    // the palette as games upload it: a 16x16 CT32 block in CSM1 order (entries 8-15 and 16-23 swapped per 32)
    std::vector<uint32_t> palette(256), stored(256);
    for (uint32_t i = 0; i < 256; ++i) palette[i] = 0x80000000u | (i * 0x010203u);
    for (uint32_t i = 0; i < 256; ++i)
    {
        const uint32_t p = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
        stored[p] = palette[i];
    }
    r->memory().beginTransfer(upload(0x2000, 1, 0x00, 0, 0, 16, 16));
    r->memory().upload(reinterpret_cast<const uint8_t *>(stored.data()), 256 * 4);

    TextureName n;
    std::vector<uint32_t> rgba;
    const uint64_t t8 = tex0(0x1000, 2, 0x13, 5, 5, 0x2000, 0x00);
    CHECK(r->name(t8, 0, n, &rgba));
    CHECK(n.clutHash != 0 && n.bits == (0x13u | (5u << 6) | (5u << 10)));
    bool same = rgba.size() == indices.size();
    for (size_t i = 0; same && i < indices.size(); ++i) same = rgba[i] == palette[indices[i]];
    CHECK(same);   // texels come back through the swizzle and the palette in index order
    TextureName again;
    CHECK(r->name(t8, 0x12345678ull, again) && again == n);   // TEXA is not part of an indexed texture's name

    // the same texels elsewhere in memory: the same name (content, not place)
    r->memory().beginTransfer(upload(0x1400, 2, 0x13, 0, 0, 32, 32));
    r->memory().upload(indices.data(), uint32_t(indices.size()));
    CHECK(r->name(tex0(0x1400, 2, 0x13, 5, 5, 0x2000, 0x00), 0, again) && again == n);
    // a different palette: same TEX0 hash, other CLUT hash
    stored[5] ^= 1u;
    r->memory().beginTransfer(upload(0x2000, 1, 0x00, 0, 0, 16, 16));
    r->memory().upload(reinterpret_cast<const uint8_t *>(stored.data()), 256 * 4);
    CHECK(r->name(t8, 0, again) && again.tex0Hash == n.tex0Hash && again.clutHash != n.clutHash);

    // 16-bit texels: expanded with TEXA (alpha TA0/TA1, AEM zeroes a fully zero colour), TEXA in the name
    {
        const uint16_t px[16 * 8] = {0x0000, 0x8000, 0x001F, 0x7C00};
        r->memory().beginTransfer(upload(0x3000, 1, 0x02, 0, 0, 16, 8));
        r->memory().upload(reinterpret_cast<const uint8_t *>(px), sizeof(px));
        const uint64_t texa = 0x40u | (1ull << 15) | (0x7Full << 32);
        CHECK(r->name(tex0(0x3000, 1, 0x02, 4, 3), texa, n, &rgba));
        CHECK(rgba[0] == 0x00000000u);           // zero colour, AEM: transparent
        CHECK(rgba[1] == 0x7F000000u);           // top bit: TA1
        CHECK(rgba[2] == 0x400000F8u);           // red, TA0
        CHECK(rgba[3] == 0x40F80000u);           // blue
        CHECK((n.bits >> 15) == (0x40u | (1u << 8) | (0x7Fu << 9)));
    }

    // memory the GS draws into is unknown until the game uploads there again
    {
        GSDrawState s{};
        s.context.frame.fbp = 0x1000 / 32; s.context.frame.fbw = 2; s.context.frame.psm = 0;
        s.context.scissor.x1 = 31; s.context.scissor.y1 = 31;
        s.context.zbuf.zmask = true;
        r->memory().noteDraw(s);
        CHECK(!r->name(t8, 0, again));
        r->memory().beginTransfer(upload(0x1000, 2, 0x13, 0, 0, 32, 32));
        r->memory().upload(indices.data(), uint32_t(indices.size()));
        CHECK(r->name(t8, 0, again));
    }

    if (failures) return 1;
    std::printf("texture_replace: all checks passed\n");
    return 0;
}
