// SPDX-License-Identifier: GPL-3.0-only
#include "gs_vulkan_scanout.h"

#include "runtime/gs/field_history.h"
#include "runtime/gs/gs_present_stats.h"
#include "runtime/ps2_stdio_pump.h"
#include "gs_interface.hpp"
#include "device.hpp"
#include "buffer.hpp"
#include "fence.hpp"
#include "runtime/gs/gs_read_ring.h"
#include "runtime/ps2_hold_trace.h"
#include "image.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>


namespace
{
constexpr unsigned hostWidth = 640, hostHeight = 512;
struct Circuit
{
    bool enabled = false;
    ParallelGS::DISPFBBits framebuffer{};
    ParallelGS::DISPLAYBits display{};
    unsigned width = 0, height = 0;
};

Circuit decodeCircuit(bool enabled, uint64_t framebuffer, uint64_t display, bool frameFields)
{
    Circuit result;
    result.framebuffer = ParallelGS::Reg64<ParallelGS::DISPFBBits>(framebuffer).desc;
    result.display = ParallelGS::Reg64<ParallelGS::DISPLAYBits>(display).desc;
    result.enabled = enabled && result.framebuffer.FBW != 0 && display != 0;
    if (!result.enabled) return result;
    result.width = (static_cast<unsigned>(result.display.DW) + 1u) /
                   (static_cast<unsigned>(result.display.MAGH) + 1u);
    result.height = (static_cast<unsigned>(result.display.DH) + 1u) /
                    (static_cast<unsigned>(result.display.MAGV) + 1u);
    if (frameFields) result.height = (result.height + 1u) / 2u;
    if (result.width < 64 || result.width > hostWidth || result.height < 64 || result.height > hostHeight)
    {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "GPU logical scanout supports 64..%u x 64..%u, got %ux%u",
                      hostWidth, hostHeight, result.width, result.height);
        throw VulkanGsScanoutUnsupported(msg);
    }
    return result;
}

bool noWeave()
{
    const char *value = std::getenv("PS2X_NO_WEAVE");
    return value && *value && *value != '0';
}

bool frameMetricsEnabled()
{
    static const bool enabled = [] {
        const char *value = std::getenv("PS2X_GS_FRAME_METRICS");
        return value && *value && *value != '0';
    }();
    return enabled;
}

// At most this many mapped reads wait for the window; older ones are dropped (the window shows the newest field).
constexpr size_t kMaxStagedReads = 4u;

// Maps a completed readback for finishVulkanGsPresent; the copy happens after the device lock is released.
// The read takes the slot's buffer with it: the slot's next readback gets another buffer (issue 023: reusing it
// while the read is still staged or being copied would overwrite pixels the window has not copied yet).
void consumeSlot(Vulkan::Device &device, VulkanGsScanoutState &state, VulkanGsScanoutState::RbSlot &slot)
{
    const auto *mapped = static_cast<const uint8_t *>(device.map_host_buffer(*slot.buf, Vulkan::MEMORY_ACCESS_READ_BIT));
    if (!mapped)
    {
        slot.pending = false;
        slot.image.reset();
        slot.fence.reset();
        slot.done.reset();
        return;
    }

    auto &metrics = state.metrics;
    if (frameMetricsEnabled())
    {
        ++metrics.consumed;
        if (metrics.hasConsumed && slot.vsyncTick < metrics.consumedTick)
            ++metrics.consumeBackwards;
        metrics.consumedTick = slot.vsyncTick;
        metrics.hasConsumed = true;
    }
    if (state.staged.size() >= kMaxStagedReads)
    {
        auto &oldest = state.staged.front();
        device.unmap_host_buffer(*oldest.buf, Vulkan::MEMORY_ACCESS_READ_BIT);
        state.keepFreeBuffer(std::move(oldest.buf));
        state.staged.erase(state.staged.begin());
    }
    VulkanGsScanoutState::StagedRead read;
    read.buf = std::move(slot.buf);
    read.mapped = mapped;
    read.w = slot.w;
    read.h = slot.h;
    read.displayFbp = slot.displayFbp;
    read.sourceFbp = slot.sourceFbp;
    read.vsyncTick = slot.vsyncTick;
    read.order = slot.order;
    read.tag = slot.tag;
    read.displayWidth = slot.displayWidth;
    read.displayHeight = slot.displayHeight;
    read.highResolution = slot.highResolution;
    read.frameFields = slot.frameFields;
    read.fieldMode = slot.fieldMode;
    read.fieldTarget = slot.fieldTarget;
    read.afterHandover = slot.afterHandover;
    state.staged.push_back(std::move(read));

    slot.buf.reset();
    slot.pending = false;
    slot.image.reset();
    slot.fence.reset();
    slot.done.reset();
}

// A readback buffer of `bytes`: a free one of that size, else a new one.
Vulkan::BufferHandle acquireReadbackBuffer(Vulkan::Device &device, VulkanGsScanoutState &state, VkDeviceSize bytes)
{
    for (size_t i = 0; i < state.freeBuffers.size(); ++i)
    {
        if (state.freeBuffers[i]->get_create_info().size == bytes)
        {
            Vulkan::BufferHandle buffer = std::move(state.freeBuffers[i]);
            state.freeBuffers.erase(state.freeBuffers.begin() + static_cast<std::ptrdiff_t>(i));
            return buffer;
        }
    }
    Vulkan::BufferCreateInfo bufferInfo{};
    bufferInfo.size = bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.domain = Vulkan::BufferDomain::CachedHost;
    return device.create_buffer(bufferInfo);
}
}

bool vulkanGsReadFinished(VulkanGsScanoutState::RbSlot &slot)
{
    if (!slot.done)
        return true; // no read on the card for this place
    if (!ps2x::hold::enabled())
        return slot.done->finished();
    const uint64_t from = ps2x::hold::nowNs();
    const bool finished = slot.done->finished();
    ps2x::hold::counters().fenceAsk[static_cast<size_t>(ps2x::hold::t_role)].add(ps2x::hold::nowNs() - from);
    return finished;
}

void collectVulkanGsReads(Vulkan::Device &device, VulkanGsScanoutState &state, uint64_t maxField)
{
    // Oldest pending readback first (the slot the next presentVulkanGs would reuse), in field order. A read that is
    // not finished stops the walk, so the window never gets a newer field before an older one; a read of a field
    // after maxField stops it too (issue 023 fix 2: it belongs to a later window frame).
    for (uint32_t k = 0; k < 3u; ++k)
    {
        auto &slot = state.slots[(state.ringIndex + k) % 3u];
        if (!slot.pending || !slot.fence)
            continue;
        if (slot.vsyncTick > maxField)
            break;
        if (!vulkanGsReadFinished(slot))
            break;
        consumeSlot(device, state, slot);
    }
}

ps2x::gs::ReadWait pendingReadWait(VulkanGsScanoutState &state, uint64_t field)
{
    for (uint32_t k = 0; k < 3u; ++k)
    {
        auto &slot = state.slots[(state.ringIndex + k) % 3u];
        if (slot.pending && slot.fence && slot.vsyncTick <= field && !vulkanGsReadFinished(slot))
            return ps2x::gs::ReadWait(slot.done);
    }
    return {};
}

namespace
{
    // What a read finds in the ring's oldest place (ps2x::gs::readPlace).
    ps2x::gs::ReadPlace oldestPlace(VulkanGsScanoutState &state, bool pictureRead)
    {
        auto &slot = state.slots[state.ringIndex];
        const bool finished = slot.pending && (!slot.fence || vulkanGsReadFinished(slot));
        return ps2x::gs::readPlace(slot.pending, finished, pictureRead);
    }
}

bool vulkanGsPictureReadHasPlace(VulkanGsScanoutState &state)
{
    return oldestPlace(state, true) != ps2x::gs::ReadPlace::Refuse;
}

void presentVulkanGs(ParallelGS::GSInterface &gs, Vulkan::Device &device,
                     VulkanGsScanoutState &state,
                     const GSPresentationRequest &request,
                     uint32_t outputScale,
                     bool flushBeforeVsync,
                     bool antiAliased,
                     bool pictureRead)
{
    using namespace ParallelGS;
    using namespace Vulkan;
    const bool metricsEnabled = frameMetricsEnabled();
    auto nowNs = []() -> uint64_t {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    auto &metrics = state.metrics;
    if (metricsEnabled) ++metrics.requests;
    auto pmode = Reg64<PMODEBits>(request.pmode).desc;
    const bool interlaced = (request.smode2 & 1u) != 0;
    const bool frameMode = (request.smode2 & 2u) != 0;
    const bool frameFields = interlaced && frameMode;
    const bool fieldMode = interlaced && !frameMode;
    Circuit first = decodeCircuit(pmode.EN1 != 0, request.dispfb1, request.display1, frameFields);
    Circuit second = decodeCircuit(pmode.EN2 != 0, request.dispfb2, request.display2, frameFields);
    if (!first.enabled && !second.enabled) return;
    pmode.EN1 = first.enabled; pmode.EN2 = second.enabled;

    const bool isPal = (first.enabled && (first.height > 224 || (first.display.DH + 1u) > 480)) ||
                       (second.enabled && (second.height > 224 || (second.display.DH + 1u) > 480)) ||
                       ((request.display1 >> 44) & 0x7FFu) >= 480 ||
                       ((request.display2 >> 44) & 0x7FFu) >= 480;

    static uint64_t s_lastLoggedTick = 0;
    if (!pictureRead && (request.vsyncTick == 0 || request.vsyncTick >= s_lastLoggedTick + 100u))
    {
        s_lastLoggedTick = request.vsyncTick;
        std::fprintf(stderr, "[vulkan:present] tick=%llu pmode=%llx smode2=%llx dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx -> c1=(%u,%u) c2=(%u,%u) isPal=%d\n",
                     (unsigned long long)request.vsyncTick, (unsigned long long)request.pmode, (unsigned long long)request.smode2,
                     (unsigned long long)request.dispfb1, (unsigned long long)request.display1,
                     (unsigned long long)request.dispfb2, (unsigned long long)request.display2,
                     first.width, first.height, second.width, second.height, (int)isPal);
    }

    auto &priv = gs.get_priv_register_state();
    priv.pmode = pmode;
    priv.bgcolor = Reg64<BGCOLORBits>(request.bgcolor).desc;
    priv.smode1 = {};
    priv.smode1.LC = SMODE1Bits::LC_ANALOG;
    priv.smode1.CMOD = isPal ? SMODE1Bits::CMOD_PAL : SMODE1Bits::CMOD_NTSC;
    priv.smode2 = {};
    priv.smode2.INT = interlaced;
    priv.smode2.FFMD = frameMode;
    priv.smode2.DPMS = (request.smode2 >> 2u) & 3u;

    priv.dispfb1 = first.framebuffer; priv.display1 = first.display;
    priv.dispfb2 = second.framebuffer; priv.display2 = second.display;

    VSyncInfo info{};
    // Issue 009 v4.2: interlaced frame mode lines the picture up (the half-line shift of the full-height fields) by the
    // field it was made for (GS::m_pictureTarget, issue 023 step 2K) when known, not by the field it is shown in:
    // during drops the game shows some pictures in the other field, and they would sit one row off.
    info.phase = static_cast<uint32_t>(frameFields && request.fieldTarget >= 0 ? request.fieldTarget
                                                                               : int(request.vsyncTick & 1u));
    info.dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    info.dst_stage = VK_PIPELINE_STAGE_2_COPY_BIT;
    info.dst_access = VK_ACCESS_2_TRANSFER_READ_BIT;
    info.force_progressive = true;
    info.anti_blur = true;
    info.overscan = false;
    info.crtc_offsets = false;
    info.adapt_to_internal_horizontal_resolution = false;
    info.raw_circuit_scanout = true;
    info.skip_deinterlace = true;
    // Issue 009 v4: at 1x too, interlaced frame-mode fields come out at full height (native width), so no two fields
    // are merged; anything else at 1x (field mode, progressive) is scanned out natively.
    info.high_resolution_scanout = true;
    info.high_resolution_vertical_only = outputScale < 2;
    info.high_resolution_vertical_only_average_x = antiAliased;
    info.high_resolution_scale_log2 = outputScale >= 4 ? 2u : 1u;
    // Native output averages every anti-aliasing sample into each pixel; at 1x without anti-aliasing it reads the
    // single-sampled picture, as before 1x rendered a 2x2 grid.
    info.resolve_super_samples = outputScale >= 2 || antiAliased;

    // DW5XL-DEBUG PS2X_HOLD_TRACE: where a picture's read spends its time.
    const bool holdTimed = pictureRead && ps2x::hold::enabled();
    const uint64_t holdFrom = holdTimed ? ps2x::hold::nowNs() : 0u;
    if (flushBeforeVsync)
        gs.flush();
    const uint64_t holdFlushed = holdTimed ? ps2x::hold::nowNs() : 0u;
    auto output = gs.vsync(info);
    if (holdTimed)
    {
        ps2x::hold::counters().readFlush.add(holdFlushed - holdFrom);
        ps2x::hold::counters().readVsync.add(ps2x::hold::nowNs() - holdFlushed);
    }
    if (!output.image) throw std::runtime_error("ParallelGS GPU scanout returned no image");
    const auto width = output.image->get_width();
    auto height = output.image->get_height();
    if (!width || !height || width > hostWidth * outputScale || height > hostHeight * outputScale)
    {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ParallelGS image (%ux%u) exceeds the fixed host viewport (%ux%u)",
                      width, height, hostWidth * outputScale, hostHeight * outputScale);
        throw VulkanGsScanoutUnsupported(msg);
    }
    if (output.image->get_create_info().format != VK_FORMAT_R8G8B8A8_UNORM)
        throw std::runtime_error("ParallelGS GPU scanout returned an unexpected pixel format");

    const uint32_t outputShift = output.high_resolution_scanout ? output.high_resolution_scale_log2 : 0u;
    const uint32_t outputShiftX = output.high_resolution_scanout ? output.high_resolution_scale_x_log2 : 0u;
    const auto &nativeCircuit = first.enabled ? first : second;
    const uint32_t displayFbp = first.enabled ? first.framebuffer.FBP : second.framebuffer.FBP;
    const uint32_t displayWidth = width >> outputShiftX;
    const uint32_t displayHeight = frameFields ? nativeCircuit.height * 2u :
                                   fieldMode ? nativeCircuit.height :
                                   height >> outputShift;

    // Issue 049 (amendment v3.12 step 3): a presenter's hand-over is switched on. A picture the weaver would leave
    // as it is (ReusableFieldWeaver::Mode::Progressive below) is copied on the graphics card into one of the
    // hand-over's images and is the presenter's from there; it is read back too only when pixels are wanted in
    // main memory. Every other picture is read back as without a presenter, and so is one the hand-over has no
    // place for (the presenter holds every place): it is not lost.
    VulkanGsHandover *const handover = state.handover && state.handover->started() ? state.handover.get() : nullptr;
    const bool whole = output.high_resolution_scanout || (!frameFields && !fieldMode);
    // Part 5: this picture's place among all finished pictures, whether it is handed over, read back or both.
    const uint64_t pictureOrder = ps2x::gs::nextPictureOrder();
    struct HandoverTarget
    {
        VulkanGsHandover *owner = nullptr;
        VulkanGsHandover::Target target;
        ~HandoverTarget()
        {
            if (owner && target) // not finished: the read below threw
                owner->abandon(target);
        }
    } handed;
    if (handover && whole)
    {
        handed.target = handover->begin(device, width, height); // empty: the presenter holds every place
        handed.owner = handover;
    }
    const bool handing = static_cast<bool>(handed.target);
    const bool alsoRead = handing && handover->pixelsWanted();
    const auto recordHandover = [&](CommandBuffer &cmd)
    {
        // What the image held before is dropped; the barrier's first half waits for the presenter's last sampling
        // of it and for a copy out of it.
        cmd.image_barrier(*handed.target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                          VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        cmd.copy_image(*handed.target.image, *output.image);
        // Complete for everything sent to the queue after this command buffer, the presenter's device object's
        // command buffers included (they go to the same queue).
        cmd.image_barrier(*handed.target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    const auto finishHandover = [&](Fence done)
    {
        HandedPicture picture;
        picture.done = std::move(done);
        // Amendment v3.16: called right after the send to the queue, which also sent everything that drew the picture.
        picture.sentMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
        picture.displayWidth = displayWidth;
        picture.displayHeight = displayHeight;
        picture.displayFbp = displayFbp;
        picture.sourceFbp = displayFbp;
        picture.field = request.vsyncTick;
        picture.order = pictureOrder;
        picture.tag = request.pictureTag;
        picture.fieldTarget = request.fieldTarget;
        handover->finish(handed.target, std::move(picture), alsoRead);
        handed.target = {};
    };
    if (handing && !alsoRead)
    {
        auto command = device.request_command_buffer();
        recordHandover(*command);
        // Asking for a fence sends the command buffer to the queue now (the library keeps others back until the
        // frame context ends): the picture must be in the queue before the presenter's use of it.
        Fence sent;
        device.submit(command, &sent);
        finishHandover(std::move(sent));
        state.handedSinceRead = true;
        return;
    }

    static const bool s_sync = []() {
        const char *e = std::getenv("PS2X_GS_SYNCREADBACK");
        return e && *e && *e != '0';
    }();

    const uint64_t holdSlots = holdTimed ? ps2x::hold::nowNs() : 0u; // DW5XL-DEBUG PS2X_HOLD_TRACE
    // 1. Prepare current slot: it is the oldest slot in the ring (submitted 3 frames ago)
    // and must be retired first to maintain chronological presentation order.
    auto &curSlot = state.slots[state.ringIndex];
    switch (oldestPlace(state, pictureRead))
    {
    case ps2x::gs::ReadPlace::Free:
        break;
    case ps2x::gs::ReadPlace::Finished:
        consumeSlot(device, state, curSlot);
        break;
    case ps2x::gs::ReadPlace::Refuse:
        // Issue 049, amendment v3.9: a picture's read does not wait for the graphics card. (Its caller asks
        // vulkanGsPictureReadHasPlace first, under the same lock: this is not reached from there.)
        throw std::runtime_error("no place for a picture's read");
    case ps2x::gs::ReadPlace::Wait:
    {
        const uint64_t before = metricsEnabled ? nowNs() : 0;
        const bool completed = curSlot.fence->wait_timeout(20'000'000ull);
        if (metricsEnabled)
        {
            ++metrics.fullRingWaits;
            if (!completed) ++metrics.waitTimeouts;
            const uint64_t elapsed = nowNs() - before;
            metrics.waitNs += elapsed;
            metrics.maxWaitNs = std::max(metrics.maxWaitNs, elapsed);
        }
        if (curSlot.pending)
            consumeSlot(device, state, curSlot);
        break;
    }
    }

    // 2. Consume newer pending slots in strict chronological order if already completed.
    // If an older slot is not ready, stop to preserve monotonic presentation order.
    for (uint32_t k = 1; k <= 2; ++k)
    {
        auto &nextSlot = state.slots[(state.ringIndex + k) % 3];
        if (nextSlot.pending && nextSlot.fence)
        {
            if (s_sync)
            {
                nextSlot.fence->wait();
                consumeSlot(device, state, nextSlot);
            }
            else if (vulkanGsReadFinished(nextSlot))
            {
                consumeSlot(device, state, nextSlot);
            }
            else
            {
                if (metricsEnabled) ++metrics.notReady;
                break;
            }
        }
    }

    const uint64_t holdBuffer = holdTimed ? ps2x::hold::nowNs() : 0u;
    if (!curSlot.buf || curSlot.w != width || curSlot.h != height)
    {
        curSlot.buf = acquireReadbackBuffer(device, state, static_cast<VkDeviceSize>(width) * height * 4u);
        if (!curSlot.buf) throw std::runtime_error("GPU scanout readback allocation failed");
        curSlot.w = width;
        curSlot.h = height;
    }
    const uint64_t holdSubmit = holdTimed ? ps2x::hold::nowNs() : 0u;

    curSlot.displayFbp = displayFbp;
    curSlot.sourceFbp = curSlot.displayFbp;
    curSlot.vsyncTick = request.vsyncTick;
    curSlot.order = pictureOrder;
    curSlot.tag = request.pictureTag;
    curSlot.highResolution = output.high_resolution_scanout;
    curSlot.displayWidth = displayWidth;
    curSlot.displayHeight = displayHeight;
    curSlot.frameFields = frameFields;
    curSlot.fieldMode = fieldMode;
    curSlot.fieldTarget = request.fieldTarget;
    curSlot.afterHandover = state.handedSinceRead;
    state.handedSinceRead = false;

    auto command = device.request_command_buffer();
    if (handing)
        recordHandover(*command); // issue 049: handed over and read (pixels are wanted too), in one command buffer
    command->copy_image_to_buffer(*curSlot.buf, *output.image, 0, {}, {width, height, 1},
                                 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
    command->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    Fence fence;
    device.submit(command, &fence);
    if (handing)
        finishHandover(fence);

    curSlot.fence = std::move(fence);
    // The fence keeps itself alive in the function; the device outlives every reader (the window stops its
    // readers before the GS goes).
    curSlot.done = std::make_shared<ps2x::gs::ReadDone>(
        [keep = curSlot.fence, card = curSlot.fence.get()](uint64_t timeoutNs) { return card->wait_timeout(timeoutNs); });
    curSlot.image = output.image;
    curSlot.pending = true;

    state.ringIndex = (state.ringIndex + 1u) % 3u;

    const uint64_t holdWait = holdTimed ? ps2x::hold::nowNs() : 0u;
    // For synchronous mode or initial startup frame: wait immediately
    if (s_sync || (!state.hasPresentedFrame && !state.lastFrame && state.staged.empty()))
    {
        if (curSlot.fence)
            curSlot.fence->wait();
        consumeSlot(device, state, curSlot);
        if (holdTimed)
            ps2x::hold::counters().readWait.add(ps2x::hold::nowNs() - holdWait);
    }
    if (holdTimed)
    {
        ps2x::hold::counters().readSlots.add(holdBuffer - holdSlots);
        ps2x::hold::counters().readBuffer.add(holdSubmit - holdBuffer);
        ps2x::hold::counters().readSubmit.add(holdWait - holdSubmit);
    }

    static uint64_t s_lastLoggedTickVsync = 0;
    if (!pictureRead && (request.vsyncTick == 0 || request.vsyncTick >= s_lastLoggedTickVsync + 100u))
    {
        s_lastLoggedTickVsync = request.vsyncTick;
        const uint32_t resultWidth = state.staged.empty() ? state.lastFrame.width : state.staged.back().w;
        const uint32_t resultHeight = state.staged.empty() ? state.lastFrame.height : state.staged.back().h;
        std::fprintf(stderr, "[vulkan:vsync] tick=%llu output.img=(%u,%u) result=(%u,%u)\n",
                     (unsigned long long)request.vsyncTick, width, height, resultWidth, resultHeight);
    }

    if (metricsEnabled && metrics.hasConsumed)
    {
        if (metrics.hasReturned && metrics.consumedTick == metrics.returnedTick)
            ++metrics.duplicates;
        if (metrics.hasReturned && metrics.consumedTick < metrics.returnedTick)
            ++metrics.returnedBackwards;
        metrics.returnedTick = metrics.consumedTick;
        metrics.hasReturned = true;
        const uint64_t age = request.vsyncTick >= metrics.returnedTick ?
                             request.vsyncTick - metrics.returnedTick : 0;
        metrics.ageSum += age;
        metrics.ageMax = std::max(metrics.ageMax, age);
        const uint64_t now = nowNs();
        if (metrics.lastLogNs == 0) metrics.lastLogNs = now;
        if (now - metrics.lastLogNs >= 1'000'000'000ull)
        {
            std::fprintf(stderr,
                "[gs:frame-metrics] request=%llu source=%llu age=%llu requests=%llu "
                "consumed=%llu duplicate=%llu consumeBack=%llu returnBack=%llu "
                "notReady=%llu fullWait=%llu timeout=%llu waitMs=%.3f maxWaitMs=%.3f "
                "ageMean=%.3f ageMax=%llu\n",
                (unsigned long long)request.vsyncTick, (unsigned long long)metrics.returnedTick,
                (unsigned long long)age, (unsigned long long)metrics.requests,
                (unsigned long long)metrics.consumed, (unsigned long long)metrics.duplicates,
                (unsigned long long)metrics.consumeBackwards, (unsigned long long)metrics.returnedBackwards,
                (unsigned long long)metrics.notReady, (unsigned long long)metrics.fullRingWaits,
                (unsigned long long)metrics.waitTimeouts, metrics.waitNs / 1e6, metrics.maxWaitNs / 1e6,
                metrics.ageSum / static_cast<double>(metrics.requests), (unsigned long long)metrics.ageMax);
            metrics.lastLogNs = now;
        }
    }
}


bool finishVulkanGsPresentInto(Vulkan::Device &device, VulkanGsScanoutState &state,
                               std::vector<VulkanGsScanoutState::StagedRead> &reads,
                               ReusableFieldWeaver *weaver,
                               PresentationFrame &frame)
{
    if (reads.empty())
        return false;
    g_dw5xlReadsCopied.fetch_add(reads.size(), std::memory_order_relaxed); // DW5XL-DEBUG
    if (reads.size() > 1u)
        g_dw5xlMultiReadCopies.fetch_add(1u, std::memory_order_relaxed); // DW5XL-DEBUG

    std::lock_guard<std::mutex> lock(state.frameMutex);
    // DW5XL-DEBUG issue 023: PS2X_WEAVE_TRACE=1 also logs how many readbacks one presentation handles and their fields.
    static const bool s_weaveTrace = [] { const char *v = std::getenv("PS2X_WEAVE_TRACE"); return v && *v && *v != '0'; }();
    if (s_weaveTrace)
        std::fprintf(stderr, "[weave:reads] n=%zu first=%llu last=%llu frameFields=%d fieldMode=%d\n", reads.size(),
                     static_cast<unsigned long long>(reads.front().vsyncTick),
                     static_cast<unsigned long long>(reads.back().vsyncTick), reads.back().frameFields ? 1 : 0,
                     reads.back().fieldMode ? 1 : 0);
    // In high-resolution mode, paraLLEl-GS already reconstructs field-aware vertical samples on the GPU
    // and ReusableFieldWeaver runs in Progressive mode (a no-op on the pixel buffer). If multiple readbacks
    // completed together, earlier high-res reads would be immediately overwritten by the final read.
    const bool skipSupersededHighRes = reads.size() > 1u && reads.back().highResolution;
    for (size_t r = 0; r < reads.size(); ++r)
    {
        auto &read = reads[r];
        if (skipSupersededHighRes && r + 1u < reads.size())
        {
            device.unmap_host_buffer(*read.buf, Vulkan::MEMORY_ACCESS_READ_BIT);
            continue;
        }

        frame.width = read.w;
        frame.height = read.h;
        frame.displayFbp = read.displayFbp;
        frame.sourceFbp = read.sourceFbp;
        frame.strideBytes = read.w * 4u;
        frame.displayWidth = read.displayWidth;
        frame.displayHeight = read.displayHeight;
        frame.field = read.vsyncTick;
        frame.order = read.order;
        // Rows are contiguous (stride = width): one pass copies every RGBA pixel and forces alpha (the top byte
        // of the little-endian word) opaque. Every byte is overwritten, so a same-size buffer is not cleared first.
        const size_t pixelCount = static_cast<size_t>(read.w) * read.h;
        frame.pixels.resize(pixelCount * 4u);
        uint8_t *dst = frame.pixels.data();
        const size_t pairCount = pixelCount / 2u;
        for (size_t i = 0; i < pairCount; ++i)
        {
            uint64_t rgba2;
            std::memcpy(&rgba2, read.mapped + i * 8u, sizeof(rgba2));
            rgba2 |= 0xFF000000FF000000ULL;
            std::memcpy(dst + i * 8u, &rgba2, sizeof(rgba2));
        }
        if (pixelCount & 1u)
        {
            const size_t last = pixelCount - 1u;
            uint32_t rgba;
            std::memcpy(&rgba, read.mapped + last * 4u, sizeof(rgba));
            rgba |= 0xFF000000u;
            std::memcpy(dst + last * 4u, &rgba, sizeof(rgba));
        }
        device.unmap_host_buffer(*read.buf, Vulkan::MEMORY_ACCESS_READ_BIT);
        // DW5XL-DEBUG issue 023: with PS2X_WEAVE_TRACE=1 every raw field read logs its row profile (mean brightness
        // per row, two hex digits) before it is woven.
        if (s_weaveTrace)
        {
            // PS2X_WEAVE_TRACE_COLS=x0:x1 (DW5XL-DEBUG issue 023 2J): the row profile covers only these columns, e.g. a
            // part of the HUD that never changes, so a picture that moves by one line shows without the 3D scene's noise.
            static const std::pair<uint32_t, uint32_t> s_cols = []
            {
                unsigned a = 0u, b = 0u;
                const char *v = std::getenv("PS2X_WEAVE_TRACE_COLS");
                if (v && std::sscanf(v, "%u:%u", &a, &b) == 2 && b > a)
                    return std::pair<uint32_t, uint32_t>(a, b);
                return std::pair<uint32_t, uint32_t>(0u, 0xFFFFFFFFu);
            }();
            const uint32_t x0 = std::min(s_cols.first, read.w), x1 = std::max(x0 + 1u, std::min(s_cols.second, read.w));
            // Computed and written on the log helper from a copy of the read (issue 023 criterion 6: the window does
            // not spend its frame on the trace).
            ps2x::stdio_pump::postDeferred([pixels = frame.pixels, tick = read.vsyncTick, w = read.w, h = read.h, x0, x1]
            {
                static const char kHex[] = "0123456789abcdef";
                std::string rows;
                for (uint32_t y = 0; y < h; ++y)
                {
                    const uint8_t *row = pixels.data() + static_cast<size_t>(y) * w * 4u;
                    uint32_t sum = 0u;
                    for (uint32_t x = x0; x < x1 && x < w; ++x)
                        sum += row[x * 4u] + row[x * 4u + 1u] + row[x * 4u + 2u];
                    const uint32_t mean = sum / ((x1 - x0) * 3u);
                    rows.push_back(kHex[(mean >> 4) & 15u]);
                    rows.push_back(kHex[mean & 15u]);
                }
                std::fprintf(stderr, "[read:rows] tick=%llu w=%u h=%u %s\n", static_cast<unsigned long long>(tick), w, h,
                             rows.c_str());
            }, frame.pixels.size());
        }

        if (weaver)
        {
            const bool oddField = (read.vsyncTick & 1ull) != 0ull;
            // Issue 049 (amendment v3.12 step 3): the pictures before this one were handed over on the graphics
            // card and never came here. They needed no weaving, and the weaver is told what it is told about such
            // a picture when it is read: it starts over.
            if (read.afterHandover)
                weaver->present(frame.pixels, frame.width, frame.height, read.w * 4u, read.vsyncTick, oddField,
                                ReusableFieldWeaver::Mode::Progressive);
            // paraLLEl high-res output already reconstructs field-aware vertical
            // samples. Applying our half-height weave would double it again.
            const auto weaveMode = read.highResolution ? ReusableFieldWeaver::Mode::Progressive :
                                   read.frameFields ? ReusableFieldWeaver::Mode::HalfHeightFrame :
                                   read.fieldMode   ? ReusableFieldWeaver::Mode::FullHeightField :
                                                      ReusableFieldWeaver::Mode::Progressive;
            if (!read.highResolution && read.frameFields && (noWeave() || uint64_t(frame.height) * 2u > hostHeight))
            {
                weaver->reset();
            }
            else
            {
                weaver->present(frame.pixels, frame.width, frame.height, read.w * 4u, read.vsyncTick, oddField,
                                weaveMode, read.fieldTarget);
                // DW5XL-DEBUG issue 023 2J: with PS2X_WEAVE_TRACE=1 the woven picture's row profile (columns from
                // PS2X_WEAVE_TRACE_COLS), its field's parity and how it was built (pair / stale / doubled).
                if (s_weaveTrace)
                {
                    static const std::pair<uint32_t, uint32_t> s_outCols = []
                    {
                        unsigned a = 0u, b = 0u;
                        const char *v = std::getenv("PS2X_WEAVE_TRACE_COLS");
                        if (v && std::sscanf(v, "%u:%u", &a, &b) == 2 && b > a)
                            return std::pair<uint32_t, uint32_t>(a, b);
                        return std::pair<uint32_t, uint32_t>(0u, 0xFFFFFFFFu);
                    }();
                    const uint32_t w = frame.width;
                    const uint32_t x0 = std::min(s_outCols.first, w), x1 = std::max(x0 + 1u, std::min(s_outCols.second, w));
                    const auto kind = weaver->lastKind();
                    const char *kindName = kind == ReusableFieldWeaver::Kind::Pair ? "pair"
                                           : kind == ReusableFieldWeaver::Kind::StalePair ? "stale"
                                           : kind == ReusableFieldWeaver::Kind::Doubled ? "doubled"
                                           : kind == ReusableFieldWeaver::Kind::Kept ? "kept" : "none";
                    // On the log helper from a copy of the woven picture (issue 023 criterion 6).
                    ps2x::stdio_pump::postDeferred(
                        [pixels = frame.pixels, tick = read.vsyncTick, odd = oddField, kindName, h = frame.height,
                         stride = read.w * 4u, w, x0, x1, target = read.fieldTarget]
                        {
                            static const char kHex[] = "0123456789abcdef";
                            std::string rows;
                            for (uint32_t y = 0; y < h; ++y)
                            {
                                const uint8_t *row = pixels.data() + static_cast<size_t>(y) * stride;
                                uint32_t sum = 0u;
                                for (uint32_t x = x0; x < x1 && x < w; ++x)
                                    sum += row[x * 4u] + row[x * 4u + 1u] + row[x * 4u + 2u];
                                const uint32_t mean = sum / ((x1 - x0) * 3u);
                                rows.push_back(kHex[(mean >> 4) & 15u]);
                                rows.push_back(kHex[mean & 15u]);
                            }
                            std::fprintf(stderr, "[weave:out] tick=%llu odd=%d kind=%s h=%u %s target=%d\n",
                                         static_cast<unsigned long long>(tick), odd ? 1 : 0, kindName, h, rows.c_str(),
                                         target);
                        },
                        frame.pixels.size());
                }
            }
        }
    }
    state.hasPresentedFrame = static_cast<bool>(frame);
    return true;
}

PresentationFrame finishVulkanGsPresent(Vulkan::Device &device, VulkanGsScanoutState &state,
                                        std::vector<VulkanGsScanoutState::StagedRead> &reads,
                                        ReusableFieldWeaver *weaver)
{
    finishVulkanGsPresentInto(device, state, reads, weaver, state.lastFrame);
    std::lock_guard<std::mutex> lock(state.frameMutex);
    return state.lastFrame;
}

