#include "emulator/core/iop_memory.h"
#include "emulator/core/iop_spu2.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <span>
#include <utility>
#include <vector>

namespace
{
    using namespace ps2x::iop::detail;

    constexpr uint32_t kSpu = 0x1F900000u;
    constexpr uint32_t kCore1 = 0x400u;

    bool expect(bool condition, std::string_view message)
    {
        if (condition)
            return true;
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }

    // Builds one ADPCM block; nibbles are given in playback order.
    std::vector<uint16_t> adpcmBlock(uint8_t shift, uint8_t filter, uint8_t flags, const std::vector<uint8_t> &nibbles)
    {
        std::vector<uint16_t> block(8u, 0u);
        block[0] = static_cast<uint16_t>((shift & 0x0Fu) | ((filter & 0x07u) << 4u) | (flags << 8u));
        for (size_t i = 0; i < 28u && i < nibbles.size(); ++i)
            block[1u + i / 4u] |= static_cast<uint16_t>((nibbles[i] & 0x0Fu) << ((i & 3u) * 4u));
        return block;
    }

    void writeSpuRam(IopMemory &memory, uint32_t core, uint32_t address, const std::vector<uint16_t> &words)
    {
        const uint32_t base = kSpu + core * kCore1;
        memory.write16(base + 0x1A8u, static_cast<uint16_t>(address >> 16u));
        memory.write16(base + 0x1AAu, static_cast<uint16_t>(address));
        for (const uint16_t word : words)
            memory.write16(base + 0x1ACu, word);
    }

    void setVolume(IopMemory &memory, uint32_t reg, uint16_t value)
    {
        memory.write16(kSpu + reg, value);
        memory.write16(kSpu + reg + 2u, value);
    }

    // DW5XL: the sound chip is ours (IopSpu2 renders on IOP cycles, hands PCM to a callback, calls back for its
    // interrupt and reads a transfer's memory at its start), so the scenarios reach it through this.
    class SoundChip
    {
    public:
        explicit SoundChip(IopMemory &memory) : m_memory(memory)
        {
            memory.spu2().setPcmCallback([this](std::span<const int16_t> samples)
                                         { m_pcm.insert(m_pcm.end(), samples.begin(), samples.end()); });
            memory.spu2().setIrqCallback([this] { ++m_interrupts; });
        }
        std::vector<int16_t> mix(uint32_t frames)
        {
            m_pcm.clear();
            m_memory.spu2().advance(static_cast<uint64_t>(frames) * IopSpu2::CyclesPerFrame);
            m_memory.spu2().flushPcm();
            return m_pcm;
        }
        [[nodiscard]] uint32_t takeInterrupts() { return std::exchange(m_interrupts, 0u); }

    private:
        IopMemory &m_memory;
        std::vector<int16_t> m_pcm;
        uint32_t m_interrupts = 0;
    };

    bool silent(const std::vector<int16_t> &samples)
    {
        return std::all_of(samples.begin(), samples.end(), [](int16_t sample) { return sample == 0; });
    }

    // Core 1 voice 0 plays a two-block one-shot sample at 1:1 pitch with a near-instant attack.
    void setupOneShotVoice(IopMemory &memory, uint32_t address)
    {
        std::vector<uint16_t> data = adpcmBlock(0u, 0u, 0u, std::vector<uint8_t>(28u, 7u));
        const std::vector<uint16_t> last = adpcmBlock(0u, 0u, 0x01u, std::vector<uint8_t>(28u, 7u));
        data.insert(data.end(), last.begin(), last.end());
        writeSpuRam(memory, 1u, address, data);

        const uint32_t voice = kSpu + kCore1;
        memory.write16(voice + 0x19Au, 0x8000u); // ATTR: core on
        memory.write16(voice + 0x00u, 0x3FFFu); // VOLL
        memory.write16(voice + 0x02u, 0x3FFFu); // VOLR
        memory.write16(voice + 0x04u, 0x1000u); // PITCH 1.0
        memory.write16(voice + 0x06u, 0x000Fu); // ADSR1: fastest linear attack, full sustain level
        memory.write16(voice + 0x08u, 0x1FC0u); // ADSR2: sustain held
        memory.write16(voice + 0x1C0u, static_cast<uint16_t>(address >> 16u));
        memory.write16(voice + 0x1C2u, static_cast<uint16_t>(address));
        memory.write16(voice + 0x188u, 1u); // VMIXL
        memory.write16(voice + 0x190u, 1u); // VMIXR
        memory.write16(voice + 0x198u, 0x0C00u); // MMIX: voices to dry out
        setVolume(memory, 0x788u, 0x3FFFu); // core 1 MVOL
    }

    bool testVoicePlaysAndEnds()
    {
        IopMemory memory;
        SoundChip chip(memory);
        setupOneShotVoice(memory, 0x5000u);
        memory.write16(kSpu + kCore1 + 0x1A0u, 1u); // KON voice 0

        std::vector<int16_t> out = chip.mix(40u);
        const int16_t peak = *std::max_element(out.begin(), out.end());
        if (!expect(peak > 0x3000, "a keyed-on voice should reach the DAC at close to its sample level") ||
            !expect(memory.read16(kSpu + kCore1 + 0x0Au) == 0x7FFFu, "ENVX should report the finished attack") ||
            !expect((memory.read16(kSpu + kCore1 + 0x340u) & 1u) == 0u, "ENDX must stay clear mid-sample"))
            return false;

        out = chip.mix(40u);
        if (!expect((memory.read16(kSpu + kCore1 + 0x340u) & 1u) != 0u, "ENDX should flag the voice after the loop-end block") ||
            !expect(memory.read16(kSpu + kCore1 + 0x0Au) == 0u, "a loop end without repeat silences the voice"))
            return false;
        out = chip.mix(16u);
        if (!expect(silent(out),
                    "a stopped voice must not keep sounding"))
            return false;

        // Core 0 voices reach the DAC only through core 1's external input.
        memory.write16(kSpu + kCore1 + 0x198u, 0x0000u);
        memory.write16(kSpu + kCore1 + 0x1A0u, 1u);
        out = chip.mix(20u);
        return expect(silent(out),
                      "MMIX gates the voice sum");
    }

    bool testVoiceIrqAndKeyOff()
    {
        IopMemory memory;
        SoundChip chip(memory);
        setupOneShotVoice(memory, 0x6000u);
        memory.write16(kSpu + kCore1 + 0x19Cu, 0u);
        memory.write16(kSpu + kCore1 + 0x19Eu, 0x6008u); // IRQA at the second block
        memory.write16(kSpu + kCore1 + 0x19Au, 0x8040u); // ATTR: core on, IRQ enabled
        memory.write16(kSpu + kCore1 + 0x1A0u, 1u);

        (void)chip.mix(20u);
        if (!expect(chip.takeInterrupts() == 0u, "the IRQ must wait for the voice to reach IRQA"))
            return false;
        (void)chip.mix(20u);
        if (!expect(chip.takeInterrupts() == 1u, "reading the IRQA block should raise the SPU2 interrupt") ||
            !expect(memory.read16(kSpu + 0x7C2u) == 8u, "IRQINFO should name core 1") ||
            !expect(memory.read16(kSpu + 0x7C2u) == 8u, "reading IRQINFO leaves it (DW5XL)"))
            return false;
        memory.write16(kSpu + kCore1 + 0x19Au, 0x8000u);
        if (!expect(memory.read16(kSpu + 0x7C2u) == 0u, "IRQINFO clears when the core's interrupt is switched off"))
            return false;

        // Key off releases instead of cutting.
        memory.write16(kSpu + kCore1 + 0x08u, 0x1FC0u | 0x000Au);
        memory.write16(kSpu + kCore1 + 0x1A0u, 1u);
        (void)chip.mix(10u);
        memory.write16(kSpu + kCore1 + 0x1A4u, 1u);
        (void)chip.mix(1u);
        const uint16_t released = memory.read16(kSpu + kCore1 + 0x0Au);
        return expect(released > 0u && released < 0x7FFFu, "KOFF should start a gradual release");
    }

    bool testDmaWritesSoundRam()
    {
        IopMemory memory;
        std::vector<uint8_t> payload(256u);
        for (size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<uint8_t>(i * 3u);
        if (!expect(memory.writeRam(0x40000u, payload.data(), payload.size()), "test payload should fit in IOP RAM"))
            return false;

        memory.write16(kSpu + 0x1A8u, 0x0001u);
        memory.write16(kSpu + 0x1AAu, 0x2345u); // TSA 0x12345
        memory.write32(0x1F8010C0u, 0x40000u); // ch4 MADR
        memory.write32(0x1F8010C4u, (4u << 16u) | 16u); // 4 blocks of 16 words
        memory.write32(0x1F8010C8u, 0x01000201u); // to SPU, start

        const auto irq = memory.takeDmaStart();
        const uint16_t advanced = memory.read16(kSpu + 0x1AAu);
        memory.completeSoundDma(0x24);
        std::vector<uint8_t> back(256u);
        memory.write16(kSpu + 0x1A8u, 0x0001u);
        memory.write16(kSpu + 0x1AAu, 0x2345u);
        memory.write32(0x1F8010C0u, 0x48000u);
        memory.write32(0x1F8010C4u, (4u << 16u) | 16u);
        memory.write32(0x1F8010C8u, 0x01000200u); // from SPU, start
        return expect(irq && irq->irq == 0x24, "a finished voice transfer should raise the channel 4 IRQ") &&
               expect(memory.readRam(0x48000u, back.data(), back.size()) && back == payload,
                      "DMA should land at TSA and copy the whole BCR size") &&
               expect(advanced == 0x23C5u, "TSA should advance past the transfer");
    }

    bool testAutoDmaStreamsPcm()
    {
        IopMemory memory;
        SoundChip chip(memory);
        // Two 256-frame blocks: left at +1000, right at -1000.
        std::vector<int16_t> pcm(1024u);
        for (size_t block = 0; block < 2u; ++block)
            for (size_t i = 0; i < 256u; ++i)
            {
                pcm[block * 512u + i] = 1000;
                pcm[block * 512u + 256u + i] = -1000;
            }
        if (!expect(memory.writeRam(0x50000u, pcm.data(), pcm.size() * 2u), "PCM should fit in IOP RAM"))
            return false;

        memory.write16(kSpu + 0x19Au, 0x8000u); // both cores on
        memory.write16(kSpu + kCore1 + 0x19Au, 0x8000u);
        memory.write16(kSpu + 0x1B0u, 1u); // core 0 ADMAS
        memory.write16(kSpu + 0x198u, 0x00C0u); // core 0 MMIX: sound data input to dry out
        memory.write16(kSpu + kCore1 + 0x198u, 0x000Cu); // core 1 MMIX: core 0 to dry out
        setVolume(memory, 0x760u, 0x3FFFu); // core 0 MVOL
        setVolume(memory, 0x76Cu, 0x7FFFu); // core 0 BVOL, plain signed 16-bit unlike MVOL
        setVolume(memory, 0x788u, 0x3FFFu); // core 1 MVOL
        setVolume(memory, 0x790u, 0x7FFFu); // core 1 AVOL

        memory.write32(0x1F8010C0u, 0x50000u);
        memory.write32(0x1F8010C4u, (32u << 16u) | 16u); // 2048 bytes
        memory.write32(0x1F8010C8u, 0x01000201u);
        const auto start = memory.takeDmaStart();
        if (!expect(start && start->irq == 0x24 && start->delayCycles == 256u * IopSpu2::CyclesPerFrame,
                    "AutoDMA must not complete before playback drains it") ||
            !expect((memory.read32(0x1F8010C8u) & 0x01000000u) != 0u, "CHCR should stay busy while streaming"))
            return false;

        std::vector<int16_t> out = chip.mix(256u);
        if (!expect(out[0] > 900 && out[1] < -900 && out[510] > 900 && out[511] < -900,
                    "streamed PCM should reach both channels through core 1"))
            return false;
        out = chip.mix(256u);
        if (!expect(out[0] > 900 && out[511] < -900, "the second block follows the first"))
            return false;
        memory.completeSoundDma(0x24);
        if (!expect((memory.read32(0x1F8010C8u) & 0x01000000u) == 0u, "CHCR should go idle after the last block"))
            return false;

        if (!expect(silent(chip.mix(256u)), "an idle AutoDMA input plays silence"))
            return false;

        // Clearing STR mid-stream aborts it.
        memory.write32(0x1F8010C0u, 0x50000u);
        memory.write32(0x1F8010C4u, (32u << 16u) | 16u);
        memory.write32(0x1F8010C8u, 0x01000201u);
        (void)chip.mix(256u);
        memory.write32(0x1F8010C8u, 0x00000201u);
        (void)chip.mix(256u);
        return expect(!memory.soundDmaActive(0x24), "an aborted AutoDMA must not complete") &&
               expect(silent(chip.mix(256u)), "an aborted AutoDMA must stop feeding the mix");
    }
}

int main()
{
    if (!testVoicePlaysAndEnds() || !testVoiceIrqAndKeyOff() || !testDmaWritesSoundRam() ||
        !testAutoDmaStreamsPcm())
        return EXIT_FAILURE;
    std::cout << "ps2xIOP SPU2 tests passed\n";
    return EXIT_SUCCESS;
}
