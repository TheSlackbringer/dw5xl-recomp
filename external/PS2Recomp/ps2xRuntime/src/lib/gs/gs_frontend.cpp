#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_aa_choice.h"
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include "gs_trace.h"
#include "gs_record.h"
#include "runtime/state_archive.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>

namespace
{
    static constexpr uint32_t kHostFrameWidth = 640u;

    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        prim.iip = ((value >> 3) & 1u) != 0u;
        prim.tme = ((value >> 4) & 1u) != 0u;
        prim.fge = ((value >> 5) & 1u) != 0u;
        prim.abe = ((value >> 6) & 1u) != 0u;
        prim.aa1 = ((value >> 7) & 1u) != 0u;
        prim.fst = ((value >> 8) & 1u) != 0u;
        prim.ctxt = ((value >> 9) & 1u) != 0u;
        prim.fix = ((value >> 10) & 1u) != 0u;
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};
}


GS::GS()
    : m_backend(makeGsRasterBackend())
{
    reset();
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (!m_backend)
        m_backend = makeGsRasterBackend();
    m_backend->Initialize(vram, vramSize);
    m_allPagesChanged.store(true, std::memory_order_release); // issue 049 v3.7
    GSTrace::initialize();
    GSTrace::setLocalMemory(vram, vramSize);
    GSTrace::setPrivilegedRegisters(privRegs);
    GSTrace::setSnapshotCallback([this](std::vector<uint8_t> &out)
                                 {
                                     std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                                     if (m_backend)
                                         m_backend->SnapshotVram(out);
                                     else
                                         out.clear();
                                 });
    reset();
}

GS::GS(NoRenderer)
{
    reset();
}

std::unique_ptr<GS> GS::makePictureMemory(GS &first, uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs,
                                          bool picturesDevice)
{
    // Amendment v3.25.1: no renderer of its own (GS() would build one, with its own Vulkan instance and device and a
    // read of the shader store, only to have initAsSecondMemory replace it).
    std::unique_ptr<GS> picture(new GS(NoRenderer{}));
    if (!picture->initAsSecondMemory(first, vram, vramSize, privRegs, picturesDevice))
        return nullptr;
    return picture;
}

uint64_t GS::renderersMade()
{
    return gsRasterBackendsMade();
}

bool GS::initAsSecondMemory(GS &first, uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs, bool picturesDevice)
{
    std::unique_ptr<GSRasterBackend> backend;
    {
        std::lock_guard<std::recursive_mutex> lock(first.m_stateMutex);
        if (first.m_backend)
            backend = picturesDevice ? first.m_backend->MakePicturesMemory() : first.m_backend->MakeSecondMemory();
    }
    if (!backend)
        return false;
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        m_backend = std::move(backend);
    }
    m_backend->Initialize(vram, vramSize);
    reset();
    return true;
}

bool GS::copyPagesFrom(GS &source, const std::bitset<512> &pages)
{
    std::scoped_lock lock(source.m_stateMutex, m_stateMutex);
    if (!m_backend || !source.m_backend)
        return false;
    source.m_backend->Flush();
    m_backend->Flush();
    if (!m_backend->CopyPagesFrom(*source.m_backend, pages))
        return false;
    ps2x::StateArchive out = ps2x::StateArchive::writer();
    source.serializeRegisters(out);
    ps2x::StateArchive in = ps2x::StateArchive::reader(out.data());
    serializeRegisters(in);
    m_displayWritesSinceRead = source.m_displayWritesSinceRead;
    m_pictureTarget = source.m_pictureTarget;
    m_drawOverlap = {};
    m_displayPagesValid = false;
    return true;
}

std::bitset<512> GS::takeWrittenPages()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::bitset<512> pages;
    const bool all = m_allPagesChanged.exchange(false, std::memory_order_acq_rel);
    if (m_collectWritePages && !all)
        pages = m_writePages;
    else
        pages.set(); // nothing was collected so far, or the memory changed otherwise: any page may have changed
    m_writePages.reset();
    m_writeSetFrameKey = m_writeSetScissorKey = ~0ull;
    m_collectWritePages = true;
    return pages;
}

void GS::snapshotVram(std::vector<uint8_t> &out)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    out.clear();
    if (!m_backend)
        return;
    m_backend->Flush();
    m_backend->SnapshotVram(out);
}

void GS::reset()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    // Issue 023 step 2R: start over (the next field is read whatever it holds).
    m_displayPagesValid = false;
    m_drawOverlap = {};
    m_displayWritesSinceRead = 0;
    m_hasLastFieldRead = false;
    m_forceFieldRead.store(true, std::memory_order_release);
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    m_gifPathStates = {};
    m_preferredDisplaySourceFrame = {};
    m_preferredDisplayDestFbp = 0;
    m_hasPreferredDisplaySource = false;
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_latchedFrame = {};
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationStride = m_hostDisplayWidth = m_hostDisplayHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
        m_hostPresentationGeneration = 0u;
        m_hostPresentationField = 0u;
        m_hostPresentationOrder = 0u;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}

GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    request.pmode = m_privRegs->pmode;
    request.smode2 = m_privRegs->smode2;
    request.dispfb1 = m_privRegs->dispfb1;
    request.display1 = m_privRegs->display1;
    request.dispfb2 = m_privRegs->dispfb2;
    request.display2 = m_privRegs->display2;
    request.bgcolor = m_privRegs->bgcolor;
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    request.hasPreferredSource = m_hasPreferredDisplaySource;
    return request;
}

// DW5XL-DEBUG issue 023: draw counts for PS2X_VBL_DRAW_TRACE (printed and reset by the EE scheduler).
std::atomic<uint64_t> g_dw5xlVblDisplayDraws{0}, g_dw5xlVblOtherDraws{0};
// DW5XL-DEBUG issue 023: display-buffer draws counted in GS order, never reset (field reads print the difference).
std::atomic<uint64_t> g_dw5xlDisplayDrawsTotal{0};
extern const uint64_t *g_dw5xlEeCyclePtr;
extern std::atomic<uint64_t> g_dw5xlDisplayFirstCycle, g_dw5xlDisplayLastCycle;

namespace
{
    // Issue 023 step 2R. GS local memory is 512 pages of 8 KB; a page's size in pixels depends on the format.
    // Unknown formats use the smallest page (64x32), which can only count more pages (a field read stays "new").
    void gsPageSize(uint8_t psm, uint32_t &width, uint32_t &height)
    {
        switch (psm)
        {
        case 0x02: case 0x0A: case 0x32: case 0x3A: // 16-bit colour and depth
            width = 64u; height = 64u; return;
        case 0x13: // 8-bit
            width = 128u; height = 64u; return;
        case 0x14: // 4-bit
            width = 128u; height = 128u; return;
        default: // 32/24-bit colour and depth, and the formats stored in their layout
            width = 64u; height = 32u; return;
        }
    }

    // Calls fn(page) for every page the rectangle x0..x1, y0..y1 (inclusive) of a buffer touches. basePage and fbw
    // (in 64-pixel units) as in FRAME/DISPFB.
    template <typename Fn>
    void forEachGsPage(uint32_t basePage, uint32_t fbw, uint8_t psm, uint32_t x0, uint32_t y0, uint32_t x1,
                       uint32_t y1, Fn &&fn)
    {
        if (x1 < x0 || y1 < y0)
            return;
        uint32_t pageWidth = 64u, pageHeight = 32u;
        gsPageSize(psm, pageWidth, pageHeight);
        const uint32_t perRow = std::max<uint32_t>(1u, (fbw * 64u + pageWidth - 1u) / pageWidth);
        const uint32_t lastRow = std::min<uint32_t>(y1, 2047u) / pageHeight;
        const uint32_t lastCol = std::min<uint32_t>(x1, 2047u) / pageWidth;
        for (uint32_t row = y0 / pageHeight; row <= lastRow; ++row)
            for (uint32_t col = x0 / pageWidth; col <= lastCol; ++col)
                fn((basePage + row * perRow + col) & 511u);
    }
}

const std::bitset<512> &GS::displayPagesUnlocked()
{
    // The pages the enabled read circuits show (PMODE EN1/EN2; DISPFB base, width, format, offset; DISPLAY size and
    // magnification), recomputed only when those registers change.
    DisplayRegs regs{};
    if (m_privRegs)
    {
        regs.pmode = m_privRegs->pmode;
        regs.smode2 = m_privRegs->smode2;
        regs.dispfb1 = m_privRegs->dispfb1;
        regs.display1 = m_privRegs->display1;
        regs.dispfb2 = m_privRegs->dispfb2;
        regs.display2 = m_privRegs->display2;
    }
    if (m_displayPagesValid && regs == m_displayPagesRegs)
        return m_displayPages;
    m_displayPages.reset();
    const uint64_t dispfb[2] = {regs.dispfb1, regs.dispfb2};
    const uint64_t display[2] = {regs.display1, regs.display2};
    for (int circuit = 0; circuit < 2; ++circuit)
    {
        if ((regs.pmode & (1u << circuit)) == 0u)
            continue;
        const uint64_t fb = dispfb[circuit], disp = display[circuit];
        const uint32_t magh = static_cast<uint32_t>((disp >> 23) & 0xFu) + 1u;
        const uint32_t magv = static_cast<uint32_t>((disp >> 27) & 0x3u) + 1u;
        const uint32_t width = (static_cast<uint32_t>((disp >> 32) & 0xFFFu) + 1u + magh - 1u) / magh;
        const uint32_t height = (static_cast<uint32_t>((disp >> 44) & 0x7FFu) + 1u + magv - 1u) / magv;
        const uint32_t dbx = static_cast<uint32_t>((fb >> 32) & 0x7FFu);
        const uint32_t dby = static_cast<uint32_t>((fb >> 43) & 0x7FFu);
        forEachGsPage(static_cast<uint32_t>(fb & 0x1FFu), static_cast<uint32_t>((fb >> 9) & 0x3Fu),
                      static_cast<uint8_t>((fb >> 15) & 0x1Fu), dbx, dby, dbx + width - 1u, dby + height - 1u,
                      [this](uint32_t page) { m_displayPages.set(page); });
    }
    m_displayPagesRegs = regs;
    m_displayPagesValid = true;
    ++m_displayPagesGeneration;
    return m_displayPages;
}

void GS::noteDisplayWriteUnlocked(uint32_t basePage, uint32_t fbw, uint8_t psm, uint32_t x0, uint32_t y0,
                                  uint32_t x1, uint32_t y1)
{
    const std::bitset<512> &shown = displayPagesUnlocked();
    bool touches = false;
    forEachGsPage(basePage, fbw, psm, x0, y0, x1, y1, [&](uint32_t page) { touches = touches || shown.test(page); });
    if (touches)
        ++m_displayWritesSinceRead;
}

void GS::noteWrittenPagesUnlocked(uint32_t basePage, uint32_t fbw, uint8_t psm, uint32_t x0, uint32_t y0,
                                  uint32_t x1, uint32_t y1)
{
    // Issue 049 v3.7: for takeWrittenPages(). The callers ask m_collectWritePages first.
    forEachGsPage(basePage, fbw, psm, x0, y0, x1, y1, [this](uint32_t page) { m_writePages.set(page); });
}

void GS::noteDrawWriteUnlocked(const GSContext &context, const GSPrimitiveBatch *draw)
{
    if (m_collectWritePages)
    {
        // Issue 049 v3.7: the pages this run of draws can write (frame and depth buffer inside the scissor) are
        // noted for takeWrittenPages(), once for each frame buffer and scissor in a row.
        const GSFrameReg &f = context.frame;
        const GSScissorReg &s = context.scissor;
        const uint64_t frameKey = uint64_t(f.fbp) | (uint64_t(f.fbw) << 9) | (uint64_t(f.psm) << 15) |
                                  (uint64_t(context.zbuf.zbp) << 21) | (uint64_t(context.zbuf.psm) << 30) |
                                  (uint64_t(context.zbuf.zmask ? 1u : 0u) << 36);
        const uint64_t scissorKey = uint64_t(s.x0) | (uint64_t(s.x1) << 16) | (uint64_t(s.y0) << 32) |
                                    (uint64_t(s.y1) << 48);
        if (frameKey != m_writeSetFrameKey || scissorKey != m_writeSetScissorKey)
        {
            m_writeSetFrameKey = frameKey;
            m_writeSetScissorKey = scissorKey;
            noteWrittenPagesUnlocked(f.fbp, f.fbw, f.psm, s.x0, s.y0, s.x1, s.y1);
            if (!context.zbuf.zmask)
                noteWrittenPagesUnlocked(context.zbuf.zbp, f.fbw, context.zbuf.psm, s.x0, s.y0, s.x1, s.y1);
        }
    }
    // Issue 023 step 2K: a game that draws each picture for one interlaced field offsets it by half a line
    // (XYOFFSET.ofy, 1/16 pixel units); a copy keeps the field of the buffer it copies.
    const bool textured = draw && draw->state.prim.tme;
    const uint32_t source = context.tex0.tbp0 / 32u;
    const uint8_t copied = textured && context.tex0.tbp0 % 32u == 0u && source < m_pictureTarget.size()
                               ? m_pictureTarget[source] : 0u;
    uint8_t &target = m_pictureTarget[context.frame.fbp & 0x1FFu];
    if (!copied)
    {
        target = uint8_t((context.xyoffset.ofy & 8u) ? 2u : 1u);
    }
    else
    {
        // Issue 009 v4.2: a game can also make the field in the copy itself — the menus draw their scene the same in
        // every field and copy it into the display buffer at +0 in even fields and half a line up (vertex Y - ofy) in
        // odd ones; that copy is for the other field than its source. Their second pass, a 50 % blend half a line
        // lower, keeps the field of the opaque pass. A pass is blended unless blending is off or its formula gives
        // the source colour ((A - B) * C + D with A = B and D = Cs).
        const uint32_t a = uint32_t(context.alpha) & 3u, b = uint32_t(context.alpha >> 2) & 3u;
        const uint32_t d = uint32_t(context.alpha >> 6) & 3u;
        if (!draw->state.prim.abe || (a == b && d == 0u))
        {
            const int32_t y = static_cast<int32_t>(std::lround(draw->vertices[0].y * 16.0f));
            target = ((y - static_cast<int32_t>(context.xyoffset.ofy)) & 8) ? uint8_t(3u - copied) : copied;
        }
    }
    // Draws come in long runs with the same frame and scissor: the overlap is computed once per run.
    displayPagesUnlocked();
    const GSFrameReg &f = context.frame;
    const GSScissorReg &s = context.scissor;
    const uint64_t frameKey = uint64_t(f.fbp) | (uint64_t(f.fbw) << 9) | (uint64_t(f.psm) << 15) |
                              (uint64_t(context.zbuf.zbp) << 21) | (uint64_t(context.zbuf.psm) << 30) |
                              (uint64_t(context.zbuf.zmask ? 1u : 0u) << 36);
    const uint64_t scissorKey = uint64_t(s.x0) | (uint64_t(s.x1) << 16) | (uint64_t(s.y0) << 32) | (uint64_t(s.y1) << 48);
    if (m_drawOverlap.frameKey != frameKey || m_drawOverlap.scissorKey != scissorKey ||
        m_drawOverlap.displayGeneration != m_displayPagesGeneration)
    {
        const std::bitset<512> &shown = m_displayPages;
        bool overlaps = false;
        const auto test = [&](uint32_t page) { overlaps = overlaps || shown.test(page); };
        forEachGsPage(f.fbp, f.fbw, f.psm, s.x0, s.y0, s.x1, s.y1, test);
        if (!context.zbuf.zmask) // depth writes land in memory too
            forEachGsPage(context.zbuf.zbp, f.fbw, context.zbuf.psm, s.x0, s.y0, s.x1, s.y1, test);
        m_drawOverlap = {frameKey, scissorKey, m_displayPagesGeneration, overlaps};
    }
    if (m_drawOverlap.overlaps)
        ++m_displayWritesSinceRead;
}

GSPresentationRequest GS::captureFieldScanoutRequest(uint64_t fieldTick) const
{
    // Called where the game's privileged register writes are applied in order (device worker, or the EE thread when
    // the device runs inline), so these are the display registers at the end of the field.
    GSPresentationRequest captured{};
    if (!m_privRegs)
        return captured;
    captured.pmode = m_privRegs->pmode;
    captured.smode2 = m_privRegs->smode2;
    captured.dispfb1 = m_privRegs->dispfb1;
    captured.display1 = m_privRegs->display1;
    captured.dispfb2 = m_privRegs->dispfb2;
    captured.display2 = m_privRegs->display2;
    captured.bgcolor = m_privRegs->bgcolor;
    captured.vsyncTick = fieldTick;
    return captured;
}

void GS::submitFieldScanout(const GSPresentationRequest &captured)
{
    // GS side, after every GS packet the game sent during the field: the display buffer holds this field's picture.
    // Under the GS state lock like the draws on this thread (a backend is replaced only under it), not the backend
    // lifetime lock: the window holds that one while it waits for and copies a field, and the GS must not wait.
    std::lock_guard<std::recursive_mutex> stateLock(m_stateMutex);
    if (!m_backend || !m_privRegs)
        return;
    GSPresentationRequest request = buildPresentationRequestUnlocked(); // GS-side state in stream order
    request.pmode = captured.pmode;
    request.smode2 = captured.smode2;
    request.dispfb1 = captured.dispfb1;
    request.display1 = captured.display1;
    request.dispfb2 = captured.dispfb2;
    request.display2 = captured.display2;
    request.bgcolor = captured.bgcolor;
    request.vsyncTick = captured.vsyncTick;
    {
        // Issue 023 step 2K: the field the displayed buffer's picture was drawn for (read circuit 1 when enabled).
        const uint64_t dispfb = (captured.pmode & 1u) ? captured.dispfb1 : captured.dispfb2;
        request.fieldTarget = int8_t(m_pictureTarget[dispfb & 0x1FFu]) - 1;
    }

    // Issue 023 step 2R: when the game made no new picture during this field (no GS write touched the displayed
    // buffer and the display registers are unchanged since the previous read), the buffer still holds the previous
    // field's picture, made for the other field parity. Reading and weaving it as this field put the picture one line
    // off; it is a repeat instead: not read, and the window keeps showing the previous picture (what a dropped frame
    // looks like on a progressive display). A fact of the GS stream, no timing.
    DisplayRegs regs{};
    regs.pmode = captured.pmode;
    regs.smode2 = captured.smode2;
    regs.dispfb1 = captured.dispfb1;
    regs.display1 = captured.display1;
    regs.dispfb2 = captured.dispfb2;
    regs.display2 = captured.display2;
    regs.bgcolor = captured.bgcolor;
    const bool regsChanged = !m_hasLastFieldRead || !(regs == m_lastFieldReadRegs);
    const bool forced = m_forceFieldRead.exchange(false, std::memory_order_acq_rel);
    const uint64_t writes = m_displayWritesSinceRead;
    const bool repeat = !forced && !regsChanged && writes == 0u && m_fieldScanouts.load(std::memory_order_acquire);
    m_displayWritesSinceRead = 0;
    m_lastFieldReadRegs = regs;
    m_hasLastFieldRead = true;

    // DW5XL-DEBUG issue 023: draws into the displayed buffer since the last VBlank event when the field is read
    // (needs PS2X_VBL_DRAW_TRACE).
    static const bool s_copyTrace = [] { const char *v = std::getenv("PS2X_VBL_DRAW_TRACE"); return v && *v && *v != '0'; }();
    if (s_copyTrace)
    {
        // sinceLastRead: display-buffer draws in GS order since the previous field read (0 = the game made no copy
        // during this field: the buffer still holds the previous field's picture). writes/regs/repeat: step 2R's
        // decision (writes touching the displayed pages, display registers changed, field kept as a repeat).
        static uint64_t s_lastTotal = 0;
        const uint64_t total = g_dw5xlDisplayDrawsTotal.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[field:read] field=%llu displayDraws=%llu sinceLastRead=%llu writes=%llu regs=%d repeat=%d\n",
                     static_cast<unsigned long long>(request.vsyncTick),
                     static_cast<unsigned long long>(g_dw5xlVblDisplayDraws.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(total - s_lastTotal), static_cast<unsigned long long>(writes),
                     (regsChanged || forced) ? 1 : 0, repeat ? 1 : 0);
        s_lastTotal = total;
    }
    // DW5XL-DEBUG issue 049: PS2X_SMOOTH_TRACE=1 logs every read's line-up (the field its picture was made for).
    static const bool s_smoothTrace = [] { const char *v = std::getenv("PS2X_SMOOTH_TRACE"); return v && *v && *v != '0'; }();
    if (s_smoothTrace)
        std::fprintf(stderr, "[smooth:trace] read field %llu target %d repeat %d writes %llu\n",
                     static_cast<unsigned long long>(request.vsyncTick), int(request.fieldTarget), repeat ? 1 : 0,
                     static_cast<unsigned long long>(writes));
    if (repeat)
    {
        // The field is done for the window (field pacing waits for it), but there is nothing new to read.
        {
            std::lock_guard<std::mutex> lock(m_fieldScanoutMutex);
            m_lastSubmittedField = request.vsyncTick;
            m_hasSubmittedField = true;
        }
        m_fieldScanoutCv.notify_all();
        return;
    }
    const bool submitted = m_backend->SubmitFieldScanout(request);
    m_fieldScanouts.store(submitted, std::memory_order_release);
    if (submitted)
    {
        std::lock_guard<std::mutex> lock(m_fieldScanoutMutex);
        m_lastSubmittedField = request.vsyncTick;
        m_hasSubmittedField = true;
    }
    m_fieldScanoutCv.notify_all();
}

bool GS::pictureReadHasPlace()
{
    std::lock_guard<std::recursive_mutex> stateLock(m_stateMutex);
    return !m_backend || m_backend->PictureReadHasPlace();
}

bool GS::submitPictureRead(const GSPresentationRequest &captured, uint64_t tag)
{
    std::lock_guard<std::recursive_mutex> stateLock(m_stateMutex);
    if (!m_backend || !m_privRegs)
        return false;
    GSPresentationRequest request = buildPresentationRequestUnlocked(); // GS-side state in stream order
    request.pmode = captured.pmode;
    request.smode2 = captured.smode2;
    request.dispfb1 = captured.dispfb1;
    request.display1 = captured.display1;
    request.dispfb2 = captured.dispfb2;
    request.display2 = captured.display2;
    request.bgcolor = captured.bgcolor;
    request.vsyncTick = captured.vsyncTick;
    request.pictureTag = tag;
    {
        // As a field's read (issue 023 step 2K): the field the displayed buffer's picture was drawn for.
        const uint64_t dispfb = (captured.pmode & 1u) ? captured.dispfb1 : captured.dispfb2;
        request.fieldTarget = int8_t(m_pictureTarget[dispfb & 0x1FFu]) - 1;
    }
    // DW5XL-DEBUG issue 049: PS2X_SMOOTH_TRACE=1 logs every read's line-up (the field its picture was made for).
    static const bool s_smoothTrace = [] { const char *v = std::getenv("PS2X_SMOOTH_TRACE"); return v && *v && *v != '0'; }();
    if (s_smoothTrace)
        std::fprintf(stderr, "[smooth:trace] picture field %llu target %d tag %llx\n",
                     static_cast<unsigned long long>(request.vsyncTick), int(request.fieldTarget),
                     static_cast<unsigned long long>(tag));
    if (!m_backend->SubmitPictureRead(request))
        return false;
    m_pictureReads.store(true, std::memory_order_release);
    if (m_pictureReadSubmitted)
        m_pictureReadSubmitted();
    return true;
}

bool GS::waitPictureRead(uint64_t timeoutNs)
{
    std::function<void(uint64_t)> waiter;
    bool collectable = false;
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (!m_backend)
            return false;
        waiter = m_backend->PictureReadWaiter(collectable);
    }
    if (collectable)
        return true;
    if (!waiter)
        return false;
    waiter(timeoutNs); // no lock held: the window's field read and the GS go on meanwhile
    return true;
}

void GS::setPictureReadSubmitted(std::function<void()> submitted)
{
    std::lock_guard<std::recursive_mutex> stateLock(m_stateMutex);
    m_pictureReadSubmitted = std::move(submitted);
}

std::shared_ptr<GSVulkanPresenterLink> GS::presenterLink()
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    return m_backend ? m_backend->PresenterLink() : nullptr;
}

bool GS::sharePictureHandoverWith(GS &first)
{
    std::scoped_lock lock(m_backendLifetimeMutex, first.m_backendLifetimeMutex);
    return m_backend && first.m_backend && m_backend->SharePictureHandover(*first.m_backend);
}

bool GS::collectPictureReads(std::vector<GSPictureRead> &out)
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    return m_backend && m_backend->CollectPictureReads(out);
}

void GS::latchHostPresentationFrame(uint64_t waitForField, uint64_t maxField)
{
    GSPresentationRequest request{};
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            m_hostPresentationStride = m_hostDisplayWidth = m_hostDisplayHeight = 0u;
            return;
        }
        request = buildPresentationRequestUnlocked();
    }

    bool updated = false;
    m_latchedFrame.order = 0u; // a renderer that numbers its pictures sets it; any other picture is numbered below
    if (m_fieldScanouts.load(std::memory_order_acquire) && !m_presentAfterLoad.exchange(false, std::memory_order_acq_rel))
    {
        // Issue 023: the fields are read on the GS side at the end of each field; the window only collects them.
        if (waitForField != UINT64_MAX)
        {
            // Field pacing shows each field once: wait until that field's read has started (bounded by one PAL
            // field so a stalled game never freezes the window).
            std::unique_lock<std::mutex> lock(m_fieldScanoutMutex);
            m_fieldScanoutCv.wait_for(lock, std::chrono::milliseconds(20), [this, waitForField]
                                      { return m_hasSubmittedField && m_lastSubmittedField >= waitForField; });
        }
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
            updated = m_backend->CollectFieldScanouts(m_latchedFrame, waitForField, maxField);
    }
    else
    {
        // DW5XL-DEBUG issue 023: PS2X_LATCH_TRACE=1 logs the display registers each latch reads (field tick, frame
        // buffer, display position). Separate from PS2X_WEAVE_TRACE: printing here, before the read, changes its timing.
        static const bool s_latchTrace = [] { const char *v = std::getenv("PS2X_LATCH_TRACE"); return v && *v && *v != '0'; }();
        if (s_latchTrace)
            std::fprintf(stderr, "[latch] tick=%llu dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx pmode=%llx smode2=%llx\n",
                         static_cast<unsigned long long>(request.vsyncTick), static_cast<unsigned long long>(request.dispfb1),
                         static_cast<unsigned long long>(request.display1), static_cast<unsigned long long>(request.dispfb2),
                         static_cast<unsigned long long>(request.display2), static_cast<unsigned long long>(request.pmode),
                         static_cast<unsigned long long>(request.smode2));
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Presentation);
            updated = m_backend->PresentInto(request, m_latchedFrame);
            if (updated)
                m_latchedFrame.field = request.vsyncTick;
        }
    }

    if (!updated)
        return;
    if (m_latchedFrame.order == 0u)
        m_latchedFrame.order = ps2x::gs::nextPictureOrder(); // read at window time: finished now

    const bool hasFrame = static_cast<bool>(m_latchedFrame);
    const uint32_t displayFbp = m_latchedFrame.displayFbp;
    const uint32_t sourceFbp = m_latchedFrame.sourceFbp;
    const uint32_t width = m_latchedFrame.width;
    const uint32_t height = m_latchedFrame.height;
    const bool usedPreferred = m_latchedFrame.usedPreferred;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.swap(m_latchedFrame.pixels);
        m_hostPresentationWidth = width;
        m_hostPresentationHeight = height;
        m_hostPresentationStride = m_latchedFrame.strideBytes ? m_latchedFrame.strideBytes : kHostFrameWidth * 4u;
        m_hostDisplayWidth = m_latchedFrame.displayWidth ? m_latchedFrame.displayWidth : width;
        m_hostDisplayHeight = m_latchedFrame.displayHeight ? m_latchedFrame.displayHeight : height;
        m_hostPresentationDisplayFbp = displayFbp;
        m_hostPresentationSourceFbp = sourceFbp;
        m_hostPresentationUsedPreferred = usedPreferred;
        m_hasHostPresentationFrame = hasFrame;
        m_hostPresentationField = m_latchedFrame.field;
        m_hostPresentationOrder = m_latchedFrame.order;
        ++m_hostPresentationGeneration;
    }

    if (hasFrame)
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

uint64_t GS::hostPresentationGeneration() const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    return m_hostPresentationGeneration;
}

uint64_t GS::hostPresentationField() const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    return m_hostPresentationField;
}

uint64_t GS::hostPresentationOrder() const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    return m_hostPresentationOrder;
}

bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred,
                                          uint32_t *outDisplayWidth,
                                          uint32_t *outDisplayHeight) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayWidth) *outDisplayWidth = 0u;
        if (outDisplayHeight) *outDisplayHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayWidth) *outDisplayWidth = m_hostDisplayWidth;
    if (outDisplayHeight) *outDisplayHeight = m_hostDisplayHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedRowBytes = static_cast<size_t>(outWidth) * 4u;
    if (packedRowBytes > m_hostPresentationStride ||
        uint64_t(m_hostPresentationStride) * outHeight > m_hostPresentationFrame.size())
    {
        outPixels.clear(); outWidth = outHeight = 0u;
        if (outDisplayWidth) *outDisplayWidth = 0u;
        if (outDisplayHeight) *outDisplayHeight = 0u;
        return false;
    }
    outPixels.resize(packedRowBytes * static_cast<size_t>(outHeight));
    if (outWidth != 0u && outHeight != 0u)
    {
        const size_t sourceRowBytes = m_hostPresentationStride;
        for (uint32_t y = 0; y < outHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > outPixels.size())
            {
                outPixels.clear();
                outWidth = 0u;
                outHeight = 0u;
                if (outDisplayFbp)
                    *outDisplayFbp = 0u;
                if (outSourceFbp)
                    *outSourceFbp = 0u;
                if (outUsedPreferred)
                    *outUsedPreferred = false;
                return false;
            }

            std::memcpy(outPixels.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
    }
    return true;
}

// Set by GifArbiter::drain() for the packet being processed; 0 = direct call.
extern thread_local int g_gifArbiterCurrentPath;


GS::GifPathResumeState &GS::gifPathState()
{
    const int path = g_gifArbiterCurrentPath;
    return m_gifPathStates[(path >= 0 && path < 4) ? path : 0];
}

bool GS::gifPathMidTag()
{
    return gifPathState().remaining != 0;
}

void GS::resetGifInput()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    // Discard incomplete GIF tags only. GS contexts, vertex attributes,
    // transfer registers, VRAM and already emitted draws are untouched.
    m_gifPathStates = {};
}

void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16 || !m_backend)
        return;

    if (GSTrace::enabled()) // DW5XL-DEBUG: mark each GIF packet with its path (pseudo-register 0x7F)
    {
        const uint64_t traceTick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
        GSTrace::registerWrite(0x7F, (static_cast<uint64_t>(g_gifArbiterCurrentPath & 0xFF) << 32) | sizeBytes, traceTick);
    }
    const uint64_t gifParseTick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    static const bool gifParseEnabled = std::getenv("PS2X_GIF_PARSE_TRACE") != nullptr;
    static const uint64_t gifParseFrom = std::getenv("PS2X_GIF_PARSE_FROM") ? std::strtoull(std::getenv("PS2X_GIF_PARSE_FROM"), nullptr, 0) : 2018u;
    static const uint64_t gifParseTo = std::getenv("PS2X_GIF_PARSE_TO") ? std::strtoull(std::getenv("PS2X_GIF_PARSE_TO"), nullptr, 0) : 2020u;
    const bool gifParseTrace = gifParseEnabled && gifParseTick >= gifParseFrom && gifParseTick <= gifParseTo;
    if (gifParseTrace)
    {
        const auto &resume = gifPathState();
        std::fprintf(stderr, "[gif:parse] tick=%llu path=%d bytes=%u remaining=%u consumed=%u flg=%u nreg=%u first=%016llx,%016llx\n",
                     static_cast<unsigned long long>(gifParseTick), g_gifArbiterCurrentPath, sizeBytes,
                     resume.remaining, resume.consumed, resume.flg, resume.nreg,
                     static_cast<unsigned long long>(loadLE64(data)), static_cast<unsigned long long>(loadLE64(data + 8)));
    }
    if (!gifPathMidTag() && tryProcessNativeImageUploadPacket(data, sizeBytes))
        return;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
        if (packetIndex < 48u)
        {
            const uint64_t tagLo = loadLE64(data);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                        << " size=" << sizeBytes
                                        << " nloop=" << nloop
                                        << " flg=" << static_cast<uint32_t>(flg)
                                        << " nreg=" << nreg
                                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                                        << std::endl);
        }
    });

    // The GIF unit keeps its tag state between transfers: a GIFtag's data may
    // arrive in a later DMA transfer than the tag itself (libgraph's
    // sceGsExecLoadImage sends the A+D/IMAGE header and the pixels as two
    // separate DMAs). State is kept per PATH so an interleaved packet from
    // another path does not consume it.
    GifPathResumeState &st = gifPathState();
    uint32_t offset = 0;
    while (offset + 16 <= sizeBytes)
    {
        if (st.remaining == 0)
        {
            const uint64_t tagLo = loadLE64(data + offset);
            const uint64_t tagHi = loadLE64(data + offset + 8);
            offset += 16;

            m_curQ = 1.0f;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
            st.flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
            if (st.flg == 3)
                st.flg = GIF_FMT_IMAGE; // FLG=3 behaves as IMAGE
            st.nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
            if (st.nreg == 0)
                st.nreg = 16;

            if (gifParseTrace)
                std::fprintf(stderr, "[gif:tag] tick=%llu path=%d offset=%u lo=%016llx hi=%016llx nloop=%u flg=%u nreg=%u\n",
                             static_cast<unsigned long long>(gifParseTick), g_gifArbiterCurrentPath, offset - 16u,
                             static_cast<unsigned long long>(tagLo), static_cast<unsigned long long>(tagHi), nloop, st.flg, st.nreg);
            recordGifTagDebugEventUnlocked(sizeBytes, nloop, st.flg, st.nreg);

            if (((tagLo >> 46) & 1) != 0)
                writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);

            for (uint32_t i = 0; i < st.nreg; ++i)
                st.regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

            // NLOOP=0: the tag carries no data.
            st.consumed = 0;
            if (st.flg == GIF_FMT_IMAGE)
                st.remaining = nloop; // qwords
            else
                st.remaining = nloop * st.nreg; // register writes
            st.reglistPad = (st.flg == GIF_FMT_REGLIST) && ((nloop * st.nreg) & 1u);
            continue;
        }

        if (st.flg == GIF_FMT_PACKED)
        {
            while (st.remaining != 0 && offset + 16 <= sizeBytes)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8);
                offset += 16;
                writeRegisterPacked(st.regs[st.consumed % st.nreg], lo, hi);
                ++st.consumed;
                --st.remaining;
            }
        }
        else if (st.flg == GIF_FMT_REGLIST)
        {
            while (st.remaining != 0 && offset + 8 <= sizeBytes)
            {
                writeRegisterUnlocked(st.regs[st.consumed % st.nreg], loadLE64(data + offset));
                offset += 8;
                ++st.consumed;
                --st.remaining;
            }
            // An odd register count is padded to a whole qword.
            if (st.remaining == 0 && st.reglistPad)
            {
                offset += 8;
                st.reglistPad = false;
            }
        }
        else // IMAGE
        {
            const uint32_t availQw = (sizeBytes - offset) / 16u;
            const uint32_t takeQw = std::min<uint32_t>(availQw, st.remaining);
            processImageData(data + offset, takeQw * 16u);
            offset += takeQw * 16u;
            st.remaining -= takeQw;
        }
    }
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        m_curQ = 1.0f;

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                writeRegisterPacked(tag.regs[r], lo, hi);
            }
        }

        return true; });

    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
        m_curR = static_cast<uint8_t>(lo & 0xFF);
        m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
        m_curB = static_cast<uint8_t>(hi & 0xFF);
        m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
        break;
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                    << " x=" << x
                                                    << " y=" << y
                                                    << " z=0x" << std::hex << z
                                                    << std::dec
                                                    << " fog=" << static_cast<uint32_t>(f)
                                                    << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = f;
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                   << " x=" << x
                                                   << " y=" << y
                                                   << " z=0x" << std::hex << z
                                                   << std::dec
                                                   << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                   << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                   << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                     << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                     << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                     << " kick=0"
                                                     << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                     << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>((hi >> 4) & 0xFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                    << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                    << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                    << " kick=0"
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>(hi & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    writeRegisterUnlocked(regAddr, value);
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    if (GSTrace::enabled())
    {
        const uint64_t traceTick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
        GSTrace::setTick(traceTick);
        GSTrace::registerWrite(regAddr, value, traceTick);
    }

    const bool interestingReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_RGBAQ ||
        regAddr == GS_REG_ST ||
        regAddr == GS_REG_UV ||
        regAddr == GS_REG_XYZ2 ||
        regAddr == GS_REG_XYZ3 ||
        regAddr == GS_REG_XYZF2 ||
        regAddr == GS_REG_XYZF3 ||
        regAddr == GS_REG_TEX0_1 ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX2_1 ||
        regAddr == GS_REG_TEX2_2 ||
        regAddr == GS_REG_TEXCLUT ||
        regAddr == GS_REG_TEXA ||
        regAddr == GS_REG_XYOFFSET_1 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_1 ||
        regAddr == GS_REG_SCISSOR_2 ||
        regAddr == GS_REG_FRAME_1 ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_ALPHA_1 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_1 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_BITBLTBUF ||
        regAddr == GS_REG_TRXPOS ||
        regAddr == GS_REG_TRXREG ||
        regAddr == GS_REG_TRXDIR;

    PS2_IF_AGRESSIVE_LOGS({
        if (interestingReg)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }
    });

    const bool isCopyRelevantReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX1_2 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_PABE ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_2;
    PS2_IF_AGRESSIVE_LOGS({
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        m_primRegister = decodePrimRegister(value);
        if (m_prmodecont)
        {
            m_prim = m_primRegister;
        }
        else
        {
            // PRIM always selects the primitive topology. With AC=0, all
            // rendering attributes remain sourced from PRMODE.
            m_prim.type = m_primRegister.type;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        m_curR = static_cast<uint8_t>(value & 0xFF);
        m_curG = static_cast<uint8_t>((value >> 8) & 0xFF);
        m_curB = static_cast<uint8_t>((value >> 16) & 0xFF);
        m_curA = static_cast<uint8_t>((value >> 24) & 0xFF);
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFF);
        vtx.fog = static_cast<uint8_t>((value >> 56) & 0xFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        m_ctx[ci].frame.fbp = static_cast<uint32_t>(value & 0x1FF);
        m_ctx[ci].frame.fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        m_ctx[ci].frame.psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_ctx[ci].frame.fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        m_bitbltbuf.sbp = static_cast<uint32_t>(value & 0x3FFF);
        m_bitbltbuf.sbw = static_cast<uint8_t>((value >> 16) & 0x3F);
        m_bitbltbuf.spsm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_bitbltbuf.dbp = static_cast<uint32_t>((value >> 32) & 0x3FFF);
        m_bitbltbuf.dbw = static_cast<uint8_t>((value >> 48) & 0x3F);
        m_bitbltbuf.dpsm = static_cast<uint8_t>((value >> 56) & 0x3F);
        break;
    }
    case GS_REG_TRXPOS:
    {
        m_trxpos.ssax = static_cast<uint16_t>(value & 0x7FF);
        m_trxpos.ssay = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_trxpos.dsax = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_trxpos.dsay = static_cast<uint16_t>((value >> 48) & 0x7FF);
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        m_trxreg.rrw = static_cast<uint16_t>(value & 0xFFF);
        m_trxreg.rrh = static_cast<uint16_t>((value >> 32) & 0xFFF);
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);
        if (m_trxdir == 0u || m_trxdir == 2u)
        {
            // Issue 023 step 2R: host->local and local->local transfers write their destination rectangle. DBP is
            // in 64-word blocks (32 per page); a destination not on a page boundary can reach one page further.
            const uint32_t page = m_bitbltbuf.dbp / 32u;
            const uint32_t x0 = m_trxpos.dsax, y0 = m_trxpos.dsay;
            const uint32_t x1 = x0 + std::max<uint32_t>(m_trxreg.rrw, 1u) - 1u;
            const uint32_t y1 = y0 + std::max<uint32_t>(m_trxreg.rrh, 1u) - 1u;
            noteDisplayWriteUnlocked(page, m_bitbltbuf.dbw, m_bitbltbuf.dpsm, x0, y0, x1, y1);
            m_pictureTarget[page & 0x1FFu] = 0u; // issue 023 step 2K: not drawn for a field
            if (m_bitbltbuf.dbp % 32u != 0u)
                noteDisplayWriteUnlocked(page + 1u, m_bitbltbuf.dbw, m_bitbltbuf.dpsm, x0, y0, x1, y1);
            if (m_collectWritePages)
            {
                // Issue 049 v3.7: the pages a local copy or an upload writes are noted for takeWrittenPages() (the
                // picture GS needs both).
                noteWrittenPagesUnlocked(page, m_bitbltbuf.dbw, m_bitbltbuf.dpsm, x0, y0, x1, y1);
                if (m_bitbltbuf.dbp % 32u != 0u)
                    noteWrittenPagesUnlocked(page + 1u, m_bitbltbuf.dbw, m_bitbltbuf.dpsm, x0, y0, x1, y1);
            }
        }

        if (m_backend)
        {
            GSTransferCommand command{};
            command.bitbltbuf = m_bitbltbuf;
            command.trxpos = m_trxpos;
            command.trxreg = m_trxreg;
            command.direction = m_trxdir;
            m_backend->BeginTransfer(command);
        }
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        if (m_backend)
            m_backend->TextureFlush();
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
            if (texaIndex < 24u)
            {
                RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                             << " value=0x" << std::hex << value
                                             << " ta0=0x" << ((value >> 0) & 0xFFu)
                                             << " aem=" << ((value >> 15) & 0x1u)
                                             << " ta1=0x" << ((value >> 32) & 0xFFu)
                                             << std::dec
                                             << std::endl);
            }
        });
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t lo = static_cast<uint32_t>(m_privRegs->siglblid & 0xFFFFFFFF);
            lo = (lo & ~mask) | (id & mask);
            m_privRegs->siglblid = (m_privRegs->siglblid & 0xFFFFFFFF00000000ULL) | lo;
            m_privRegs->csr.fetch_or(0x1);
        }
        break;
    }
    case GS_REG_FINISH:
    {
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
            m_privRegs->csr.fetch_or(0x2);
        break;
    }
    case GS_REG_LABEL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (m_privRegs)
            m_privRegs->dispfb1 = value;
        break;
    case 0x5a:
        if (m_privRegs)
            m_privRegs->display1 = value;
        break;
    case 0x5b:
        if (m_privRegs)
            m_privRegs->dispfb2 = value;
        break;
    case 0x5c:
        if (m_privRegs)
            m_privRegs->display2 = value;
        break;
    case 0x5f:
        if (m_privRegs)
            m_privRegs->bgcolor = value;
        break;
    default:
        break;
    }

    recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
        if (debugIndex < 96u)
        {
            RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                         << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                         << " vtxCount=" << m_vtxCount
                                         << std::endl);
        }
    });

    int needed = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        break;
    case GS_PRIM_LINE:
        needed = 2;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        break;
    case GS_PRIM_TRISTRIP:
        needed = 3;
        break;
    case GS_PRIM_TRIFAN:
        needed = 3;
        break;
    case GS_PRIM_SPRITE:
        needed = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend)
    {
        GSPrimitiveBatch batch = buildDrawBatch(needed);
        updatePreferredDisplaySourceForDraw(batch);
        noteDrawWriteUnlocked(batch.state.context, &batch); // issue 023 steps 2R, 2K; issue 009 v4.2
        // DW5XL-DEBUG issue 023: PS2X_VBL_DRAW_TRACE=1 counts draws into the displayed frame buffer and elsewhere;
        // the EE scheduler prints and resets the counts at every VBlankStart/VBlankEnd (guest order with
        // PS2X_GS_ASYNC=0 PS2X_VU1_ASYNC=0).
        {
            static const bool s_vblDrawTrace = [] { const char *v = std::getenv("PS2X_VBL_DRAW_TRACE"); return v && *v && *v != '0'; }();
            if (s_vblDrawTrace && m_privRegs)
            {
                const bool toDisplay = batch.state.context.frame.fbp == static_cast<uint32_t>(m_privRegs->dispfb1 & 0x1FFu);
                (toDisplay ? g_dw5xlVblDisplayDraws : g_dw5xlVblOtherDraws).fetch_add(1u, std::memory_order_relaxed);
                if (toDisplay)
                    g_dw5xlDisplayDrawsTotal.fetch_add(1u, std::memory_order_relaxed);
                if (toDisplay && g_dw5xlEeCyclePtr)
                {
                    const uint64_t cycle = *g_dw5xlEeCyclePtr;
                    if (g_dw5xlDisplayFirstCycle.load(std::memory_order_relaxed) == UINT64_MAX)
                        g_dw5xlDisplayFirstCycle.store(cycle, std::memory_order_relaxed);
                    g_dw5xlDisplayLastCycle.store(cycle, std::memory_order_relaxed);
                }
            }
        }
        if (GSTrace::enabled())
        {
            const uint64_t traceTick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
            GSTrace::setTick(traceTick);
            GSTrace::drawPrimitive(batch, traceTick);
        }
        m_backend->Submit(batch);
        recordDrawDebugEventUnlocked(needed);
    }

    switch (m_prim.type)
    {
    case GS_PRIM_LINE:
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_SPRITE:
    case GS_PRIM_POINT:
        m_vtxCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxCount = 1;
        break;
    case GS_PRIM_TRISTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    case GS_PRIM_TRIFAN:
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    default:
        m_vtxCount = 0;
        break;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_backend)
        m_backend->UploadImage(data, sizeBytes);
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    const GSContext &context = m_ctx[(contextIndex != 0u) ? 1 : 0];
    noteDrawWriteUnlocked(context); // issue 023 step 2R: a clear is a draw over the scissor
    return m_backend && m_backend->ClearFramebuffer(context, rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    noteDrawWriteUnlocked(activeContext()); // issue 023 step 2R
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    if (!backend)
        backend = std::make_unique<GSCpuBackend>();

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
    m_allPagesChanged.store(true, std::memory_order_release); // issue 049 v3.7: another renderer's memory
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
    m_allPagesChanged.store(true, std::memory_order_release); // issue 049 v3.7: not collected page by page
}

GSPrimitiveBatch GS::buildDrawBatch(int vertexCount) const
{
    GSPrimitiveBatch batch{};
    batch.vertexCount = static_cast<uint8_t>(std::min(vertexCount, 3));
    for (int i = 0; i < batch.vertexCount; ++i)
        batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
    batch.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    batch.state.prim = m_prim;
    batch.state.texa = m_texa;
    batch.state.texclut = m_texclut;
    batch.state.pabe = m_pabe;
    batch.state.scanmsk = m_scanmsk;
    batch.state.dimx = m_dimx;
    batch.state.dthe = m_dthe;
    batch.state.colclamp = m_colclamp;
    batch.state.fogR = m_fogR;
    batch.state.fogG = m_fogG;
    batch.state.fogB = m_fogB;
    batch.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.tw, 10u));
    batch.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.th, 10u));
    const uint64_t tex1 = batch.state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    batch.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    return batch;
}

void GS::updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
        m_hasPreferredDisplaySource = false;
    if (state.prim.type != GS_PRIM_SPRITE || batch.vertexCount < 2u)
        return;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
    }
}

void GS::setResolutionScale(uint32_t scale)
{
    std::lock_guard<std::mutex> lock(m_backendLifetimeMutex);
    if (m_backend)
    {
        const uint32_t before = m_backend->GetResolutionScale();
        m_backend->SetResolutionScale(scale);
        if (m_backend->GetResolutionScale() != before)
            m_allPagesChanged.store(true, std::memory_order_release); // issue 049 v3.7: the renderer's copies start anew
    }
    m_forceFieldRead.store(true, std::memory_order_release); // issue 023 2R: the new output needs a fresh read
}

uint32_t GS::getResolutionScale() const
{
    std::lock_guard<std::mutex> lock(m_backendLifetimeMutex);
    if (m_backend)
    {
        return m_backend->GetResolutionScale();
    }
    return 1;
}

void GS::setAASamples(uint32_t samples)
{
    std::lock_guard<std::mutex> lock(m_backendLifetimeMutex);
    if (m_backend)
    {
        const uint32_t before = m_backend->GetAASamples();
        m_backend->SetAASamples(samples);
        if (m_backend->GetAASamples() != before)
            m_allPagesChanged.store(true, std::memory_order_release); // issue 049 v3.7
    }
    m_forceFieldRead.store(true, std::memory_order_release); // issue 023 2R: the new output needs a fresh read
}

uint32_t GS::getAASamples() const
{
    std::lock_guard<std::mutex> lock(m_backendLifetimeMutex);
    return m_backend ? m_backend->GetAASamples() : 1u;
}

// Issue 068: the renderer's limit of samples a pixel on this graphics card (4 without a renderer: no anti-aliasing).
uint32_t GS::getAASampleLimit() const
{
    std::lock_guard<std::mutex> lock(m_backendLifetimeMutex);
    return m_backend ? m_backend->GetAASampleLimit() : 4u;
}

// Issue 068: the most anti-aliasing that has an effect at the render scale as it is now (1: none has).
uint32_t GS::getMaxAASamples() const
{
    std::lock_guard<std::mutex> lock(m_backendLifetimeMutex);
    if (!m_backend)
        return 1u;
    return ps2x::gs::aa::most(ps2x::gs::aa::samplesNeeded(m_backend->GetResolutionScale()), m_backend->GetAASampleLimit());
}
