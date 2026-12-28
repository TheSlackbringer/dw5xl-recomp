#include "ps2x/state_archive.h"
#include <vector>
#include <cstdio>
#include "iop_memory.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;
        constexpr uint32_t kDmaSio2InChcr = 0x1F801548u;
        constexpr uint32_t kDmaSio2OutChcr = 0x1F801558u;
        constexpr int kDmaSio2InIrq = 0x2C;
        constexpr int kDmaSio2OutIrq = 0x2D;
        constexpr uint64_t kSio2TransferCycles = 64u;

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStarts.clear();
        m_sio2.reset();
        m_sio2Used = false;
        m_spu2.reset();
        clearNativeCode();
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        return address & 0x1FFFFFFFu;
    }

    uint8_t IopMemory::read8Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (m_hwReplay)
            return static_cast<uint8_t>(replayRead(address, 1u));
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        if (m_sio2Connected && phys == IopSio2::kDataOut)
            return m_sio2.readData();
        if (phys >= Spu2Base && phys < Spu2Base + 0x800u)
            return static_cast<uint8_t>(m_spu2.read16((phys - Spu2Base) & ~1u) >> ((phys & 1u) * 8u));
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (m_hwReplay && phys + 1u >= RamSize)
            return static_cast<uint16_t>(replayRead(address, 2u));
        if ((phys & 1u) == 0u && phys >= Spu2Base && phys < Spu2Base + 0x800u)
            return m_spu2.read16(phys - Spu2Base);
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if (m_hwReplay && (phys & 3u) == 0u)
            return replayRead(address, 4u);
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8Slow(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            noteRamWrite(phys, sizeof(value));
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (m_hwReplay)
        {
            replayWrite(address, 1u, value);
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        if (m_sio2Connected && phys == IopSio2::kDataIn)
        {
            m_sio2Used = true;
            m_sio2.writeData(value);
            return;
        }
        if (phys >= Spu2Base && phys < Spu2Base + 0x800u)
        {
            const uint32_t offset = (phys - Spu2Base) & ~1u;
            const uint32_t shift = (phys & 1u) * 8u;
            const uint16_t previous = m_spu2.read16(offset);
            m_spu2.write16(offset, static_cast<uint16_t>((previous & ~(0xFFu << shift)) | (value << shift)));
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16Slow(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (m_hwReplay && phys + 1u >= RamSize)
        {
            replayWrite(address, 2u, value);
            return;
        }
        if ((phys & 1u) == 0u && phys >= Spu2Base && phys < Spu2Base + 0x800u)
        {
            m_spu2.write16(phys - Spu2Base, value);
            return;
        }
        if (phys + 1u < RamSize)
        {
            noteRamWrite(phys, sizeof(value));
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32Slow(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            noteRamWrite(phys, sizeof(value));
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if (m_hwReplay && (phys & 3u) == 0u)
        {
            replayWrite(address, 4u, value);
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            noteRamWrite(phys, size);
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            noteRamWrite(phys, size);
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
        // Issue 009 v4.5: every RAM write passes here; one over translated code is noted.
        if (m_writeLog && size != 0u)
            m_writeLog->emplace_back(address, static_cast<uint32_t>(size));
        if (size != 0u && !m_nativeCodeWritten)
            for (uint32_t word = address >> 2u, last = static_cast<uint32_t>((address + size - 1u) >> 2u); word <= last; ++word)
                if ((m_nativeCodeWords[word >> 5u] >> (word & 31u)) & 1u)
                {
                    m_nativeCodeWritten = true;
                    break;
                }
    }

    uint32_t IopMemory::replayRead(uint32_t address, uint32_t size) const noexcept
    {
        HwReplay &r = *m_hwReplay;
        if (!r.records || r.next >= r.records->size())
        {
            r.mismatch = true;
            return 0u;
        }
        const HwAccess &a = (*r.records)[r.next++];
        if (a.write || a.address != address || a.size != size || (r.cycle && *r.cycle != a.cycle))
            r.mismatch = true;
        return a.value;
    }

    void IopMemory::replayWrite(uint32_t address, uint32_t size, uint32_t value) noexcept
    {
        HwReplay &r = *m_hwReplay;
        if (!r.records || r.next >= r.records->size())
        {
            r.mismatch = true;
            return;
        }
        const HwAccess &a = (*r.records)[r.next++];
        if (!a.write || a.address != address || a.size != size || a.value != value || (r.cycle && *r.cycle != a.cycle))
            r.mismatch = true;
    }

    void IopMemory::markNativeCode(uint32_t address, uint32_t size, bool native) noexcept
    {
        const uint32_t phys = physicalAddress(address);
        if (phys >= RamSize || size == 0u)
            return;
        const uint32_t last = (std::min<uint32_t>(phys + size, RamSize) - 1u) >> 2u;
        for (uint32_t word = phys >> 2u; word <= last; ++word)
        {
            if (native)
                m_nativeCodeWords[word >> 5u] |= 1u << (word & 31u);
            else
                m_nativeCodeWords[word >> 5u] &= ~(1u << (word & 31u));
        }
    }

    void IopMemory::clearNativeCode() noexcept
    {
        std::fill(m_nativeCodeWords.begin(), m_nativeCodeWords.end(), 0u);
        m_nativeCodeWritten = false;
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        if (address >= Spu2Base && address < Spu2Base + 0x800u)
            return m_spu2.read16(address - Spu2Base) |
                   (static_cast<uint32_t>(m_spu2.read16(address - Spu2Base + 2u)) << 16u);
        if (m_sio2Connected && IopSio2::contains(address))
            return m_sio2.read32(address);
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return 0u;
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        if (address >= Spu2Base && address < Spu2Base + 0x800u)
        {
            m_spu2.write16(address - Spu2Base, static_cast<uint16_t>(value));
            m_spu2.write16(address - Spu2Base + 2u, static_cast<uint16_t>(value >> 16u));
            return;
        }
        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        if (m_sio2Connected && IopSio2::contains(address))
        {
            writeSio2(address, value);
            return;
        }

        if ((address == kDmaSpu0Chcr || address == kDmaSpu1Chcr) && !(value & kDmaStart))
        {
            const auto previous = m_hardware.find(address);
            if (previous != m_hardware.end() && (previous->second & kDmaStart))
                m_spu2.cancelDma(address == kDmaSpu1Chcr ? 1u : 0u);
        }
        m_hardware[address] = value;
        if (m_sio2Connected && (address == kDmaSio2InChcr || address == kDmaSio2OutChcr))
        {
            runSio2Dma(address, value);
            return;
        }
        if ((address != kDmaSpu0Chcr && address != kDmaSpu1Chcr) || (value & kDmaStart) == 0u)
            return;

        const bool secondCore = address == kDmaSpu1Chcr;
        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        const uint32_t madrAddress = address - 2u * sizeof(uint32_t);
        uint32_t blockControl = 0u;
        if (const auto current = m_hardware.find(blockControlAddress); current != m_hardware.end())
            blockControl = current->second;
        uint32_t madr = 0u;
        if (const auto current = m_hardware.find(madrAddress); current != m_hardware.end())
            madr = current->second;
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;
        const uint32_t ramAddress = madr & (RamSize - 1u);
        // DMA addresses name IOP RAM, not EE memory. Reject an overrun rather
        // than reading past RAM into host memory; legal transfers wrap SPU RAM.
        const uint32_t availableWords = (RamSize - ramAddress) / 4u;
        const uint32_t copiedWords = static_cast<uint32_t>(std::min<uint64_t>(transferWords, availableWords));
        if ((value & 1u) == 0u)
            noteRamWrite(ramAddress, static_cast<size_t>(copiedWords) * 4u);
        m_spu2.dmaTransfer(secondCore ? 1u : 0u, (value & 1u) != 0u,
                           m_ram.data() + ramAddress, copiedWords);
        if ((value & 1u) == 0u)
            markOwned(ramAddress, static_cast<size_t>(copiedWords) * 4u);
        m_hardware[madrAddress] = (ramAddress + copiedWords * 4u) & (RamSize - 1u);
        queueInterrupt(secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
                       m_spu2.dmaCompletionCycles(secondCore ? 1u : 0u, copiedWords));
    }

    void IopMemory::queueInterrupt(int irq, uint64_t delayCycles)
    {
        m_dmaStarts.push_back(DmaStart{irq, delayCycles});
    }

    void IopMemory::completeSoundDma(int irq)
    {
        if (irq == kDmaSpu0Irq || irq == kDmaSpu1Irq)
        {
            m_hardware[irq == kDmaSpu1Irq ? kDmaSpu1Chcr : kDmaSpu0Chcr] &= ~kDmaStart;
            m_spu2.completeDma(irq == kDmaSpu1Irq ? 1u : 0u);
        }
    }

    bool IopMemory::isSoundDma(int irq) noexcept
    {
        return irq == kDmaSpu0Irq || irq == kDmaSpu1Irq;
    }

    bool IopMemory::soundDmaActive(int irq) const
    {
        if (!isSoundDma(irq))
            return false;
        const auto current = m_hardware.find(irq == kDmaSpu1Irq ? kDmaSpu1Chcr : kDmaSpu0Chcr);
        return current != m_hardware.end() && (current->second & kDmaStart) != 0u;
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        if (m_dmaStarts.empty())
            return std::nullopt;
        const DmaStart result = m_dmaStarts.front();
        m_dmaStarts.pop_front();
        return result;
    }

    bool IopMemory::attachMemoryCard(size_t port, const std::string &path)
    {
        m_sio2.card(port).attach(path);
        return true;
    }

    void IopMemory::writeSio2(uint32_t address, uint32_t value)
    {
        m_sio2Used = true;
        m_sio2.write32(address, value);
        if (m_sio2.takeInterrupt())
            queueInterrupt(IopSio2::kIrq, kSio2TransferCycles);
    }

    void IopMemory::runSio2Dma(uint32_t chcrAddress, uint32_t chcr)
    {
        if ((chcr & kDmaStart) == 0u)
            return;
        const uint32_t madrAddress = chcrAddress - 8u;
        const uint32_t bcr = readHardware32(chcrAddress - 4u);
        uint32_t madr = readHardware32(madrAddress) & 0x1FFFFFu;
        const size_t blockSize = static_cast<size_t>(bcr & 0xFFFFu) * 4u;
        const size_t size = blockSize * std::max<uint32_t>(bcr >> 16u, 1u);
        if (madr + size <= RamSize)
        {
            if (chcrAddress == kDmaSio2InChcr)
            {
                m_sio2.dmaIn(m_ram.data() + madr, size, blockSize);
            }
            else
            {
                noteRamWrite(madr, size);
                m_sio2.dmaOut(m_ram.data() + madr, size);
                markOwned(madr, size);
            }
            madr += static_cast<uint32_t>(size);
        }
        m_hardware[madrAddress] = madr;
        m_hardware[chcrAddress] = chcr & ~kDmaStart;
        queueInterrupt(chcrAddress == kDmaSio2InChcr ? kDmaSio2InIrq : kDmaSio2OutIrq, std::max<uint64_t>(size / 4u, 64u));
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        uint32_t address = 0u;
        if (fixed)
        {
            address = *fixed;
            if (address < HeapBase || address > HeapLimit || size > HeapLimit - address)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
        }
        else
        {
            address = firstFit(HeapPreferred, size, alignment);
            if (address == 0u)
                address = firstFit(HeapBase, size, alignment);
            if (address == 0u)
            {
                std::fprintf(stderr, "[iop:mem] allocate(0x%x) failed: heap exhausted (%zu blocks live)\n",
                             size, m_allocations.size());
                return 0u;
            }
        }
        reserve(address, size);
        return address;
    }

    uint32_t IopMemory::allocateModule(uint32_t size, uint32_t alignment)
    {
        size = alignUp(std::max(size, 1u), 16u);
        const uint32_t address = firstFit(HeapBase, size, std::max<uint32_t>(alignment, 4u));
        if (address != 0u)
            reserve(address, size);
        return address;
    }

    // First fit over address-ordered blocks, so freed IRX staging buffers are reused like sysmem does. 0: none.
    uint32_t IopMemory::firstFit(uint32_t from, uint32_t size, uint32_t alignment) const
    {
        uint32_t address = alignUp(from, alignment);
        for (const auto &block : m_allocations)
        {
            if (address < block.address && size <= block.address - address)
                break;
            address = std::max(address, alignUp(block.address + block.size, alignment));
        }
        return address > HeapLimit || size > HeapLimit - address ? 0u : address;
    }

    void IopMemory::reserve(uint32_t address, uint32_t size)
    {
        const auto position = std::lower_bound(m_allocations.begin(), m_allocations.end(), address,
                                               [](const Allocation &block, uint32_t value)
                                               { return block.address < value; });
        m_allocations.insert(position, {address, size});
        noteRamWrite(address, size);
        markOwned(address, size);
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        uint32_t largest = 0u;
        uint32_t cursor = HeapBase;
        for (const auto &block : m_allocations)
        {
            if (block.address > cursor)
                largest = std::max(largest, block.address - cursor);
            cursor = std::max(cursor, block.address + block.size);
        }
        return cursor < HeapLimit ? std::max(largest, HeapLimit - cursor) : largest;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }
}

// DW5XL (issue 027): save states.
namespace ps2x::iop::detail
{
    void IopMemory::serializeState(ps2x::StateArchive &a)
    {
        a.tag("IMEM");
        a.vector(m_ram);
        a.vector(m_owned);
        a.vector(m_scratch);
        a.podMap(m_hardware);
        a.vector(m_allocations);
        if (a.loading())
            std::sort(m_allocations.begin(), m_allocations.end(),
                      [](const Allocation &x, const Allocation &y) { return x.address < y.address; });
        uint32_t heapEnd = HeapPreferred; // a field of the state format that nothing reads any more
        for (const Allocation &block : m_allocations)
            heapEnd = std::max(heapEnd, block.address + block.size);
        a.value(heapEnd);
        a.value(m_interruptStatus);
        a.value(m_interruptMask);
        a.value(m_interruptControl);
        if (a.saving() && (m_dmaStarts.size() > 1u || m_sio2Used))
            throw ps2x::StateError("IOP DMA in progress, or its memory card port is in use (not part of a state)");
        bool hasDma = !m_dmaStarts.empty();
        DmaStart dma;
        std::memset(&dma, 0, sizeof(dma)); // its padding too: the same state always gives the same bytes
        if (hasDma)
        {
            dma.irq = m_dmaStarts.front().irq;
            dma.delayCycles = m_dmaStarts.front().delayCycles;
        }
        a.value(hasDma);
        a.value(dma);
        if (a.loading())
        {
            m_sio2.reset();
            m_sio2Used = false;
            m_dmaStarts.clear();
            if (hasDma)
                m_dmaStarts.push_back(dma);
        }
        m_spu2.serializeState(a);
    }
}
