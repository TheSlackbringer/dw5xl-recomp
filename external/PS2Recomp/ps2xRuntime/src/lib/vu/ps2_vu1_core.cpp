#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_device_queue.h"
#include "runtime/ps2_profile_markers.h"
#include "ps2_vu1_detail.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <vector>
#include <ps2_log.h>

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    // Claims the lowest free slot of an N-entry pipeline; -1 when full.
    template <uint32_t N>
    int claimSlot(uint32_t &mask)
    {
        const uint32_t freeSlots = ~mask & ((1u << N) - 1u);
        if (freeSlots == 0u)
            return -1;
        const int slot = std::countr_zero(freeSlots);
        mask |= 1u << slot;
        return slot;
    }

    // What an FMAC upper instruction computes per lane, from its normalized
    // operands: A is VS (VS crossed for OPMULA/OPMSUB), B the broadcast lane,
    // Q, I, VT, or VT crossed. Mirrors calculateFmacExactResult.
    enum class FmacOp : uint8_t
    {
        None,
        Add,      // A + B
        Sub,      // A - B
        Mul,      // A * B
        MAdd,     // ACC + A * B
        MSub,     // ACC - A * B
        OuterMul, // A * B, w = 0 (OPMULA)
        OuterMSub // ACC - A * B, w = 0 (OPMSUB)
    };

    enum class FmacSource : uint8_t
    {
        Broadcast,
        Q,
        I,
        Full,
        Cross,
    };

    struct FmacDecode
    {
        FmacOp op = FmacOp::None;
        FmacSource source = FmacSource::Full;
        uint8_t broadcast = 0;
    };

    FmacDecode decodeFmac(uint32_t upper)
    {
        const uint32_t op = upper & 0x3Fu;
        const bool special = op >= 0x3Cu;
        const uint32_t code = special ? ((upper & 3u) | ((upper >> 4) & 0x7Cu)) : op;
        const uint8_t bc = static_cast<uint8_t>(code & 3u);
        if (code <= 0x03u)
            return {FmacOp::Add, FmacSource::Broadcast, bc};
        if (code <= 0x07u)
            return {FmacOp::Sub, FmacSource::Broadcast, bc};
        if (code <= 0x0Bu)
            return {FmacOp::MAdd, FmacSource::Broadcast, bc};
        if (code <= 0x0Fu)
            return {FmacOp::MSub, FmacSource::Broadcast, bc};
        if (code >= 0x18u && code <= 0x1Bu)
            return {FmacOp::Mul, FmacSource::Broadcast, bc};
        switch (code)
        {
        case 0x1Cu: return {FmacOp::Mul, FmacSource::Q};
        case 0x1Eu: return {FmacOp::Mul, FmacSource::I};
        case 0x20u: return {FmacOp::Add, FmacSource::Q};
        case 0x21u: return {FmacOp::MAdd, FmacSource::Q};
        case 0x22u: return {FmacOp::Add, FmacSource::I};
        case 0x23u: return {FmacOp::MAdd, FmacSource::I};
        case 0x24u: return {FmacOp::Sub, FmacSource::Q};
        case 0x25u: return {FmacOp::MSub, FmacSource::Q};
        case 0x26u: return {FmacOp::Sub, FmacSource::I};
        case 0x27u: return {FmacOp::MSub, FmacSource::I};
        case 0x28u: return {FmacOp::Add, FmacSource::Full};
        case 0x29u: return {FmacOp::MAdd, FmacSource::Full};
        case 0x2Au: return {FmacOp::Mul, FmacSource::Full};
        case 0x2Cu: return {FmacOp::Sub, FmacSource::Full};
        case 0x2Du: return {FmacOp::MSub, FmacSource::Full};
        case 0x2Eu: return {special ? FmacOp::OuterMul : FmacOp::OuterMSub, FmacSource::Cross};
        default: return {};
        }
    }

    bool isProductSum(FmacOp op)
    {
        return op == FmacOp::MAdd || op == FmacOp::MSub || op == FmacOp::OuterMSub;
    }

    inline int nextSlot(uint32_t &bits)
    {
        const int slot = std::countr_zero(bits);
        bits &= bits - 1u;
        return slot;
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_flagPipeline = {};
    m_fdiv = {};
    m_efu = {};
    m_storePipeline = {};
    m_xgkick.reset();
    m_ready = {};
    m_efuResourceReady = 0;
    m_nextCommitCycle = std::numeric_limits<uint64_t>::max();
    m_writebackHorizon = 0;
    m_flagMask = 0;
    m_efuMask = 0;
    m_storeMask = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

void VU1Interpreter::resetMicroExecution()
{
    // FBRST stops micro execution; it does not initialise the VU register file.
    // Retain PC and cycle so this differs from a machine/power-on reset.
    resetScheduler();
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.dBitEnabled = false;
    m_state.tBitEnabled = false;
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4], uint32_t &productSticky)
{
    productSticky = 0u;
    const FmacDecode fmac = decodeFmac(m_currentUpperInstruction);
    const bool single = fmac.op == FmacOp::Add || fmac.op == FmacOp::Sub ||
                        fmac.op == FmacOp::Mul || fmac.op == FmacOp::OuterMul;
    const bool productSum = isProductSum(fmac.op);


    // Operands as calculateFmacExactResult derives them, from the values
    // execUpper already normalized.
    bool haveOperands = false;
    double a[4]{}, b[4]{}, acc[4]{};
    auto gatherOperands = [&]()
    {
        if (haveOperands)
            return;
        haveOperands = true;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const bool cross = fmac.source == FmacSource::Cross;
        for (uint32_t lane = 0; lane < 4u; ++lane)
        {
            a[lane] = m_fmacVs[cross ? crossLeft[lane] : lane];
            acc[lane] = m_fmacAcc[lane];
        }
        switch (fmac.source)
        {
        case FmacSource::Broadcast:
            for (uint32_t lane = 0; lane < 4u; ++lane)
                b[lane] = m_fmacVt[fmac.broadcast];
            break;
        case FmacSource::Q:
            for (uint32_t lane = 0; lane < 4u; ++lane)
                b[lane] = m_fmacQ;
            break;
        case FmacSource::I:
            for (uint32_t lane = 0; lane < 4u; ++lane)
                b[lane] = m_fmacI;
            break;
        case FmacSource::Full:
            for (uint32_t lane = 0; lane < 4u; ++lane)
                b[lane] = m_fmacVt[lane];
            break;
        case FmacSource::Cross:
            for (uint32_t lane = 0; lane < 4u; ++lane)
                b[lane] = m_fmacVt[crossRight[lane]];
            break;
        }
    };

    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        if (productSum)
        {
            // Every product condition accumulates into the sticky flags (the
            // current flags come from the sum). A float product is exact in
            // double.
            gatherOperands();
            float ignored = 0.0f;
            productSticky |= normalizeFmacExactResult(ignored, a[component] * b[component]) & 0xFu;
        }

        // With a single rounding toward zero, a normal result below FLT_MAX
        // means the exact result is nonzero, same-signed and in range: the
        // exact check below would only report the sign and keep the value.
        if (single)
        {
            uint32_t bits = 0;
            std::memcpy(&bits, &result[component], sizeof(bits));
            const uint32_t exponent = (bits >> 23) & 0xFFu;
            if (exponent != 0u && exponent != 0xFFu && (bits & 0x7FFFFFFFu) != 0x7F7FFFFFu)
            {
                laneFlags[component] = (bits & 0x80000000u) != 0u ? 0x2u : 0u;
                continue;
            }
            // Operands are zero or normal, so a sum or difference is a
            // multiple of the smallest denormal: one that rounds to zero is
            // exactly zero, signed by the same IEEE rule as the exact sum.
            if ((bits & 0x7FFFFFFFu) == 0u && (fmac.op == FmacOp::Add || fmac.op == FmacOp::Sub))
            {
                laneFlags[component] = (bits & 0x80000000u) != 0u ? 0x3u : 0x1u;
                continue;
            }
        }

        if (fmac.op == FmacOp::None)
        {
            uint32_t flags = 0u;
            result[component] = normalizeResult(result[component], flags);
            laneFlags[component] = static_cast<uint8_t>(flags);
            continue;
        }

        // The exact result in double classifies like the long double one: a
        // float product is exact in double, and zero, sign and FLT_MIN are
        // preserved by rounding toward zero. Only a sum that rounds to exactly
        // FLT_MAX may hide an overflow, so that case takes the long double.
        gatherOperands();
        const double product = a[component] * b[component];
        double exactResult = 0.0;
        switch (fmac.op)
        {
        case FmacOp::Add: exactResult = a[component] + b[component]; break;
        case FmacOp::Sub: exactResult = a[component] - b[component]; break;
        case FmacOp::Mul: exactResult = product; break;
        case FmacOp::MAdd: exactResult = acc[component] + product; break;
        case FmacOp::MSub: exactResult = acc[component] - product; break;
        case FmacOp::OuterMul: exactResult = component == 3u ? 0.0 : product; break;
        case FmacOp::OuterMSub: exactResult = component == 3u ? 0.0 : acc[component] - product; break;
        case FmacOp::None: break;
        }
        if (std::fabs(exactResult) == static_cast<double>(std::numeric_limits<float>::max()))
        {
            long double preciseResult = 0.0L;
            calculateFmacExactResult(component, preciseResult);
            laneFlags[component] = normalizeFmacExactResult(result[component], preciseResult);
        }
        else
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
        }
    }
}

template <typename Real>
bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               Real &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<Real>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const Real q = operand(m_state.q);
    const Real i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? Real(0)
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? Real(0)
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

template <typename Real>
uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  Real exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const Real magnitude = std::fabs(exactResult);
    const Real maximum = static_cast<Real>(std::numeric_limits<float>::max());
    const Real minimum = static_cast<Real>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == Real(0))
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }
    queueFmacFlags(mac, status, extraSticky);
}

void VU1Interpreter::queueFmacFlags(uint32_t mac, uint32_t status, uint32_t extraSticky)
{
    const int slot = claimSlot<kMaxFlagEntries>(m_flagMask);
    if (slot < 0)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    FlagPipelineEntry *entry = &m_flagPipeline[static_cast<uint32_t>(slot)];

    *entry = {};
    entry->valid = true;
    entry->issueCycle = m_cycle;
    entry->readyCycle = m_cycle + kFmacLatency;
    noteReadyCycle(entry->readyCycle);
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    uint32_t productSticky = 0u;
    normalizeFmacResult(result, dest, laneFlags, productSticky);
    updateFmacFlags(laneFlags, dest, productSticky);
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    uint32_t productSticky = 0u;
    normalizeFmacResult(result, dest, laneFlags, productSticky);
    updateFmacFlags(laneFlags, dest, productSticky);
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    for (uint32_t bits = m_flagMask; bits != 0u;)
    {
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<uint32_t>(nextSlot(bits))];
        if (entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    if (const int slot = claimSlot<kMaxFlagEntries>(m_flagMask); slot >= 0)
    {
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<uint32_t>(slot)];
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            noteReadyCycle(entry.readyCycle);
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    if (const int slot = claimSlot<kMaxFlagEntries>(m_flagMask); slot >= 0)
    {
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<uint32_t>(slot)];
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            noteReadyCycle(entry.readyCycle);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    for (uint32_t bits = m_flagMask; bits != 0u;)
    {
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<uint32_t>(nextSlot(bits))];
        if (entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    if (const int slot = claimSlot<kMaxFlagEntries>(m_flagMask); slot >= 0)
    {
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<uint32_t>(slot)];
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            noteReadyCycle(entry.readyCycle);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    noteReadyCycle(m_fdiv.readyCycle);
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    if (const int slot = claimSlot<2u>(m_efuMask); slot >= 0)
    {
        ScalarPipelineEntry &entry = m_efu[static_cast<uint32_t>(slot)];
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            noteReadyCycle(entry.readyCycle);
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if (const int slot = claimSlot<kMaxPendingStores>(m_storeMask); slot >= 0)
    {
        PendingStore &store = m_storePipeline[static_cast<uint32_t>(slot)];
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            noteReadyCycle(store.readyCycle);
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::commitReadyPipelines()
{
    if (m_cycle >= m_nextCommitCycle)
        commitDuePipelines();
}

void VU1Interpreter::commitDuePipelines()
{
    uint64_t next = std::numeric_limits<uint64_t>::max();

    for (uint32_t bits = m_flagMask; bits != 0u;)
    {
        const int slot = nextSlot(bits);
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<uint32_t>(slot)];
        if (entry.readyCycle > m_cycle)
        {
            next = std::min(next, entry.readyCycle);
            continue;
        }

        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
        entry = {};
        m_flagMask &= ~(1u << slot);
    }

    if (m_fdiv.valid)
    {
        if (m_fdiv.readyCycle <= m_cycle)
        {
            m_state.q = m_fdiv.value;
            const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
            m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            m_fdiv = {};
        }
        else
        {
            next = std::min(next, m_fdiv.readyCycle);
        }
    }

    for (uint32_t bits = m_efuMask; bits != 0u;)
    {
        const int slot = nextSlot(bits);
        ScalarPipelineEntry &entry = m_efu[static_cast<uint32_t>(slot)];
        if (entry.readyCycle > m_cycle)
        {
            next = std::min(next, entry.readyCycle);
            continue;
        }
        m_state.p = entry.value;
        entry = {};
        m_efuMask &= ~(1u << slot);
    }

    for (uint32_t bits = m_storeMask; bits != 0u;)
    {
        const int slot = nextSlot(bits);
        PendingStore &store = m_storePipeline[static_cast<uint32_t>(slot)];
        if (store.readyCycle > m_cycle)
        {
            next = std::min(next, store.readyCycle);
            continue;
        }
        if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
        {
            uint32_t oldWords[4]{};
            std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((store.laneMask & laneForComponent(component)) != 0u)
                    oldWords[component] = store.words[component];
            }
            std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
        }
        store = {};
        m_storeMask &= ~(1u << slot);
    }

    m_nextCommitCycle = next;
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t qwordSource = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
        if (qwordSource + 16u <= m_activeVuDataSize)
        {
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + qwordSource, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + i) % m_activeVuDataSize;
                m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    if (m_gifCapture)
    {
        const uint32_t size = m_xgkick.totalBytes;
        const auto *sizeBytes = reinterpret_cast<const uint8_t *>(&size);
        m_gifCapture->insert(m_gifCapture->end(), sizeBytes, sizeBytes + sizeof(size));
        m_gifCapture->insert(m_gifCapture->end(), m_xgkick.packet.data(), m_xgkick.packet.data() + size);
        if (m_verifyShadow)
        {
            m_xgkick.active = false;
            return;
        }
    }

    // Opt-in bounded debugging only: retain exact produced packet and VU state.
    // No interpretation, rewriting or timing changes occur when disabled.
    static const char *capturePrefix = std::getenv("PS2X_XGKICK_CAPTURE");
    static const uint64_t captureFrom = std::getenv("PS2X_XGKICK_FROM")
        ? std::strtoull(std::getenv("PS2X_XGKICK_FROM"), nullptr, 0) : 4500u;
    static const uint64_t captureTo = std::getenv("PS2X_XGKICK_TO")
        ? std::strtoull(std::getenv("PS2X_XGKICK_TO"), nullptr, 0) : 4505u;
    static uint32_t captured = 0u;
    if (capturePrefix && *capturePrefix && m_activeMemory && captured < 16u)
    {
        const uint64_t tick = m_activeMemory->gs().vsyncTick.load(std::memory_order_acquire);
        if (tick >= captureFrom && tick <= captureTo)
        {
            const uint32_t index = captured++;
            const std::string stem = std::string(capturePrefix) + "." + std::to_string(index);
            const auto dump = [&](const char *suffix, const void *data, size_t size)
            {
                const std::string path = stem + suffix;
                if (FILE *file = std::fopen(path.c_str(), "wb"))
                {
                    std::fwrite(data, 1u, size, file);
                    std::fclose(file);
                }
            };
            dump(".gif", m_xgkick.packet.data(), m_xgkick.totalBytes);
            dump(".code", m_activeMemory->getVU1Code(), PS2_VU1_CODE_SIZE);
            dump(".data", m_activeVuData, m_activeVuDataSize);
            if (FILE *file = std::fopen((stem + ".txt").c_str(), "w"))
            {
                std::fprintf(file, "tick=%llu pc=%04x source=%04x bytes=%u cycle=%llu top=%u itop=%u\n",
                    static_cast<unsigned long long>(tick), m_state.pc, m_xgkick.sourceAddress,
                    m_xgkick.totalBytes, static_cast<unsigned long long>(m_cycle), m_state.top, m_state.itop);
                for (unsigned i = 0; i < 16u; ++i)
                    std::fprintf(file, "vi%u=%04x\n", i, static_cast<unsigned>(m_state.vi[i]));
                for (unsigned i = 0; i < 32u; ++i)
                    std::fprintf(file, "vf%u=%g,%g,%g,%g\n", i,
                        m_state.vf[i][0], m_state.vf[i][1], m_state.vf[i][2], m_state.vf[i][3]);
                std::fclose(file);
            }
        }
    }

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    // XGKICK sources VU data memory at (VI[Is] & 0x3FF) * 16 (16 KB wrap).
    const uint32_t sourceAddress = ((qwordAddress & 0x3FFu) * 16u) % m_activeVuDataSize;
    m_xgkick.reset();
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
    {
        if (m_unit == Unit::VU1 && ps2x::device::workerShouldCancelVu1())
            break;
        // With no XGKICK in flight a cycle does nothing until the next
        // pipeline commit, so skip straight to the cycle before it.
        if (!m_xgkick.active)
        {
            const uint64_t idleEnd = std::min(targetCycle, m_nextCommitCycle) - 1u;
            if (idleEnd > m_cycle)
                m_cycle = idleEnd;
        }
        advanceOneCycle();
    }
}

bool VU1Interpreter::pipelinesPending() const
{
    return m_xgkick.active || m_nextCommitCycle != std::numeric_limits<uint64_t>::max() ||
           m_writebackHorizon > m_cycle;
}

// The PATH1 copy at the end of a run, several quadwords at a time (issue 025 v9, C3a). Only inside a GIFtag's
// payload (tags take the stepped path) and only up to the cycle before the next pipeline commit, which could change
// VU data the packet still reads. Bytes, cycle count and credit are exactly those of the stepped loop: one quadword
// per two cycles (progressXgkick), the j-th of them on cycle m_cycle + 2j - credit.
bool VU1Interpreter::copyXgkickPayloadInBulk()
{
    if (!m_activeVuData || m_activeVuDataSize == 0u || m_xgkick.currentTagEnd == 0u ||
        m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        return false;
    constexpr uint64_t kMaxQwords = 64u; // cancellation is checked between steps
    const uint64_t credit = m_xgkick.cycleCredit;
    uint64_t qwords = std::min<uint64_t>((m_xgkick.currentTagEnd - m_xgkick.copiedBytes) / 16u, kMaxQwords);
    if (m_nextCommitCycle != std::numeric_limits<uint64_t>::max())
    {
        // A commit applies at the start of its cycle, before that cycle's copy: stay strictly before it.
        if (m_nextCommitCycle <= m_cycle)
            return false;
        qwords = std::min(qwords, (m_nextCommitCycle - m_cycle - 1u + credit) / 2u);
    }
    if (qwords == 0u)
        return false;

    const uint32_t bytes = static_cast<uint32_t>(qwords * 16u);
    for (uint32_t done = 0; done < bytes;)
    {
        const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + done) % m_activeVuDataSize;
        const uint32_t n = std::min(bytes - done, m_activeVuDataSize - source);
        std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes + done, m_activeVuData + source, n);
        done += n;
    }
    m_xgkick.copiedBytes += bytes;
    m_xgkick.cycleCredit = 0u;
    m_cycle += 2u * qwords - credit;
    m_state.cycles = m_cycle;
    if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
    {
        if (m_xgkick.currentTagEop)
            finishXgkick();
        else
        {
            m_xgkick.currentTagEnd = 0u;
            m_xgkick.currentTagEop = false;
        }
    }
    return true;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
    {
        if (m_unit == Unit::VU1 && ps2x::device::workerShouldCancelVu1())
            break;
        if (m_xgkick.active && copyXgkickPayloadInBulk())
            continue;
        if (!m_xgkick.active)
        {
            uint64_t next = m_nextCommitCycle;
            if (m_writebackHorizon > m_cycle)
                next = std::min(next, m_writebackHorizon);
            if (next > m_cycle + 1u)
                m_cycle = next - 1u;
        }
        advanceOneCycle();
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    for (uint32_t index = 0; index < decoded.readSlotCount; ++index)
        ready = std::max(ready, m_ready[decoded.readSlots[index]]);

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    for (uint32_t index = 0; index < decoded.writeSlotCount; ++index)
        m_ready[decoded.writeSlots[index]] = m_cycle + decoded.writeLatencies[index];
    if (decoded.writeSlotCount != 0u)
        m_writebackHorizon = std::max(m_writebackHorizon, m_cycle + decoded.maxWriteLatency);
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        // EFU (PCSX2 LowerOP_T3_xx): ESADD 70, ERSADD 71, ELENG 72, ERLENG 73, EATANxy 74, EATANxz 75, ESUM 76, ESQRT 78,
        // ERSQRT 79, ERCPR 7A, ESIN 7C, EATAN 7D, EEXP 7E (77 is invalid)
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C:
            usage.latency = 29u;
            break;
        case 0x7E:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }

    // Hazard slots, matching the checks calculatePairReadyCycle and
    // markPairWrites used to derive from the usages on every issue.
    auto addRead = [&decoded](uint32_t slot)
    {
        decoded.readSlots[decoded.readSlotCount++] = static_cast<uint8_t>(slot);
    };
    for (const InstructionUsage *usage : {&decoded.upperUsage, &decoded.lowerUsage})
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            if (access.reg == 0u)
                continue; // VF0 is never written, so never pending.
            for (uint32_t component = 0; component < 4u; ++component)
                if ((access.lanes & laneForComponent(component)) != 0u)
                    addRead(kReadyVfBase + access.reg * 4u + component);
        }
        for (uint32_t bits = usage->viRead & 0xFFFEu; bits != 0u; bits &= bits - 1u)
            addRead(kReadyViBase + static_cast<uint32_t>(std::countr_zero(bits)));
        for (uint32_t component = 0; component < 4u; ++component)
            if ((usage->accRead & laneForComponent(component)) != 0u)
                addRead(kReadyAccBase + component);
    }

    auto addWrite = [&decoded](uint32_t slot, uint32_t latency)
    {
        decoded.writeSlots[decoded.writeSlotCount] = static_cast<uint8_t>(slot);
        decoded.writeLatencies[decoded.writeSlotCount] = static_cast<uint8_t>(latency);
        decoded.maxWriteLatency = std::max(decoded.maxWriteLatency, static_cast<uint8_t>(latency));
        ++decoded.writeSlotCount;
    };
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u ? decoded.lowerUsage.vfLatency
                                                                    : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                addWrite(kReadyVfBase + lowerWrite.reg * 4u + component, latency);
    }
    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u ? decoded.upperUsage.vfLatency
                                                                    : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                addWrite(kReadyVfBase + upperWrite.reg * 4u + component, latency);
    }
    const uint32_t viLatency = decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency
                                                                  : decoded.lowerUsage.latency;
    for (uint32_t bits = decoded.lowerUsage.viWrite & 0xFFFEu; bits != 0u; bits &= bits - 1u)
        addWrite(kReadyViBase + static_cast<uint32_t>(std::countr_zero(bits)), viLatency);
    for (uint32_t component = 0; component < 4u; ++component)
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            addWrite(kReadyAccBase + component, kAccForwardLatency);

    if ((decoded.lowerUsage.viWrite & 0xFFFEu) != 0u)
        decoded.firstViWrite = static_cast<uint8_t>(std::countr_zero(decoded.lowerUsage.viWrite & 0xFFFEu));
    return decoded;
}

// The same slots and latencies as decodeInstructionPair's readSlots /
// writeSlots, grouped per register for the lifted code's scheduler.
VU1Interpreter::LiftTiming VU1Interpreter::makeLiftTiming(const DecodedInstructionPair &decoded)
{
    LiftTiming t{};
    uint32_t groups = 0;
    for (const InstructionUsage *usage : {&decoded.upperUsage, &decoded.lowerUsage})
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            if (access.reg == 0u || access.lanes == 0u)
                continue;
            t.vfReg[groups] = access.reg;
            t.vfLanes[groups] = access.lanes;
            ++groups;
        }
        t.viRead = static_cast<uint16_t>(t.viRead | (usage->viRead & 0xFFFEu));
        t.accRead = static_cast<uint8_t>(t.accRead | usage->accRead);
    }
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg)
    {
        t.wReg[0] = lowerWrite.reg;
        t.wLanes[0] = lowerWrite.lanes;
        t.wLat[0] = decoded.lowerUsage.vfLatency != 0u ? decoded.lowerUsage.vfLatency : decoded.lowerUsage.latency;
    }
    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        t.wReg[1] = upperWrite.reg;
        t.wLanes[1] = upperWrite.lanes;
        t.wLat[1] = decoded.upperUsage.vfLatency != 0u ? decoded.upperUsage.vfLatency : decoded.upperUsage.latency;
    }
    t.viWrite = static_cast<uint16_t>(decoded.lowerUsage.viWrite & 0xFFFEu);
    t.viLat = decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
    t.accWrite = decoded.upperUsage.accWrite;
    t.maxLat = decoded.writeSlotCount != 0u ? decoded.maxWriteLatency : 0u;
    t.firstVi = decoded.firstViWrite;
    t.flags = static_cast<uint8_t>((decoded.lowerUsage.pipeline == PipelineFdiv ? kLiftFdiv : 0u) |
                                   (decoded.lowerUsage.pipeline == PipelineEfu ? kLiftEfu : 0u) |
                                   (decoded.lowerUsage.waitQ ? kLiftWaitQ : 0u) |
                                   (decoded.lowerUsage.waitP ? kLiftWaitP : 0u) |
                                   (decoded.lowerUsage.pipeline == PipelineXgkick ? kLiftXgkick : 0u) |
                                   (decoded.lowerUsage.delaysNextBranchRead ? kLiftBranchDelay : 0u));
    return t;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);
    m_liftTimingValid = false; // derived on demand by vl::LiftAccess::prepare

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

const VU1Interpreter::DecodedInstructionPair &VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return m_uncachedDecoded = decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return m_uncachedDecoded = decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return m_uncachedDecoded = decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

namespace
{
    // PS2X_VU1_CENSUS=<file> / PS2X_VU0_CENSUS=<file> (DW5XL-DEBUG, issue 025 adds VU0): at exit, write
    // per-(microcode hash, entry PC) run counts and VU cycles, and the microcode images (<file>.<hash>.bin).
    struct VuCensus
    {
        struct Entry
        {
            uint64_t runs = 0;
            uint64_t resumes = 0;
            uint64_t cycles = 0;
            uint64_t hostNs = 0;
            uint64_t maxHostNs = 0;
            uint64_t budgetExhaustions = 0;
            uint64_t abnormalStops = 0;
            uint32_t lastFinalPc = 0;
            uint64_t liftedRuns = 0;   // runs and resumes that executed translated code (issue 025)
            uint64_t liftedHostNs = 0; // their host time
        };
        std::string path;
        std::map<std::pair<uint64_t, uint32_t>, Entry> entries;
        std::map<uint64_t, std::vector<uint8_t>> images;
        uint64_t sinceDump = 0;
        std::chrono::steady_clock::time_point lastDumpTime = std::chrono::steady_clock::now();
        uint64_t lastHash = 0;
        uint32_t lastPc = 0;
        bool lastRunBudgetExhausted = false;
        bool lastRunAbnormalStop = false;
        const uint8_t *cachedCode = nullptr;
        uint64_t cachedGeneration = ~0ull;
        uint64_t cachedHash = 0;

        explicit VuCensus(const char *envName)
        {
            if (const char *env = std::getenv(envName))
                path = env;
        }
        ~VuCensus() { dump(); }
        bool enabled() const { return !path.empty(); }

        void maybeDump()
        {
            const auto now = std::chrono::steady_clock::now();
            if ((++sinceDump & 0x3FFFu) == 0u || now - lastDumpTime >= std::chrono::seconds(1))
            {
                dump();
                lastDumpTime = now;
            }
        }

        uint64_t hashOf(const uint8_t *code, uint32_t size, uint64_t generation)
        {
            if (code == cachedCode && generation == cachedGeneration)
                return cachedHash;
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < size; ++i)
                h = (h ^ code[i]) * 1099511628211ull;
            if (images.find(h) == images.end())
                images[h].assign(code, code + size);
            cachedCode = code;
            cachedGeneration = generation;
            cachedHash = h;
            return h;
        }

        void dump()
        {
            if (!enabled() || entries.empty())
                return;
            std::vector<std::pair<std::pair<uint64_t, uint32_t>, Entry>> sorted(entries.begin(), entries.end());
            std::sort(sorted.begin(), sorted.end(),
                      [](const auto &a, const auto &b) { return a.second.cycles > b.second.cycles; });
            uint64_t total = 0;
            for (const auto &e : sorted)
                total += e.second.cycles;
            if (FILE *f = std::fopen(path.c_str(), "w"))
            {
                std::fprintf(f, "# hash entryPC runs resumes cycles cumulative%% hostNs maxHostNs budgetExhaustions abnormalStops lastFinalPC liftedRuns liftedHostNs\n");
                uint64_t running = 0;
                for (const auto &e : sorted)
                {
                    running += e.second.cycles;
                    std::fprintf(f, "%016llx %04x %llu %llu %llu %.2f %llu %llu %llu %llu %04x %llu %llu\n", (unsigned long long)e.first.first,
                                 e.first.second, (unsigned long long)e.second.runs,
                                 (unsigned long long)e.second.resumes, (unsigned long long)e.second.cycles,
                                 total ? 100.0 * running / total : 0.0,
                                 (unsigned long long)e.second.hostNs,
                                 (unsigned long long)e.second.maxHostNs,
                                 (unsigned long long)e.second.budgetExhaustions,
                                 (unsigned long long)e.second.abnormalStops,
                                 e.second.lastFinalPc,
                                 (unsigned long long)e.second.liftedRuns,
                                 (unsigned long long)e.second.liftedHostNs);
                }
                std::fclose(f);
            }
            for (const auto &image : images)
            {
                char name[32];
                std::snprintf(name, sizeof(name), ".%016llx.bin", (unsigned long long)image.first);
                if (FILE *f = std::fopen((path + name).c_str(), "wb"))
                {
                    std::fwrite(image.second.data(), 1, image.second.size(), f);
                    std::fclose(f);
                }
            }
        }
    };

    VuCensus &census(VU1Interpreter::Unit unit)
    {
        static VuCensus vu1("PS2X_VU1_CENSUS");
        static VuCensus vu0("PS2X_VU0_CENSUS");
        return unit == VU1Interpreter::Unit::VU0 ? vu0 : vu1;
    }

    uint64_t codeGeneration(VU1Interpreter::Unit unit, const PS2Memory &memory)
    {
        return unit == VU1Interpreter::Unit::VU0 ? memory.getVU0CodeGeneration() : memory.getVU1CodeGeneration();
    }

#if defined(DW5XL_DEVELOPER_DIAGNOSTICS) && DW5XL_DEVELOPER_DIAGNOSTICS
    // DW5XL-DEBUG issue 025: the VU1 cycles of each run (not verifier shadow runs) for the device job markers.
    struct ProfileVu1Run
    {
        bool counted;
        uint32_t pc;
        const uint64_t &cycle;
        uint64_t before;
        ~ProfileVu1Run()
        {
            if (counted)
                ps2prof::addVu1(pc, cycle - before);
        }
    };
#endif
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
#if defined(DW5XL_DEVELOPER_DIAGNOSTICS) && DW5XL_DEVELOPER_DIAGNOSTICS
    const ProfileVu1Run profileRun{m_unit == Unit::VU1 && !m_verifyShadow, m_state.pc, m_cycle, m_cycle};
#endif
    if (census(m_unit).enabled() && memory)
    {
        VuCensus &c = census(m_unit);
        c.lastHash = c.hashOf(vuCode, codeSize, codeGeneration(m_unit, *memory));
        c.lastPc = m_state.pc;
        const uint64_t before = m_cycle;
        const auto hostBefore = std::chrono::steady_clock::now();
        run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        const uint64_t hostNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - hostBefore).count());
        VuCensus::Entry &e = c.entries[{c.lastHash, c.lastPc}];
        ++e.runs;
        e.cycles += m_cycle - before;
        e.hostNs += hostNs;
        e.maxHostNs = std::max(e.maxHostNs, hostNs);
        e.budgetExhaustions += c.lastRunBudgetExhausted ? 1u : 0u;
        e.abnormalStops += c.lastRunAbnormalStop ? 1u : 0u;
        e.lastFinalPc = m_state.pc;
        e.liftedRuns += m_lastRunLifted ? 1u : 0u;
        e.liftedHostNs += m_lastRunLifted ? hostNs : 0u;
        c.maybeDump();
        return;
    }
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
#if defined(DW5XL_DEVELOPER_DIAGNOSTICS) && DW5XL_DEVELOPER_DIAGNOSTICS
    const ProfileVu1Run profileRun{m_unit == Unit::VU1 && !m_verifyShadow, m_state.pc, m_cycle, m_cycle};
#endif
    if (census(m_unit).enabled())
    {
        VuCensus &c = census(m_unit);
        const uint64_t before = m_cycle;
        // Issue 025: a resume (MSCNT) is filed under the pc it continues from, so its program can be translated.
        const uint32_t resumePc = m_state.pc;
        const auto hostBefore = std::chrono::steady_clock::now();
        run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        const uint64_t hostNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - hostBefore).count());
        VuCensus::Entry &e = c.entries[{c.lastHash, resumePc}];
        ++e.resumes;
        e.cycles += m_cycle - before;
        e.hostNs += hostNs;
        e.maxHostNs = std::max(e.maxHostNs, hostNs);
        e.budgetExhaustions += c.lastRunBudgetExhausted ? 1u : 0u;
        e.abnormalStops += c.lastRunAbnormalStop ? 1u : 0u;
        e.lastFinalPc = m_state.pc;
        e.liftedRuns += m_lastRunLifted ? 1u : 0u;
        e.liftedHostNs += m_lastRunLifted ? hostNs : 0u;
        c.maybeDump();
        return;
    }
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    if (census(m_unit).enabled() && !m_verifyShadow)
    {
        census(m_unit).lastRunBudgetExhausted = false;
        census(m_unit).lastRunAbnormalStop = false;
    }
    // VU arithmetic rounds toward zero. Switch only when the caller's mode differs (on the device thread it
    // already is: the EE runs in round-toward-zero), keeping x87 and SSE coherent; restored on every return
    // (issue 025 v9, C2: MinGW's fesetround rewrote both control registers twice per run).
    const Ps2ScopedHostRounding vuRounding(FE_TOWARDZERO);
    // A lifted segment runs to its end; the cycle budget only bounds the
    // interpreter's time slice.
    // PS2X_VU1_RUN_CAPTURE=<prefix> (+ _PC=<entry pc>, _FROM=<tick>, _COUNT=<n>, default 8): saves the start of
    // VU1 runs (code, data, state) for offline benchmarks (dw5xl_vu1_lift_test benchcap). Game data: keep local.
    static const char *s_runCapture = std::getenv("PS2X_VU1_RUN_CAPTURE");
    if (s_runCapture && *s_runCapture && m_unit == Unit::VU1 && memory && !m_verifyShadow)
    {
        static const long s_capPc = std::getenv("PS2X_VU1_RUN_CAPTURE_PC") ? std::strtol(std::getenv("PS2X_VU1_RUN_CAPTURE_PC"), nullptr, 0) : -1;
        static const uint64_t s_capFrom = std::getenv("PS2X_VU1_RUN_CAPTURE_FROM") ? std::strtoull(std::getenv("PS2X_VU1_RUN_CAPTURE_FROM"), nullptr, 0) : 0u;
        static const uint32_t s_capCount = std::getenv("PS2X_VU1_RUN_CAPTURE_COUNT") ? static_cast<uint32_t>(std::strtoul(std::getenv("PS2X_VU1_RUN_CAPTURE_COUNT"), nullptr, 0)) : 8u;
        static uint32_t s_captured = 0u;
        if (s_captured < s_capCount && (s_capPc < 0 || static_cast<uint32_t>(s_capPc) == m_state.pc) &&
            memory->gs().vsyncTick.load(std::memory_order_acquire) >= s_capFrom &&
            !m_xgkick.active && m_nextCommitCycle == std::numeric_limits<uint64_t>::max() && m_writebackHorizon <= m_cycle)
        {
            const std::string stem = std::string(s_runCapture) + "." + std::to_string(s_captured++);
            const auto dump = [&](const char *suffix, const void *bytes, size_t size)
            {
                if (FILE *file = std::fopen((stem + suffix).c_str(), "wb"))
                {
                    std::fwrite(bytes, 1u, size, file);
                    std::fclose(file);
                }
            };
            dump(".code", vuCode, codeSize);
            dump(".data", vuData, dataSize);
            dump(".state", &m_state, sizeof(m_state));
        }
    }
    m_lastRunLifted = false;
    if (!m_verifyShadow && runLiftedChecked(vuCode, codeSize, vuData, dataSize, gs, memory))
    {
        m_lastRunLifted = true;
        return;
    }
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    bool resetCanceled = false;
    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (m_unit == Unit::VU1 && ps2x::device::workerShouldCancelVu1())
        {
            resetCanceled = true;
            break;
        }
        commitReadyPipelines();
        if (m_state.pc + 8u > codeSize)
            break;

        const DecodedInstructionPair &decoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (m_unit == Unit::VU1 && ps2x::device::workerShouldCancelVu1())
                break;
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;
        if (m_unit == Unit::VU1 && ps2x::device::workerShouldCancelVu1())
        {
            resetCanceled = true;
            break;
        }

        const uint8_t writtenVi = decoded.firstViWrite;
        const int32_t oldVi = writtenVi != 0u ? m_state.vi[writtenVi] : 0;

        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            // vf0 is constant. Microcode uses it as a discard destination to keep
            // only the MAC flags, so the lower instruction must still read (0,0,0,1).
            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        // VF, VI and ACC results are written back immediately: these
        // registers are interlocked, so calculatePairReadyCycle stalls every
        // reader until the result's latency has elapsed and an early value
        // can never be observed. (Flags, Q, P and stores are not interlocked
        // and keep their pipelines.)
        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (census(m_unit).enabled() && !m_verifyShadow)
    {
        census(m_unit).lastRunBudgetExhausted = !programEnded && m_cycle >= budgetEnd;
        census(m_unit).lastRunAbnormalStop = !programEnded && m_cycle < budgetEnd && !m_stopRequested;
    }
    if (programEnded && !resetCanceled)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
}
