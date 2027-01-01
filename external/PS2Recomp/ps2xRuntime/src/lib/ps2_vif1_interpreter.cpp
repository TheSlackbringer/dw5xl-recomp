#include <cstdlib>
#include <cstdio>
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include "runtime/ps2_device_queue.h"
#include "vif1_capture.h"
#include <algorithm>
#include <immintrin.h>
#include <cstring>

// UNPACK fast path switch (tests compare it with the general path).
bool g_vifUnpackFastPath = true;

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }

    void uploadMicroMemory(uint8_t *micro, uint32_t microSize, uint32_t address,
                           const uint8_t *data, uint32_t size)
    {
        const uint32_t firstSize = std::min(size, microSize - address);
        std::memcpy(micro + address, data, firstSize);
        if (firstSize < size)
            std::memcpy(micro, data + firstSize, size - firstSize);
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr =
                (static_cast<uint32_t>(imm) * 8u) & (PS2_VU0_CODE_SIZE - 1u);
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (sizeBytes - pos < mpgBytes)
                break;

            if (m_vu0Code)
            {
                uploadMicroMemory(m_vu0Code, PS2_VU0_CODE_SIZE, destAddr, data + pos, mpgBytes);
                markVU0CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;
    Vif1Capture::kick(*this, data, sizeBytes); // DW5XL-DEBUG: PS2X_VIF1_CAPTURE replay input

    const uint64_t parseTick = gs_regs.vsyncTick.load(std::memory_order_acquire);
    static const bool parseEnabled = std::getenv("PS2X_GIF_PARSE_TRACE") != nullptr;
    static const uint64_t parseFrom = std::getenv("PS2X_GIF_PARSE_FROM") ? std::strtoull(std::getenv("PS2X_GIF_PARSE_FROM"), nullptr, 0) : 2018u;
    static const uint64_t parseTo = std::getenv("PS2X_GIF_PARSE_TO") ? std::strtoull(std::getenv("PS2X_GIF_PARSE_TO"), nullptr, 0) : 2020u;
    const bool parseTrace = parseEnabled && parseTick >= parseFrom && parseTick <= parseTo;
    static bool vifRawDumped = false;
    if (parseTrace && !vifRawDumped && sizeBytes > 500000u && std::getenv("PS2X_VIF_PARSE_DUMP"))
    {
        if (FILE *vifDump = std::fopen(std::getenv("PS2X_VIF_PARSE_DUMP"), "wb"))
        {
            std::fwrite(data, 1, sizeBytes, vifDump);
            std::fclose(vifDump);
            vifRawDumped = true;
        }
    }
    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        ps2x::device::workerCheckpointVif1Input(pos);
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            // The rest of a DIRECT/DIRECTHL whose payload was cut off at the end of the previous
            // VIF1 transfer. The GIF keeps its PATH2 tag state, so the payload continues as-is.
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            if (parseTrace)
                std::fprintf(stderr, "[vif:continue] tick=%llu pos=%u bytes=%u pending=%u available=%u\n", static_cast<unsigned long long>(parseTick), pos, sizeBytes, m_vif1PendingPath2ImageQwc, availableQw);
            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, availableQw);
            submitGifPacket(GifPathId::Path2, data + pos, chunkQw * 16u, true, m_vif1PendingPath2DirectHl);

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            // VIFcode IMM holds the destination in 8-byte units, masked to the
            // VU1 micro-memory address space (PCSX2 vifCode_MPG: (code<<3)&0x3fff).
            uint32_t destAddr = (static_cast<uint32_t>(imm) & 0x7FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            static const bool mpgTrace = std::getenv("PS2X_MPG_TRACE") != nullptr; // DW5XL-DEBUG (read once: issue 025)
            if (mpgTrace)
            {
                std::fprintf(stderr, "[dw5xl:mpg] dest=0x%04x bytes=%u available=%u%s", destAddr, mpgBytes,
                             pos <= sizeBytes ? sizeBytes - pos : 0u, pos + mpgBytes > sizeBytes ? " TRUNCATED" : "");
                unsigned nops = 0;
                for (uint32_t k = 0; k + 8 <= mpgBytes && pos + k + 8 <= sizeBytes; k += 8)
                {
                    uint32_t lo, up;
                    std::memcpy(&lo, data + pos + k, 4);
                    std::memcpy(&up, data + pos + k + 4, 4);
                    nops += (lo == 0x8000033Cu) + (up == 0x000002FFu);
                }
                std::fprintf(stderr, " pos=%u before=", pos);
                for (uint32_t k = pos >= 64 ? pos - 64 : 0; k < pos; k += 4)
                {
                    uint32_t w;
                    std::memcpy(&w, data + k, 4);
                    std::fprintf(stderr, "%08x ", w);
                }
                std::fprintf(stderr, " nops=%u first=", nops);
                for (uint32_t k = 0; k < 32 && pos + k < sizeBytes; k += 4)
                {
                    uint32_t w;
                    std::memcpy(&w, data + pos + k, 4);
                    std::fprintf(stderr, "%08x ", w);
                }
                std::fprintf(stderr, "\n");
            }
            if (sizeBytes - pos < mpgBytes)
                break;

            if (m_vu1Code)
            {
                // Issue 025: games re-upload the same microcode many times per frame. Bytes that are already
                // there change nothing, so they must not invalidate the decode cache or the translation lookup.
                const uint32_t firstChunk = std::min(mpgBytes, PS2_VU1_CODE_SIZE - destAddr); // wraps at the end
                const bool same = std::memcmp(m_vu1Code + destAddr, data + pos, firstChunk) == 0 &&
                                  std::memcmp(m_vu1Code, data + pos + firstChunk, mpgBytes - firstChunk) == 0;
                if (!same)
                {
                    uploadMicroMemory(m_vu1Code, PS2_VU1_CODE_SIZE, destAddr, data + pos, mpgBytes);
                    markVU1CodeModified();
                }
            }
            pos += mpgBytes;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            const uint32_t requestedQw = qwCount;
            if (qwCount > availableQw)
                qwCount = availableQw;

            // A DIRECT only carries its own payload. A GIF IMAGE tag that announces more data than
            // this DIRECT holds is continued by the GIF's PATH2 state when the next DIRECT arrives;
            // the VIF must keep parsing VIFcodes after this payload (DW5XL sends per-macroblock
            // "DIRECTHL 6 (BITBLT + IMAGE tag)" then "DIRECTHL 64 (pixels)" through TTE tags).
            if (parseTrace)
                std::fprintf(stderr, "[vif:direct] tick=%llu cmd=%08x pos=%u bytes=%u requested=%u available=%u truncated=%d\n", static_cast<unsigned long long>(parseTick), cmd, pos, sizeBytes, requestedQw, availableQw, truncated);
            const bool directHl = (opcode == VIF_DIRECTHL);
            if (qwCount > 0)
                submitGifPacket(GifPathId::Path2, data + pos, qwCount * 16, true, directHl);

            pos += qwCount * 16;
            if (truncated)
            {
                // The rest of this DIRECT's payload arrives with the next VIF1 transfer.
                m_vif1PendingPath2ImageQwc = requestedQw - qwCount;
                m_vif1PendingPath2DirectHl = directHl;
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                ps2x::device::ProfileScope profile(ps2x::device::ProfilePart::VifUnpack);
                const uint8_t *srcBase = data + pos;
                // Fast path (issue 001) for what the game streams: V2/V3/V4-32 without
                // mask, MODE 0, no fill cycles. Same result as the general loop below
                // (app/tests/vif_unpack_fast_test.cpp compares both): every lane is the
                // raw source word (V2 writes v0 v1 v0 v1; V3 reads its 4th word from the
                // next vector, 0 past the end of the data), all four lanes written.
                if (g_vifUnpackFastPath && vl == 0u && vn >= 1u && !maskEnable && (vif1_regs.mode & 3u) == 0u && cl >= wl)
                {
                    const uint32_t available = sizeBytes - pos;
                    const uint32_t readWords = (vn == 1u) ? 2u : 4u;
                    // Vectors that can be read whole, 16 bytes at a time (V2: 8), without leaving the data.
                    const uint32_t whole = available < readWords * 4u ? 0u :
                        std::min(writeVectorCount, (available - readWords * 4u) / bytesPerVector + 1u);
                    uint32_t destVec = vuAddr; // goes on by 1, and over the CL - WL vectors a block skips
                    uint32_t writeIndex = 0u, inBlock = 0u;
                    if (vn == 3u && cl == wl && whole == writeVectorCount && vuAddr + writeVectorCount <= 0x400u)
                    {
                        // V4-32 in one piece: nearly everything the game sends.
                        uint8_t *dst = m_vu1Data + vuAddr * 16u;
                        const auto copy = [&](uint32_t vector)
                        {
                            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + vector * 16u),
                                             _mm_loadu_si128(reinterpret_cast<const __m128i *>(srcBase + vector * 16u)));
                        };
                        for (; writeIndex + 4u <= writeVectorCount; writeIndex += 4u)
                            copy(writeIndex), copy(writeIndex + 1u), copy(writeIndex + 2u), copy(writeIndex + 3u);
                        for (; writeIndex < writeVectorCount; ++writeIndex)
                            copy(writeIndex);
                    }
                    for (; writeIndex < whole; ++writeIndex)
                    {
                        const uint8_t *from = srcBase + writeIndex * bytesPerVector;
                        const __m128i words = vn == 1u ? _mm_shuffle_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(from)), 0x44)
                                                       : _mm_loadu_si128(reinterpret_cast<const __m128i *>(from));
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + (destVec & 0x3FFu) * 16u), words);
                        ++destVec;
                        if (++inBlock == wl)
                        {
                            inBlock = 0u;
                            destVec += cl - wl;
                        }
                    }
                    for (; writeIndex < writeVectorCount; ++writeIndex) // reads past the end of the data as 0
                    {
                        const uint32_t off = writeIndex * bytesPerVector;
                        uint32_t words[4] = {0u, 0u, 0u, 0u};
                        for (uint32_t c = 0; c < readWords; ++c)
                            if (off + c * 4u + 4u <= available)
                                std::memcpy(&words[c], srcBase + off + c * 4u, 4u);
                        if (vn == 1u)
                        {
                            words[2] = words[0];
                            words[3] = words[1];
                        }
                        std::memcpy(m_vu1Data + (destVec & 0x3FFu) * 16u, words, sizeof(words));
                        ++destVec;
                        if (++inBlock == wl)
                        {
                            inBlock = 0u;
                            destVec += cl - wl;
                        }
                    }
                    pos += totalBytes;
                    if (pos > sizeBytes)
                        break;
                    continue;
                }
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl <= 2u)
                    {
                        const uint32_t bytesPerComp = (vl == 0u) ? 4u : ((vl == 1u) ? 2u : 1u);
                        const uint32_t srcStride = static_cast<uint32_t>(srcVec - srcBase);
                        const uint32_t srcAvailable = sizeBytes - pos;
                        const auto readComp = [&](uint32_t c) -> uint32_t
                        {
                            const uint32_t off = srcStride + c * bytesPerComp;
                            if (off + bytesPerComp > srcAvailable)
                                return 0u;
                            if (vl == 0u)
                            {
                                uint32_t raw = 0;
                                std::memcpy(&raw, srcVec + c * bytesPerComp, sizeof(raw));
                                return raw;
                            }
                            if (vl == 1u)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * bytesPerComp, sizeof(raw));
                                return extend16(raw);
                            }
                            return extend8(srcVec[c]);
                        };

                        if (components == 1u)
                        {
                            const uint32_t scalar = readComp(0u);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else if (components == 2u)
                        {
                            // PCSX2 UNPACK_V2: the console writes v1v0v1v0 into
                            // x/y/z/w (the second pair is "indeterminate" but
                            // relied on by some games).
                            decompressed[0] = readComp(0u);
                            decompressed[1] = readComp(1u);
                            decompressed[2] = readComp(0u);
                            decompressed[3] = readComp(1u);
                        }
                        else
                        {
                            // PCSX2 uses the V4 unpack logic for V3 too; the 4th
                            // component reads into the following vector.
                            decompressed[0] = readComp(0u);
                            decompressed[1] = readComp(1u);
                            decompressed[2] = readComp(2u);
                            decompressed[3] = readComp(3u);
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: 16-bit 5:5:5:1 value, each component stored in bits
                        // 7:3 (W in bit 7). PCSX2 xUPK_V4_5; usn/MODE do not apply.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = (static_cast<uint32_t>(packed) & 0x001Fu) << 3;
                        decompressed[1] = (static_cast<uint32_t>(packed) & 0x03E0u) >> 2;
                        decompressed[2] = (static_cast<uint32_t>(packed) & 0x7C00u) >> 7;
                        decompressed[3] = (static_cast<uint32_t>(packed) & 0x8000u) >> 8;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                // STMOD MODE: 1 = offset (data+ROW), 2 = difference
                                // (data+ROW, ROW=result), 3 = set ROW to data.
                                if (canAdd)
                                {
                                    if (mode == 1u)
                                    {
                                        writeVal = writeVal + vif1_regs.row[field];
                                    }
                                    else if (mode == 2u)
                                    {
                                        writeVal = writeVal + vif1_regs.row[field];
                                        vif1_regs.row[field] = writeVal;
                                    }
                                    else if (mode == 3u)
                                    {
                                        vif1_regs.row[field] = writeVal;
                                    }
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}
