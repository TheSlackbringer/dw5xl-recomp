// SPDX-License-Identifier: GPL-3.0-only
#include "runtime/gs/gs_vulkan_backend.h"
#include "gs_vulkan_scanout.h"
#include "gs_vulkan_handover.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_frame_context.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/ps2_hold_trace.h"
#include "runtime/state_archive.h"
#include "runtime/gs/gs_shader_store.h"
#include "runtime/gs/gs_aa_choice.h"
#include "gs_interface.hpp"
#include "context.hpp"
#include "thread_id.hpp"
#include "logging.hpp"
#include "hash.hpp"
#include "shaders/slangmosh_iface.hpp"
#include "shaders/slangmosh.hpp"
#include <optional>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
constexpr uint32_t vramBytes = 4u << 20;
using Reg = ParallelGS::RegisterAddr;
uint64_t tex0Bits(const GSTex0Reg &t, bool load)
{
    return t.tbp0 | (uint64_t(t.tbw) << 14) | (uint64_t(t.psm) << 20) |
        (uint64_t(t.tw) << 26) | (uint64_t(t.th) << 30) | (uint64_t(t.tcc) << 34) |
        (uint64_t(t.tfx) << 35) | (uint64_t(t.cbp) << 37) | (uint64_t(t.cpsm) << 51) |
        (uint64_t(t.csm) << 55) | (uint64_t(t.csa) << 56) | (uint64_t(load ? t.cld : 0) << 61);
}
uint64_t texclutBits(const GSTexClutReg &t)
{
    return t.cbw | (uint64_t(t.cou) << 6) | (uint64_t(t.cov) << 12);
}
uint32_t transferBits(uint8_t psm)
{
    return uint32_t(GSMem::BitsPerPixel(GSMem::PixelStorageMode(psm)));
}
}

// The Vulkan device of a renderer. Issue 049 (fact-finding 2026-11-11): it can hold more than one GS memory (the
// game's, and one for extra pictures), so that pages are copied between them on the graphics card.
struct GSVulkanDevice
{
    // Issue 066: the game's own store of compiled shader programs (the file: runtime/gs/gs_shader_store.h). Read
    // when this device is made. Written when it goes, or when the game says so where it leaves without the
    // renderer's end (ps2x::gs::shader_store::writeNow), and only after a compile held a renderer up since the
    // store was read or last written: what the driver hands back grows with every run even when nothing was
    // compiled (measured 2026-11-14, about 4 MB a run), so a store written every time would grow without end.
    std::string storePath;
    bool storeTaken = false;
    uint64_t storeReadBytes = 0;
    uint64_t storeStalledAtWrite = 0;
    // Issue 049, amendment v3.25 (M3): the pictures' device object reads the store and never writes it (the game's
    // device object writes what both use; two writers would take turns overwriting one file).
    bool storeWrites = true;
    void loadShaderStore();
    void readShaderStore();
    void writeShaderStore(bool always);
    ~GSVulkanDevice();
    // Declaration order ensures the device dies before the context. The context is held by a handle: a presenter
    // makes a device object of its own on it (issue 049, amendment v3.12; measured in the work log, "M4-1": with a
    // device object of its own the presenter never waits for this one's open command buffers).
    Vulkan::ContextHandle context;
    // One lock for the queues (issue 049, amendment v3.12 step 3): a presenter's device object on the same context
    // sends to the same queues, and Vulkan lets one thread at a time use a queue. Declared before the device: the
    // device still sends when it goes.
    std::shared_ptr<std::mutex> queues = std::make_shared<std::mutex>();
    Vulkan::Device device;
    // Issue 049 (amendment v3.12 step 2): made with the system's surface extensions and the swap chain extension.
    bool windowSupport = false;
    std::mutex mutex;
    // The GS memories of this device (Impl registers its own). They draw in turns, and each keeps its work open
    // while another one draws: where the turns fall must not show in a picture (issue 049 v3.7), and what
    // paraLLEl-GS draws depends on where its work ends. Granite waits for every open command buffer of the device
    // when a frame context ends, and a flush of a GS memory ends one. So a memory's flush leaves the frame context
    // alone while another memory has open command buffers (GSInterface::set_frame_context_hold), and whatever
    // else waits for the device flushes every memory first (flushAll).
    std::vector<ParallelGS::GSInterface *> memories;
    bool otherOpen(const ParallelGS::GSInterface *self) const
    {
        for (const ParallelGS::GSInterface *memory : memories)
            if (memory != self && memory->has_open_command_buffers())
                return true;
        return false;
    }
    void flushAll()
    {
        for (ParallelGS::GSInterface *memory : memories)
            memory->flush();
    }

    // The surface extensions this system has: VK_KHR_surface with every window system's own. Empty when the loader
    // offers no window system. Asked after the loader is up and before any instance exists.
    static std::vector<const char *> systemSurfaceExtensions()
    {
        uint32_t count = 0;
        if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS || !count)
            return {};
        std::vector<VkExtensionProperties> offered(count);
        if (vkEnumerateInstanceExtensionProperties(nullptr, &count, offered.data()) < 0)
            return {};
        offered.resize(count);
        const auto has = [&](const char *name)
        {
            for (const auto &extension : offered)
                if (std::strcmp(extension.extensionName, name) == 0)
                    return true;
            return false;
        };
        std::vector<const char *> list;
        if (!has("VK_KHR_surface"))
            return list;
        static const char *const windowSystems[] = {"VK_KHR_win32_surface", "VK_KHR_xcb_surface",
                                                    "VK_KHR_xlib_surface", "VK_KHR_wayland_surface"};
        for (const char *name : windowSystems)
            if (has(name))
                list.push_back(name);
        if (!list.empty())
            list.insert(list.begin(), "VK_KHR_surface");
        return list;
    }

    GSVulkanDevice()
    {
        if (!Vulkan::Context::init_loader(nullptr))
            throw std::runtime_error("Vulkan loader is unavailable");
        constexpr Vulkan::ContextCreationFlags flags = Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                       Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                       Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT;
        // Issue 049 (amendment v3.12 step 2): the device is made so that it can present to a window: with the
        // system's surface extensions, the swap chain extension and the library's flag for the present extensions.
        // None of them can be added to a made device. A system that lacks them gets the device as it was.
        // DW5XL-DEBUG PS2X_GS_WINDOW_SUPPORT=0: the device as it was, for comparing.
        static const bool s_wanted = []
        {
            const char *e = std::getenv("PS2X_GS_WINDOW_SUPPORT");
            return !(e && *e == '0');
        }();
        const char *why = "";
        const std::vector<const char *> surfaces = s_wanted ? systemSurfaceExtensions() : std::vector<const char *>();
        if (!s_wanted)
            why = " (switched off by PS2X_GS_WINDOW_SUPPORT=0)";
        else if (surfaces.empty())
            why = " (the system offers no window system's surfaces)";
        else
        {
            static const char *const swapChain[] = {"VK_KHR_swapchain"};
            auto made = Util::make_handle<Vulkan::Context>();
            made->set_num_thread_indices(1);
            if (made->init_instance_and_device(surfaces.data(), static_cast<uint32_t>(surfaces.size()), swapChain, 1u,
                                               flags | Vulkan::CONTEXT_CREATION_ENABLE_ADVANCED_WSI_BIT))
            {
                context = std::move(made);
                windowSupport = true;
            }
            else
                why = " (no device could be made with the swap chain extension)";
        }
        if (!context)
        {
            auto made = Util::make_handle<Vulkan::Context>();
            made->set_num_thread_indices(1);
            if (!made->init_instance_and_device(nullptr, 0, nullptr, 0, flags))
                throw std::runtime_error("Vulkan device creation failed");
            context = std::move(made);
        }
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true))
            std::fprintf(stderr, "[gs] Vulkan device made %s window support%s\n", windowSupport ? "with" : "without", why);
        device.set_context(*context);
        device.set_queue_lock([lock = queues] { lock->lock(); }, [lock = queues] { lock->unlock(); });
        loadShaderStore();
        // Keep enough Granite PerFrame contexts that a multi-flush field + 3-slot
        // async readback ring never wraps and blocks inside per_frame->begin() while
        // holding the GS device mutex.
        device.init_frame_contexts(16);
    }

    // Issue 049, amendment v3.25 (approved 2026-11-22), M3: a device object of the in-between pictures' own on the
    // context of `on` (the same graphics card and queues, the queue lock shared), with its own lock, frame contexts
    // and GS memories, as a presenter makes one (v3.12, "M4-1"). It reads the shader store and never writes it.
    struct PicturesOf {};
    GSVulkanDevice(PicturesOf, const GSVulkanDevice &on)
        : storeWrites(false), context(on.context), queues(on.queues), windowSupport(on.windowSupport)
    {
        device.set_context(*context);
        device.set_queue_lock([lock = queues] { lock->lock(); }, [lock = queues] { lock->unlock(); });
        loadShaderStore();
        device.init_frame_contexts(16);
        std::fprintf(stderr, "[gs] a device object of the pictures' own on the renderer's graphics card (v3.25)\n");
    }
};

// ---- Issue 066: the store of compiled shader programs ----
namespace
{
// Compiles that held a renderer up: the library warns of each ("Stalled compile", 5 ms or more on the renderer's
// own thread). Its logging hook lets this code see the warning before it is printed; the build checks that the
// library still has that text (cmake/VulkanGs.cmake).
std::atomic<uint64_t> g_stalledCompiles{0};
std::atomic<uint64_t> g_storeWrites{0}, g_storeWrittenBytes{0};
struct StallCounter final : Util::LoggingInterface
{
    bool log(const char *, const char *format, va_list) override
    {
        if (format && std::strncmp(format, "Stalled compile", 15) == 0)
            g_stalledCompiles.fetch_add(1, std::memory_order_relaxed);
        return false; // printed as before
    }
} g_stallCounter;

std::mutex g_storeDevicesMutex;
std::vector<GSVulkanDevice *> g_storeDevices;

// The renderer's own shaders as one number: a store written by a program with other shaders is of no use.
uint64_t shadersMark()
{
    static const uint64_t mark = ps2x::gs::shader_store::markOf(ParallelGS::spirv_bank, sizeof(ParallelGS::spirv_bank));
    return mark;
}

void writeEveryShaderStore(bool always)
{
    std::lock_guard<std::mutex> lock(g_storeDevicesMutex);
    for (GSVulkanDevice *device : g_storeDevices)
        device->writeShaderStore(always);
}

// The game named its store (or took the name back). A device made before that has none yet and reads it now: the
// game makes its renderer before it starts its GS, where the store is named (found 2026-11-14 in the owner's
// window: the store was in use in every test run, which names it by the switch, and in no real start).
void readEveryShaderStore()
{
    std::lock_guard<std::mutex> lock(g_storeDevicesMutex);
    for (GSVulkanDevice *device : g_storeDevices)
    {
        std::lock_guard<std::mutex> own(device->mutex);
        if (device->storePath.empty())
            device->readShaderStore();
    }
}
}

void GSVulkanDevice::loadShaderStore()
{
    namespace store = ps2x::gs::shader_store;
    {
        std::lock_guard<std::mutex> lock(g_storeDevicesMutex);
        g_storeDevices.push_back(this);
    }
    store::setWriter(&writeEveryShaderStore);
    store::setNamed(&readEveryShaderStore);
    readShaderStore();
}

void GSVulkanDevice::readShaderStore()
{
    namespace store = ps2x::gs::shader_store;
    storePath = store::path();
    if (storePath.empty())
        return;
    const auto readFrom = std::chrono::steady_clock::now();
    std::vector<uint8_t> content;
    const store::Read result = store::read(storePath, shadersMark(), content);
    const char *said = store::said(result);
    // The library's plain store begins with the graphics card's and driver's mark; one for another card or
    // driver is left out here, so that the log can say so (the library would drop it silently).
    if (result == store::Read::Taken && !device.get_device_features().pipeline_binary_features.pipelineBinaries)
    {
        const auto &uuid = device.get_gpu_properties().pipelineCacheUUID;
        if (content.size() < sizeof(uuid) || std::memcmp(content.data(), uuid, sizeof(uuid)) != 0)
        {
            content.clear();
            said = "it was written for another graphics card or driver; it is left out";
        }
    }
    storeTaken = !content.empty() && device.init_pipeline_cache(content.data(), content.size());
    if (!storeTaken)
        device.init_pipeline_cache(nullptr, 0);
    storeReadBytes = storeTaken ? content.size() : 0u;
    storeStalledAtWrite = g_stalledCompiles.load(std::memory_order_relaxed);
    if (storeTaken)
        std::fprintf(stderr, "[gs] shader store %s: read, %zu bytes, in %.0f ms\n", storePath.c_str(), content.size(),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readFrom).count());
    else
        std::fprintf(stderr, "[gs] shader store %s: %s\n", storePath.c_str(), said);
}

void GSVulkanDevice::writeShaderStore(bool always)
{
    if (!storeWrites || storePath.empty())
        return;
    const uint64_t stalled = g_stalledCompiles.load(std::memory_order_relaxed);
    if (!always && stalled == storeStalledAtWrite)
        return; // no compile held a renderer up: nothing worth adding, and the file does not grow
    // The device's own lock, without waiting for ever: where the game leaves at once a renderer thread may be held.
    std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    for (int tries = 0; !lock.owns_lock() && tries < 2000; ++tries)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        lock.try_lock();
    }
    if (!lock.owns_lock())
    {
        std::fprintf(stderr, "[gs] shader store: not written, the renderer is busy\n");
        return;
    }
    // The library asks the driver for the store's size and then for exactly that many bytes. The driver goes on
    // working on programs in the background for seconds after they were made and adds to its store all the while
    // (measured 2026-11-14 on an NVIDIA driver: about 25 KB a millisecond for more than a second after one small
    // drawing), so the two never agree while it does, and the library hands nothing out. The store is therefore
    // taken into room with spare at its end. How much the driver filled, the library does not say; its check sum
    // does: it covers exactly what the driver handed out (Util::Hasher over those bytes, kept after the card's
    // mark), so the store ends where the running sum equals it.
    const bool plain = !device.get_device_features().pipeline_binary_features.pipelineBinaries;
    size_t size = 0u;
    std::vector<uint8_t> content;
    bool taken = false;
    for (int tries = 0; tries < 4 && !taken; ++tries)
    {
        const size_t asked = device.get_pipeline_cache_size();
        if (asked == 0u)
            break;
        content.assign(asked + (plain ? asked / 2u + (size_t(1) << 20) : 0u), 0u);
        if (!device.get_pipeline_cache_data(content.data(), content.size()))
            continue; // more was added than the spare room: once more, from the new size
        size = content.size();
        if (plain)
        {
            const size_t head = sizeof(device.get_gpu_properties().pipelineCacheUUID) + sizeof(Util::Hash);
            Util::Hash wanted = 0u;
            std::memcpy(&wanted, content.data() + head - sizeof(Util::Hash), sizeof(wanted));
            const uint8_t *bytes = content.data() + head;
            const size_t room = content.size() - head;
            // The driver's store does not shrink: it holds at least what it held when its size was asked for.
            size_t end = std::min(room, asked > head ? asked - head : size_t(0));
            Util::Hasher sum;
            sum.data(bytes, end);
            while (sum.get() != wanted && end < room)
                sum.data(bytes + end++, 1u);
            if (sum.get() != wanted)
                continue;
            size = head + end;
            content.resize(size);
        }
        taken = true;
    }
    if (!taken)
    {
        std::fprintf(stderr, "[gs] shader store %s: not written, the renderer library handed nothing out\n", storePath.c_str());
        return;
    }
    if (!ps2x::gs::shader_store::write(storePath, shadersMark(), content.data(), content.size()))
    {
        std::fprintf(stderr, "[gs] shader store %s: the file could not be written\n", storePath.c_str());
        return;
    }
    std::fprintf(stderr, "[gs] shader store %s: written, %zu bytes, after %llu compiles that held the renderer up\n",
                 storePath.c_str(), size, static_cast<unsigned long long>(stalled - storeStalledAtWrite));
    storeStalledAtWrite = stalled;
    g_storeWrites.fetch_add(1, std::memory_order_relaxed);
    g_storeWrittenBytes.store(size, std::memory_order_relaxed);
}

GSVulkanDevice::~GSVulkanDevice()
{
    writeShaderStore(false);
    std::lock_guard<std::mutex> lock(g_storeDevicesMutex);
    g_storeDevices.erase(std::remove(g_storeDevices.begin(), g_storeDevices.end(), this), g_storeDevices.end());
}

ps2x::gs::ShaderStoreState ps2x::gs::shaderStoreState()
{
    ShaderStoreState state;
    state.stalled = g_stalledCompiles.load(std::memory_order_relaxed);
    state.writes = g_storeWrites.load(std::memory_order_relaxed);
    state.writtenBytes = g_storeWrittenBytes.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_storeDevicesMutex);
    for (const GSVulkanDevice *device : g_storeDevices)
    {
        state.inUse = state.inUse || !device->storePath.empty();
        state.taken = state.taken || device->storeTaken;
        state.readBytes += device->storeReadBytes;
    }
    return state;
}

struct GSVulkanBackend::Impl
{
    // Declaration order ensures the interface dies before the device (which lives as long as any of its memories).
    std::shared_ptr<GSVulkanDevice> shared;
    // Issue 049, amendment v3.25 (M3): the pictures' device object, made by the game's memory's first
    // MakePicturesMemory (under its lock); the picture memories hold it too, so it lives as long as any of them.
    std::shared_ptr<GSVulkanDevice> picturesDevice;
    // Issue 049 (amendment v3.12 step 3): what a presenter got from this memory (PresenterLink), made when asked for.
    std::shared_ptr<GSVulkanPresenterLink> link;
    Vulkan::Device &device;
    ParallelGS::GSInterface gs;
    std::mutex &mutex;
    std::vector<uint8_t> snapshot = std::vector<uint8_t>(vramBytes);
    GSCpuBackend scanout;
    ReusableFieldWeaver fieldWeaver;
    VulkanGsScanoutState scanoutState;
    // Issue 049 v3.2: the reads of in-between pictures have a ring and a weaver state of their own.
    ReusableFieldWeaver pictureWeaver;
    VulkanGsScanoutState pictureScanout;
    std::array<uint64_t, 128> state{};
    std::array<bool, 128> valid{};
    GSTransferCommand transfer{};
    GSTransferSnapshot transferState{};
    uint64_t uploadedBytes = 0;
    std::vector<uint8_t> uploadTail;
    std::vector<uint8_t> fifo;
    size_t fifoRead = 0;
    bool initialized = false;
    bool dirty = false;
    uint64_t draws = 0;
    uint64_t gpuPresentations = 0, convertedPresentations = 0;
    // Issue 049, amendment v3.14 step 7 (approved 2026-11-15): where the graphics card's time goes. DW5XL-DEBUG
    // PS2X_CARD_STAGES=1 switches on the renderer's own timers for this memory (paraLLEl-GS's debug mode; patch 0009
    // adds the page copy) and writes their sums about once a second, with the pictures scanned out and the draws in
    // that time:
    //   [card:stages] memory=<game|pictures> at=<steady ms> span=<ms> pictures=<n> draws=<n> <stage>=<ms> ... sum=<ms>
    // A stage's time is the card's from its first to its last command; stages of the two memories can overlap on
    // the card. The renderer reads its timers when they have finished, so a span holds what finished in it.
    struct CardStages
    {
        bool on = false;
        const char *name = "";
        double fromMs = 0.0;
        std::array<double, static_cast<size_t>(ParallelGS::TimestampType::Count)> last{};
        uint64_t pictures = 0u, draws = 0u;
    } stages;
    // Caller holds access().
    void stagesReport()
    {
        if (!stages.on)
            return;
        const double nowMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (stages.fromMs == 0.0)
            stages.fromMs = nowMs;
        if (nowMs - stages.fromMs < 1000.0)
            return;
        static const char *const names[] = {"sync", "vramcopy", "palette", "upload", "setup",
                                            "binning", "shading", "readback", "vsync", "pagecopy"};
        char line[640];
        int at = std::snprintf(line, sizeof(line), "[card:stages] memory=%s at=%.3f span=%.3f pictures=%llu draws=%llu",
                               stages.name, nowMs, nowMs - stages.fromMs, static_cast<unsigned long long>(stages.pictures),
                               static_cast<unsigned long long>(draws - stages.draws));
        double sum = 0.0;
        for (size_t i = 0; i < stages.last.size() && at > 0 && static_cast<size_t>(at) < sizeof(line); ++i)
        {
            const double total = gs.get_accumulated_timestamps(static_cast<ParallelGS::TimestampType>(i)) * 1000.0;
            const double spent = total - stages.last[i];
            stages.last[i] = total;
            sum += spent;
            at += std::snprintf(line + at, sizeof(line) - static_cast<size_t>(at), " %s=%.3f",
                                i < sizeof(names) / sizeof(names[0]) ? names[i] : "other", spent);
        }
        if (at > 0 && static_cast<size_t>(at) < sizeof(line))
            std::snprintf(line + at, sizeof(line) - static_cast<size_t>(at), " sum=%.3f\n", sum);
        std::fputs(line, stderr);
        stages.fromMs = nowMs;
        stages.pictures = 0u;
        stages.draws = draws;
    }
    std::atomic<uint32_t> currentScale{1};
    std::atomic<uint32_t> aaSamples{1};
    // The player's anti-aliasing choice (F3): samples per output pixel, on top
    // of the samples the output scale needs to build the larger image.
    uint32_t requestedSamples = 1;
    uint32_t maxAASamples() const
    {
        // Same device capability predicate used by the pinned renderer.
        if (device.supports_subgroup_size_log2(true, 4, 6)) return 16;
        if (device.supports_subgroup_size_log2(true, 3, 6)) return 8;
        return 4;
    }
    // 2x output reads a 2x2 sample grid, 4x output a 4x4 grid. 1x reads the 2x2 grid too: interlaced frame-mode
    // fields come out at native width and full height (issue 009 v4, paraLLEl-GS patch 0004).
    // (The numbers live in runtime/gs/gs_aa_choice.h, issue 068: the settings page works out from them which
    // anti-aliasing choices have an effect.)
    static uint32_t minSamplesFor(uint32_t scale) { return ps2x::gs::aa::samplesNeeded(scale); }
    uint32_t supportedScale(uint32_t scale) const
    {
        if (scale == 4u && maxAASamples() >= 16u) return 4u;
        return scale >= 2u ? 2u : 1u;
    }
    uint32_t effectiveSamples(uint32_t scale) const
    {
        return std::min(requestedSamples * minSamplesFor(scale), maxAASamples());
    }
    void flushIfDirty()
    {
        if (dirty)
        {
            gs.flush();
            dirty = false;
            drawingSent();
        }
    }
    // Issue 049, amendment v3.16 (approved 2026-11-16), step 2: the game's own drawing gets a signal of its own.
    // Right after this memory's drawing went to the device, a piece of nothing is sent behind it with a signal that
    // fires when the graphics card has finished everything sent up to then; the fields' hand-over tells the
    // presenter that watches it. (Measured 2026-11-16: without it the drawing either went to the card with no signal
    // at all, or was kept back and went out with the next in-between picture's signal: the card's time for it could
    // not be told.) Asking for a signal sends what the device kept back, so the drawing reaches the card here and not
    // with the next piece that asks for one. Only for the memory whose fields a presenter watches (the game's), and
    // only while it watches. Caller holds access().
    void drawingSent()
    {
        VulkanGsHandover *fields = scanoutState.handover.get();
        if (!fields || !fields->watched())
            return;
        auto command = device.request_command_buffer();
        Vulkan::Fence done;
        device.submit(command, &done);
        fields->drawingSent(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                            std::move(done));
    }
    // Caller holds access(). Retire pending readbacks before resetting
    // geometry/history; slots own image and fence until the copy completes.
    void applyOutput(uint32_t scale)
    {
        const uint32_t samples = effectiveSamples(scale);
        if (scale == currentScale.load(std::memory_order_relaxed) &&
            samples == aaSamples.load(std::memory_order_relaxed))
            return;
        shared->flushAll(); // the change waits for the device: nothing of any memory may be open
        dirty = false;
        for (auto &slot : scanoutState.slots)
            if (slot.pending && slot.fence) slot.fence->wait();
        scanoutState.reset();
        fieldWeaver.reset();
        gs.set_super_sampling_rate(static_cast<ParallelGS::SuperSampling>(samples), true, true);
        gs.set_smooth_sprites(scale > 1u);   // DW5XL issue 047: 1x stays on the native grid
        aaSamples.store(samples, std::memory_order_relaxed);
        currentScale.store(scale, std::memory_order_relaxed);
        std::fprintf(stderr, "[gs:vulkan] Output=%ux AA=%ux (%u samples)\n", scale, samples / minSamplesFor(scale), samples);
    }

    Impl() : Impl(std::make_shared<GSVulkanDevice>(), nullptr) {}
    // `like`: a second memory on the same device, with the output scale and samples of that one (the caller holds
    // the device lock and has flushed every other memory). Without it: the renderer's first memory.
    Impl(std::shared_ptr<GSVulkanDevice> owner, const Impl *like)
        : shared(std::move(owner)), device(shared->device), mutex(shared->mutex)
    {
        ParallelGS::GSOptions opts{};
        opts.dynamic_super_sampling = true;
        const char *scaleEnv = std::getenv("PS2X_GS_SCALE");
        if (const char *aa = std::getenv("PS2X_GS_SSAA"))
        {
            const uint32_t requested = std::strtoul(aa, nullptr, 10);
            if (requested == 1 || requested == 2 || requested == 4 || requested == 8 || requested == 16)
                requestedSamples = requested;
        }
        if (like)
            requestedSamples = like->requestedSamples;
        const uint32_t outputScale = like ? like->currentScale.load(std::memory_order_relaxed)
                                          : supportedScale(scaleEnv ? std::strtoul(scaleEnv, nullptr, 10) : 1u);
        currentScale.store(outputScale, std::memory_order_relaxed);
        const uint32_t samples = effectiveSamples(outputScale);
        opts.super_sampling = static_cast<ParallelGS::SuperSampling>(samples);
        // Preserve supported sample-aware texture copies, including the game's
        // render-to-display blit; no backbuffer-promotion heuristic is enabled.
        opts.super_sampled_textures = true;
        aaSamples.store(samples, std::memory_order_relaxed);

        if (!gs.init(&device, opts))
            throw std::runtime_error("Vulkan device lacks paraLLEl-GS features");
        gs.set_smooth_sprites(outputScale > 1u);   // DW5XL issue 047: 1x stays on the native grid
        if (const char *timers = std::getenv("PS2X_CARD_STAGES"); timers && *timers && *timers != '0')
        {
            // DW5XL-DEBUG (issue 049 v3.14 step 7): the renderer's timers; everything else of its debug mode as default.
            ParallelGS::DebugMode mode{};
            mode.timestamps = true;
            gs.set_debug_mode(mode);
            stages.on = true;
            stages.name = like ? "pictures" : "game";
            std::fprintf(stderr, "[card:stages] memory=%s the renderer's timers on\n", stages.name);
        }
        scanout.Initialize(snapshot.data(), vramBytes);
        const auto &gpu = device.get_gpu_properties();
        if (gpu.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
            throw std::runtime_error("software Vulkan devices are not a GPU renderer");
        if (like && like->shared != shared)
            std::fprintf(stderr, "[gs:vulkan] a GS memory on the pictures' device object (AA=%u samples)\n",
                static_cast<unsigned>(opts.super_sampling));
        else if (like)
            std::fprintf(stderr, "[gs:vulkan] a second GS memory on the same device (AA=%u samples)\n",
                static_cast<unsigned>(opts.super_sampling));
        else
            std::fprintf(stderr, "[gs:vulkan] device=%s vendor=0x%04x device=0x%04x; GPU compute rasterization (AA=%u samples)\n",
                gpu.deviceName, gpu.vendorID, gpu.deviceID, static_cast<unsigned>(opts.super_sampling));
        shared->memories.push_back(&gs);
        // Amendment v3.10: the second memory is the pictures'. Its flush moves the device on to the next frame
        // context only when that does not wait for the graphics card (ps2x::gs::holdFrameContext). The device is
        // asked where the flush would move on: every command buffer of this memory is submitted there, and the
        // question is not asked while another memory has work open (it waits for open command buffers).
        const ps2x::gs::Memory memory = like ? ps2x::gs::Memory::Pictures : ps2x::gs::Memory::Game;
        gs.set_frame_context_hold([this, memory] {
            return ps2x::gs::holdFrameContext(memory, shared->otherOpen(&gs), [this] {
                if (!ps2x::hold::enabled())
                    return !device.next_frame_context_is_non_blocking();
                const uint64_t from = ps2x::hold::nowNs();
                const bool wouldWait = !device.next_frame_context_is_non_blocking();
                (wouldWait ? ps2x::hold::counters().contextLeft : ps2x::hold::counters().contextMoved).add(ps2x::hold::nowNs() - from);
                return wouldWait;
            });
        });
    }
    ~Impl()
    {
        auto lock = access();
        shared->flushAll(); device.wait_idle();
        shared->memories.erase(std::remove(shared->memories.begin(), shared->memories.end(), &gs), shared->memories.end());
        // The renderer flushes once more when it goes (without the device lock): the frame context stays.
        gs.set_frame_context_hold([] { return true; });
        const char *stats = std::getenv("PS2X_STATS");
        if (stats && *stats && *stats != '0')
            std::fprintf(stderr, "[gs:vulkan] draws=%llu GPU scanouts=%llu CPU display conversions=%llu\n",
                static_cast<unsigned long long>(draws), static_cast<unsigned long long>(gpuPresentations),
                static_cast<unsigned long long>(convertedPresentations));
    }

    // The device lock as its callers hold it. DW5XL-DEBUG PS2X_HOLD_TRACE: with the trace on it also counts how
    // long the caller waited for the lock and how long it held it, by what the thread is doing (ps2x::hold).
    struct Access
    {
        explicit Access(std::mutex &mutex)
            : m_lock(mutex, std::defer_lock), m_timed(ps2x::hold::enabled()), m_role(ps2x::hold::t_role)
        {
            lock();
        }
        Access(Access &&other) noexcept
            : m_lock(std::move(other.m_lock)), m_timed(other.m_timed), m_role(other.m_role), m_from(other.m_from)
        {
            other.m_timed = false;
        }
        Access(const Access &) = delete;
        Access &operator=(const Access &) = delete;
        ~Access()
        {
            if (m_lock.owns_lock())
                held();
        }
        void lock()
        {
            if (!m_timed)
            {
                m_lock.lock();
                return;
            }
            const uint64_t asked = ps2x::hold::nowNs();
            m_lock.lock();
            m_from = ps2x::hold::nowNs();
            ps2x::hold::counters().lockWait[static_cast<size_t>(m_role)].add(m_from - asked);
        }
        void unlock()
        {
            held();
            m_lock.unlock();
        }

      private:
        void held()
        {
            if (m_timed)
                ps2x::hold::counters().lockHeld[static_cast<size_t>(m_role)].add(ps2x::hold::nowNs() - m_from);
        }
        std::unique_lock<std::mutex> m_lock;
        bool m_timed;
        int m_role;
        uint64_t m_from = 0;
    };
    Access access()
    {
        // EE, VU and presentation callers share this serialized device slot.
        // Granite requires a thread-local index even with one command pool.
        Access lock(mutex);
        Util::register_thread_index(0);
        Util::set_thread_logging_interface(&g_stallCounter); // issue 066: this thread's compiles are counted
        return lock;
    }

    void reg(Reg id, uint64_t bits, bool force = false)
    {
        const auto index = static_cast<unsigned>(id);
        if (force || !valid[index] || state[index] != bits)
        {
            gs.write_register(id, bits);
            state[index] = bits;
            valid[index] = true;
            dirty = true;
        }
    }
    void readSnapshot()
    {
        const void *mapped = gs.map_vram_read(0, vramBytes);
        if (!mapped) throw std::runtime_error("Vulkan GS VRAM readback failed");
        std::memcpy(snapshot.data(), mapped, vramBytes);
        dirty = false;
    }
    void submit(const GSPrimitiveBatch &b)
    {
        const auto &s = b.state; const auto &c = s.context;
        unsigned type = s.prim.type;
        if (type == GS_PRIM_TRISTRIP || type == GS_PRIM_TRIFAN) type = GS_PRIM_TRIANGLE;
        if (type == GS_PRIM_LINESTRIP) type = GS_PRIM_LINE;
        reg(Reg::PRMODECONT, 1);
        reg(Reg::FRAME_1, c.frame.fbp | (uint64_t(c.frame.fbw) << 16) |
            (uint64_t(c.frame.psm) << 24) | (uint64_t(c.frame.fbmsk) << 32));
        reg(Reg::ZBUF_1, c.zbuf.zbp | (uint64_t(c.zbuf.psm & 15) << 24) | (uint64_t(c.zbuf.zmask) << 32));
        reg(Reg::SCISSOR_1, c.scissor.x0 | (uint64_t(c.scissor.x1) << 16) |
            (uint64_t(c.scissor.y0) << 32) | (uint64_t(c.scissor.y1) << 48));
        reg(Reg::XYOFFSET_1, c.xyoffset.ofx | (uint64_t(c.xyoffset.ofy) << 32));
        // Palette events already arrive separately via LoadClut.
        const bool autoMip = (c.tex1 & (1ull << 9)) != 0;
        const bool enteringAutoMip = autoMip && (!valid[unsigned(Reg::TEX1_1)] || !(state[unsigned(Reg::TEX1_1)] & (1ull << 9)));
        reg(Reg::TEX1_1, c.tex1);
        reg(Reg::TEX0_1, tex0Bits(c.tex0, false), enteringAutoMip);
        reg(Reg::CLAMP_1, c.clamp);
        // The current frontend stores explicit MIPTBP writes, but does not
        // materialize MTBA-generated values. Preserve the library's generated
        // mip addresses rather than overwriting them with an absent zero value.
        if (!autoMip || c.miptbp1 != 0) reg(Reg::MIPTBP1_1, c.miptbp1);
        reg(Reg::MIPTBP2_1, c.miptbp2);
        reg(Reg::ALPHA_1, c.alpha); reg(Reg::TEST_1, c.test); reg(Reg::FBA_1, c.fba);
        reg(Reg::TEXCLUT, texclutBits(s.texclut));
        reg(Reg::TEXA, s.texa.ta0 | (uint64_t(s.texa.aem) << 15) | (uint64_t(s.texa.ta1) << 32));
        reg(Reg::FOGCOL, s.fogR | (uint64_t(s.fogG) << 8) | (uint64_t(s.fogB) << 16));
        reg(Reg::PABE, s.pabe); reg(Reg::SCANMSK, s.scanmsk);
        reg(Reg::DIMX, s.dimx); reg(Reg::DTHE, s.dthe); reg(Reg::COLCLAMP, s.colclamp);
        const auto &p = s.prim;
        // Independent frontend batches use list primitives in context zero.
        reg(Reg::PRIM, type | (uint64_t(p.iip) << 3) | (uint64_t(p.tme) << 4) |
            (uint64_t(p.fge) << 5) | (uint64_t(p.abe) << 6) | (uint64_t(p.aa1) << 7) |
            (uint64_t(p.fst) << 8) | (uint64_t(p.fix) << 10), true);
        for (unsigned i = 0; i < b.vertexCount && i < b.vertices.size(); ++i)
        {
            const auto &v = b.vertices[i];
            reg(Reg::RGBAQ, v.r | (uint64_t(v.g) << 8) | (uint64_t(v.b) << 16) |
                (uint64_t(v.a) << 24) | (uint64_t(std::bit_cast<uint32_t>(v.q)) << 32), true);
            reg(Reg::ST, std::bit_cast<uint32_t>(v.s) | (uint64_t(std::bit_cast<uint32_t>(v.t)) << 32), true);
            reg(Reg::UV, v.u | (uint64_t(v.v) << 16), true);
            reg(Reg::FOG, uint64_t(v.fog) << 56, true);
            const auto x = uint16_t(int32_t(std::nearbyint(v.x * 16.0f)));
            const auto y = uint16_t(int32_t(std::nearbyint(v.y * 16.0f)));
            reg(Reg::XYZ2, x | (uint64_t(y) << 16) | (uint64_t(uint32_t(v.z)) << 32), true);
        }
        ++draws;
    }

    void imagePacket(const uint8_t *data, size_t count)
    {
        while (count)
        {
            const size_t bytes = std::min<size_t>(count, 0x7fff * 16u);
            const uint64_t qwords = (bytes + 15u) / 16u;
            std::vector<uint8_t> packet(size_t(qwords) * 16u + 16u);
            const uint64_t tag = qwords | (1ull << 15) | (2ull << 58);
            std::memcpy(packet.data(), &tag, 8);
            std::memcpy(packet.data() + 16, data, bytes);
            gs.gif_transfer(2, packet.data(), packet.size());
            dirty = true;
            count -= bytes; data += bytes;
        }
    }
};

GSVulkanBackend::GSVulkanBackend() : m_impl(std::make_unique<Impl>()) {}
GSVulkanBackend::GSVulkanBackend(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
bool GSVulkanBackend::WindowSupport() const { return m_impl->shared->windowSupport; }

// DW5XL (issue 049, amendment v3.12 step 3).
std::shared_ptr<GSVulkanPresenterLink> GSVulkanBackend::PresenterLink()
{
    auto lock = m_impl->access();
    auto &p = *m_impl;
    if (!p.link)
    {
        auto link = std::make_shared<GSVulkanPresenterLink>();
        link->renderer = p.shared;
        link->context = p.shared->context;
        link->queues = p.shared->queues;
        link->windowSupport = p.shared->windowSupport;
        // Three places: the picture the presenter shows, the next one it takes before it lets the first go, and
        // one for the renderer to write. With those the renderer always has a place.
        link->fields = std::make_shared<VulkanGsHandover>(p.shared, 3u);
        p.scanoutState.handover = link->fields; // read by every scan-out of the game's fields (presentVulkanGs)
        // Step 5: the in-between pictures. A presenter holds the ones of the next few display refreshes, the
        // one it shows and the one it showed before; twelve places are the pictures of two game frames at five
        // pictures a frame, and those. Images are made as places are first used.
        link->pictures = std::make_shared<VulkanGsHandover>(p.shared, 12u);
        p.pictureScanout.handover = link->pictures; // read by every picture read (SubmitPictureRead)
        p.link = std::move(link);
    }
    return p.link;
}

// DW5XL (issue 049, amendment v3.22 M4): the picture reads of this memory go to `first`'s hand-over of in-between
// pictures. The hand-over's renderer side wants the device lock, which every memory of the device shares.
bool GSVulkanBackend::SharePictureHandover(GSRasterBackend &first)
{
    auto *other = dynamic_cast<GSVulkanBackend *>(&first);
    if (!other || other == this || other->m_impl->shared != m_impl->shared)
        return false;
    const std::shared_ptr<GSVulkanPresenterLink> link = other->PresenterLink(); // made there if needed
    if (!link || !link->pictures)
        return false;
    auto lock = m_impl->access();
    m_impl->pictureScanout.handover = link->pictures;
    return true;
}

// DW5XL (issue 049, fact-finding 2026-11-11): a second GS memory on this renderer's device.
std::unique_ptr<GSRasterBackend> GSVulkanBackend::MakeSecondMemory()
{
    auto lock = m_impl->access();
    auto &p = *m_impl;
    // Making a GS memory waits for the device to be idle: nothing of any memory may be open.
    p.shared->flushAll();
    p.dirty = false;
    return std::unique_ptr<GSRasterBackend>(new GSVulkanBackend(std::make_unique<Impl>(p.shared, &p)));
}

// DW5XL (issue 049, amendment v3.25 M3): a GS memory on the pictures' device object (made at the first call).
std::unique_ptr<GSRasterBackend> GSVulkanBackend::MakePicturesMemory()
{
    auto &p = *m_impl;
    std::shared_ptr<GSVulkanDevice> pictures;
    {
        auto lock = p.access();
        pictures = p.picturesDevice;
    }
    if (!pictures)
    {
        // Made without the game's lock (reading the shader store takes a while); the first one made is kept.
        auto made = std::make_shared<GSVulkanDevice>(GSVulkanDevice::PicturesOf{}, *p.shared);
        auto lock = p.access();
        if (!p.picturesDevice)
            p.picturesDevice = std::move(made);
        pictures = p.picturesDevice;
    }
    // Making a GS memory waits for its device object to be idle: nothing of its other memories may be open. The game's
    // memory is read for its output scale and samples only.
    std::lock_guard<std::mutex> own(pictures->mutex);
    pictures->flushAll();
    return std::unique_ptr<GSRasterBackend>(new GSVulkanBackend(std::make_unique<Impl>(pictures, &p)));
}

bool GSVulkanBackend::SharesDeviceWith(const GSRasterBackend &other) const
{
    const auto *o = dynamic_cast<const GSVulkanBackend *>(&other);
    return o && o->m_impl->shared == m_impl->shared;
}

namespace
{
    // DW5XL-DEBUG PS2X_HOLD_TRACE: one backend function from start to end, its wait for the device lock included.
    struct HoldTimed
    {
        ps2x::hold::Counter *counter;
        uint64_t from;
        explicit HoldTimed(ps2x::hold::Counter &c)
            : counter(ps2x::hold::enabled() ? &c : nullptr), from(counter ? ps2x::hold::nowNs() : 0u) {}
        ~HoldTimed()
        {
            if (counter)
                counter->add(ps2x::hold::nowNs() - from);
        }
    };
}

bool GSVulkanBackend::CopyPagesFrom(GSRasterBackend &source, const std::bitset<512> &pages)
{
    HoldTimed holdTimed(ps2x::hold::counters().copyPages);
    auto *from = dynamic_cast<GSVulkanBackend *>(&source);
    if (!from || from == this)
        return false;
    // Amendment v3.25 (M3): a memory on another device object of the same graphics card (the pictures' own): the
    // source's lock first, then this one's (every caller takes them in that order).
    const bool sameDevice = from->m_impl->shared == m_impl->shared;
    if (!sameDevice && from->m_impl->shared->context.get() != m_impl->shared->context.get())
        return false;
    std::optional<Impl::Access> sourceLock;
    if (!sameDevice)
        sourceLock.emplace(from->m_impl->access());
    auto lock = m_impl->access(); // one lock for the device: it covers both memories (v3.25: of its device object)
    auto &p = *m_impl;
    auto &s = *from->m_impl;
    if (p.currentScale.load(std::memory_order_relaxed) != s.currentScale.load(std::memory_order_relaxed) ||
        p.aaSamples.load(std::memory_order_relaxed) != s.aaSamples.load(std::memory_order_relaxed))
    {
        p.requestedSamples = s.requestedSamples;
        p.applyOutput(s.currentScale.load(std::memory_order_relaxed));
    }
    std::vector<uint32_t> list;
    for (uint32_t page = 0; page < 512u; ++page)
        if (pages.test(page))
            list.push_back(page);
    const bool sourceHadDrawing = s.dirty;
    // Amendment v3.25 (M3): the two device objects share the graphics card's queues, and the order there is what
    // orders the copy (patch 0007's barriers cover everything before and after it in the queue). Each device object
    // holds back what it submits until a fence or semaphore is asked for or its frame context moves on, so: the
    // source's work goes to the queue before the copy, and the copy before the source can submit more.
    if (!sameDevice)
    {
        s.gs.flush();
        s.device.flush_frame();
    }
    if (!p.gs.copy_pages_from(s.gs, list.data(), list.size())) // flushes both first
        return false;
    if (!sameDevice)
        p.device.flush_frame();
    s.dirty = false;
    if (sourceHadDrawing)
        s.drawingSent(); // amendment v3.16: the source's drawing (the game's) has just gone to the device
    p.gs.get_register_state() = s.gs.get_register_state();
    p.gs.clobber_register_state();
    p.state = s.state;
    p.valid = s.valid;
    p.transfer = s.transfer;
    p.transferState = s.transferState;
    p.uploadedBytes = s.uploadedBytes;
    p.uploadTail = s.uploadTail;
    p.fifo = s.fifo;
    p.fifoRead = s.fifoRead;
    p.dirty = true; // the copies are submitted with the next flush
    return true;
}
GSVulkanBackend::~GSVulkanBackend() = default;
void GSVulkanBackend::Initialize(uint8_t *vram, uint32_t size)
{
    if (!vram || size < vramBytes) throw std::invalid_argument("Vulkan GS needs 4 MiB VRAM");
    auto lock = m_impl->access();
    auto *dst = m_impl->gs.map_vram_write(0, vramBytes);
    if (!dst) throw std::runtime_error("Vulkan GS initial VRAM mapping failed");
    std::memcpy(dst, vram, vramBytes);
    m_impl->gs.end_vram_write(0, vramBytes);
    m_impl->gs.reset_context_state(); m_impl->valid.fill(false);
    m_impl->transfer = {}; m_impl->uploadedBytes = 0;
    m_impl->uploadTail.clear(); m_impl->fifo.clear(); m_impl->fifoRead = 0;
    m_impl->transferState = {}; m_impl->transferState.direction = 3;
    m_impl->dirty = true;
    m_impl->initialized = true;
}
void GSVulkanBackend::Reset()
{
    auto lock = m_impl->access();
    m_impl->gs.flush(); m_impl->gs.reset_context_state(); m_impl->valid.fill(false);
    m_impl->dirty = false;
    m_impl->scanoutState.reset();
    m_impl->transferState = {}; m_impl->transferState.direction = 3;
    m_impl->fifo.clear(); m_impl->fifoRead = 0; m_impl->uploadTail.clear();
}
void GSVulkanBackend::Submit(const GSPrimitiveBatch &b) { auto lock = m_impl->access(); m_impl->submit(b); }
void GSVulkanBackend::LoadClut(const GSTex0Reg &t, const GSTexClutReg &c)
{
    auto lock = m_impl->access();
    m_impl->reg(Reg::TEXCLUT, texclutBits(c)); m_impl->reg(Reg::TEX0_1, tex0Bits(t, true), true);
}
void GSVulkanBackend::BeginTransfer(const GSTransferCommand &c)
{
    auto lock = m_impl->access();
    auto &p = *m_impl;
    p.transfer = c; p.transferState = {}; p.transferState.direction = c.direction;
    p.transferState.totalPixels = uint32_t(c.trxreg.rrw) * c.trxreg.rrh;
    p.transferState.x = c.trxpos.dsax; p.transferState.y = c.trxpos.dsay;
    p.uploadedBytes = 0; p.uploadTail.clear(); p.fifo.clear(); p.fifoRead = 0;
    const auto &b = c.bitbltbuf; const auto &pos = c.trxpos;
    p.reg(Reg::BITBLTBUF, b.sbp | (uint64_t(b.sbw) << 16) | (uint64_t(b.spsm) << 24) |
        (uint64_t(b.dbp) << 32) | (uint64_t(b.dbw) << 48) | (uint64_t(b.dpsm) << 56), true);
    p.reg(Reg::TRXPOS, pos.ssax | (uint64_t(pos.ssay) << 16) | (uint64_t(pos.dsax) << 32) |
        (uint64_t(pos.dsay) << 48) | (uint64_t(pos.dir) << 59), true);
    p.reg(Reg::TRXREG, c.trxreg.rrw | (uint64_t(c.trxreg.rrh) << 32), true);
    p.reg(Reg::TRXDIR, c.direction, true);
    if (c.direction == 1)
    {
        const size_t bytes = (size_t(p.transferState.totalPixels) * transferBits(b.spsm) + 7u) / 8u;
        p.fifo.resize((bytes + 15u) & ~size_t(15u));
        if (!p.fifo.empty()) p.gs.read_transfer_fifo(p.fifo.data(), uint32_t(p.fifo.size() / 16));
        p.fifo.resize(bytes); p.transferState.localToHostPendingBytes = bytes;
        p.transferState.copiedPixels = p.transferState.totalPixels;
        p.transferState.direction = 3;
    }
    else if (c.direction == 2) { p.transferState.copiedPixels = p.transferState.totalPixels; p.transferState.direction = 3; }
}
void GSVulkanBackend::UploadImage(const uint8_t *data, uint32_t bytes)
{
    if (!data || !bytes) return;
    auto lock = m_impl->access(); auto &p = *m_impl;
    if (p.transferState.direction != 0 || !p.transferState.totalPixels) return;
    const uint32_t bits = transferBits(p.transfer.bitbltbuf.dpsm);
    if (!bits || !p.transfer.trxreg.rrw) return;
    p.uploadTail.insert(p.uploadTail.end(), data, data + bytes); p.uploadedBytes += bytes;
    p.transferState.copiedPixels = uint32_t(std::min<uint64_t>(p.transferState.totalPixels, p.uploadedBytes * 8u / bits));
    const bool complete = p.transferState.copiedPixels == p.transferState.totalPixels;
    const size_t emit = complete ? p.uploadTail.size() : p.uploadTail.size() & ~size_t(15);
    if (emit) { p.imagePacket(p.uploadTail.data(), emit); p.uploadTail.erase(p.uploadTail.begin(), p.uploadTail.begin() + emit); }
    const uint32_t position = complete ? ((p.transferState.copiedPixels - 1u) / (bits == 4 ? 2u : 1u)) * (bits == 4 ? 2u : 1u) : p.transferState.copiedPixels;
    p.transferState.x = p.transfer.trxpos.dsax + position % p.transfer.trxreg.rrw;
    p.transferState.y = p.transfer.trxpos.dsay + position / p.transfer.trxreg.rrw;
    if (complete) { p.transferState.direction = 3; p.transferState.totalPixels = 0; }
}
void GSVulkanBackend::Flush() { auto lock = m_impl->access(); m_impl->flushIfDirty(); }
uint32_t GSVulkanBackend::TakeRenderPasses()
{
    auto lock = m_impl->access(); m_impl->flushIfDirty();
    return m_impl->gs.consume_flush_stats().num_render_passes;
}
void GSVulkanBackend::TextureFlush() { auto lock = m_impl->access(); m_impl->reg(Reg::TEXFLUSH, 0, true); }
void GSVulkanBackend::Sync(GSSyncReason reason)
{
    auto lock = m_impl->access(); m_impl->flushIfDirty();
    if (reason == GSSyncReason::Reset) { m_impl->shared->flushAll(); m_impl->device.wait_idle(); }
}
void GSVulkanBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    auto lock = m_impl->access(); m_impl->readSnapshot(); out = m_impl->snapshot;
}
uint32_t GSVulkanBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    auto lock = m_impl->access(); m_impl->readSnapshot(); return m_impl->scanout.ReadVram(psm, base, bw, x, y);
}
void GSVulkanBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    auto lock = m_impl->access(); auto &p = *m_impl; p.readSnapshot();
    p.scanout.WriteVram(psm, base, bw, x, y, value);
    auto *mapped = p.gs.map_vram_write(0, vramBytes); std::memcpy(mapped, p.snapshot.data(), vramBytes);
    p.gs.end_vram_write(0, vramBytes);
    p.dirty = true;
}
// DW5XL (issue 049 v3.2): the read of an in-between picture is a field's read with a queue of its own.
bool GSVulkanBackend::SubmitPictureRead(const GSPresentationRequest &request)
{
    HoldTimed holdTimed(ps2x::hold::counters().pictureRead);
    auto lock = m_impl->access();
    auto &p = *m_impl;
    // Issue 049, amendment v3.9: no place in the ring (the read three reads before is unfinished on the graphics
    // card): the picture is not read, and nothing waits.
    if (!vulkanGsPictureReadHasPlace(p.pictureScanout))
        return false;
    try
    {
        presentVulkanGs(p.gs, p.device, p.pictureScanout, request, p.currentScale.load(std::memory_order_relaxed),
                        p.dirty, p.requestedSamples > 1u, true);
    }
    catch (const std::exception &error)
    {
        static bool s_logged = false;
        if (!s_logged)
            std::fprintf(stderr, "[gs:vulkan] picture read not supported: %s\n", error.what());
        s_logged = true;
        return false;
    }
    p.dirty = false;
    ++p.stages.pictures; // DW5XL-DEBUG PS2X_CARD_STAGES
    p.stagesReport();
    return true;
}

bool GSVulkanBackend::PictureReadHasPlace()
{
    auto lock = m_impl->access();
    return vulkanGsPictureReadHasPlace(m_impl->pictureScanout);
}

bool GSVulkanBackend::CollectPictureReads(std::vector<GSPictureRead> &out)
{
    ps2x::hold::Scope holdRole(ps2x::hold::Present); // DW5XL-DEBUG PS2X_HOLD_TRACE: the window's work
    auto lock = m_impl->access();
    auto &p = *m_impl;
    p.pictureScanout.recycleRetired();
    collectVulkanGsReads(p.device, p.pictureScanout);
    std::vector<VulkanGsScanoutState::StagedRead> reads = std::move(p.pictureScanout.staged);
    p.pictureScanout.staged.clear();
    if (reads.empty())
        return false;
    lock.unlock(); // the copies run without the device lock, as a field's do: the GS worker keeps drawing
    bool any = false;
    std::vector<VulkanGsScanoutState::StagedRead> one(1);
    for (auto &read : reads)
    {
        // Every picture comes out by itself (a field's reads collapse into the newest one).
        GSPictureRead picture;
        picture.tag = read.tag;
        picture.field = read.vsyncTick;
        one.front() = std::move(read);
        if (finishVulkanGsPresentInto(p.device, p.pictureScanout, one, &p.pictureWeaver, picture.frame) && picture.frame)
        {
            out.push_back(std::move(picture));
            any = true;
        }
        read = std::move(one.front());
    }
    lock.lock();
    for (auto &read : reads)
        p.pictureScanout.retired.push_back(std::move(read));
    return any;
}

std::function<void(uint64_t)> GSVulkanBackend::PictureReadWaiter(bool &collectable)
{
    auto lock = m_impl->access();
    auto &p = *m_impl;
    // A finished read: staged already, or in a slot whose GPU work is done.
    collectable = !p.pictureScanout.staged.empty();
    for (auto &slot : p.pictureScanout.slots)
        collectable = collectable || (slot.pending && slot.fence && vulkanGsReadFinished(slot));
    if (collectable)
        return {}; // nothing to wait for, so no wait is announced
    // The wait is announced here, under the device lock, and lasts as long as the returned function (amendment
    // v3.9: the GS thread's questions about that read do not wait behind it).
    auto wait = std::make_shared<ps2x::gs::ReadWait>(pendingReadWait(p.pictureScanout, UINT64_MAX));
    if (!*wait)
        return {};
    return [wait](uint64_t timeoutNs) { wait->wait(timeoutNs); };
}

GSTransferSnapshot GSVulkanBackend::GetTransferSnapshot() const
{
    auto lock = m_impl->access(); return m_impl->transferState;
}
uint32_t GSVulkanBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    if (!dst || !maxBytes) return 0;
    auto lock = m_impl->access(); auto &p = *m_impl;
    const auto count = uint32_t(std::min<size_t>(maxBytes, p.fifo.size() - p.fifoRead));
    if (dst && count) std::memcpy(dst, p.fifo.data() + p.fifoRead, count);
    p.fifoRead += count; p.transferState.localToHostPendingBytes = p.fifo.size() - p.fifoRead; return count;
}
bool GSVulkanBackend::ClearFramebuffer(const GSContext &c, uint32_t rgba)
{
    if (!c.frame.fbw || (c.frame.psm != GS_PSM_CT32 && c.frame.psm != GS_PSM_CT24 &&
        c.frame.psm != GS_PSM_CT16 && c.frame.psm != GS_PSM_CT16S)) return false;
    GSPrimitiveBatch b{}; b.state.context = c;
    b.state.context.test = 0; b.state.context.zbuf.zmask = true; b.state.prim.type = GS_PRIM_SPRITE;
    b.state.colclamp = 1; b.vertexCount = 2;
    b.vertices[0].x = float(c.scissor.x0) + c.xyoffset.ofx / 16.0f;
    b.vertices[0].y = float(c.scissor.y0) + c.xyoffset.ofy / 16.0f;
    b.vertices[1].x = float(c.scissor.x1 + 1u) + c.xyoffset.ofx / 16.0f;
    b.vertices[1].y = float(c.scissor.y1 + 1u) + c.xyoffset.ofy / 16.0f;
    for (auto &v : b.vertices) { v.r = uint8_t(rgba); v.g = uint8_t(rgba >> 8);
        v.b = uint8_t(rgba >> 16); v.a = uint8_t(rgba >> 24); }
    Submit(b); return true;
}
bool GSVulkanBackend::PresentInto(const GSPresentationRequest &request, PresentationFrame &out)
{
    ps2x::hold::Scope holdRole(ps2x::hold::Present); // DW5XL-DEBUG PS2X_HOLD_TRACE: the window's work
    auto lock = m_impl->access(); auto &p = *m_impl;
    bool gpuScanout = false;
    bool updated = false;
    // The previous presentation's copied reads release their buffers here, under the device lock.
    p.scanoutState.recycleRetired();
    try
    {
        presentVulkanGs(p.gs, p.device, p.scanoutState, request,
                        p.currentScale.load(std::memory_order_relaxed), p.dirty, p.requestedSamples > 1u);
        p.dirty = false;
        gpuScanout = true;
        ++p.gpuPresentations;
        ++p.stages.pictures; // DW5XL-DEBUG PS2X_CARD_STAGES
        p.stagesReport();
    }
    catch (const std::exception &error)
    {
        // Preserve the fixed host viewport contract for display modes outside
        // the bounded GPU scanout bridge (native size). Rasterization remains Vulkan.
        std::fprintf(stderr, "[gs:vulkan] CPU display conversion: %s\n", error.what());
        p.readSnapshot();
        out = p.scanout.PresentFromLocalMemory(request, &p.fieldWeaver);
        updated = static_cast<bool>(out);
        ++p.convertedPresentations;
        if (!p.shared->otherOpen(&p.gs))
            p.device.next_frame_context();
    }
    const char *stats = std::getenv("PS2X_STATS");
    if (stats && *stats && *stats != '0' && (p.gpuPresentations + p.convertedPresentations) % 300u == 0)
        std::fprintf(stderr, "[gs:vulkan] draws=%llu GPU scanouts=%llu CPU display conversions=%llu\n",
            static_cast<unsigned long long>(p.draws), static_cast<unsigned long long>(p.gpuPresentations),
            static_cast<unsigned long long>(p.convertedPresentations));
    // Copy the completed readbacks without the device lock: the GS worker can keep drawing meanwhile.
    // Each read's slot buffer is only reused by a later presentation (this thread), after the copy.
    std::vector<VulkanGsScanoutState::StagedRead> reads = std::move(p.scanoutState.staged);
    p.scanoutState.staged.clear();
    lock.unlock();
    if (gpuScanout)
    {
        updated = finishVulkanGsPresentInto(p.device, p.scanoutState, reads, &p.fieldWeaver, out);
    }
    else if (!reads.empty())
    {
        PresentationFrame discarded;
        finishVulkanGsPresentInto(p.device, p.scanoutState, reads, &p.fieldWeaver, discarded);
    }
    lock.lock();
    p.scanoutState.retired = std::move(reads);
    return updated;
}
bool GSVulkanBackend::SubmitFieldScanout(const GSPresentationRequest &request)
{
    HoldTimed holdTimed(ps2x::hold::counters().fieldScanout);
    // GS side, in order with the game's GS work (issue 023): reads the field the PS2 has just finished showing.
    auto lock = m_impl->access(); auto &p = *m_impl;
    try
    {
        presentVulkanGs(p.gs, p.device, p.scanoutState, request,
                        p.currentScale.load(std::memory_order_relaxed), p.dirty, p.requestedSamples > 1u);
    }
    catch (const std::exception &error)
    {
        // Display modes outside the GPU scanout bridge: the window reads them itself (PresentInto, CPU conversion,
        // which also reports other errors as before). Never thrown across the GS worker.
        static bool s_logged = false;
        if (!s_logged)
            std::fprintf(stderr, "[gs:vulkan] field scanout not supported, window reads instead: %s\n", error.what());
        s_logged = true;
        return false;
    }
    p.dirty = false;
    ++p.gpuPresentations;
    ++p.stages.pictures; // DW5XL-DEBUG PS2X_CARD_STAGES
    p.stagesReport();
    return true;
}
bool GSVulkanBackend::CollectFieldScanouts(PresentationFrame &out, uint64_t waitForField, uint64_t maxField)
{
    ps2x::hold::Scope holdRole(ps2x::hold::Present); // DW5XL-DEBUG PS2X_HOLD_TRACE: the window's work
    auto lock = m_impl->access(); auto &p = *m_impl;
    p.scanoutState.recycleRetired();
    if (waitForField != UINT64_MAX)
    {
        // The window waits for the field it is about to show, without the device lock (the GS worker keeps drawing);
        // bounded by one PAL field like the field wait itself.
        // The wait is announced under the device lock and let go before the reads are asked about below.
        ps2x::gs::ReadWait wait = pendingReadWait(p.scanoutState, waitForField);
        if (wait)
        {
            lock.unlock();
            wait.wait(20'000'000ull);
            lock.lock();
        }
    }
    collectVulkanGsReads(p.device, p.scanoutState, maxField);
    // Copy without the device lock, as PresentInto does.
    std::vector<VulkanGsScanoutState::StagedRead> reads = std::move(p.scanoutState.staged);
    p.scanoutState.staged.clear();
    lock.unlock();
    const bool updated = finishVulkanGsPresentInto(p.device, p.scanoutState, reads, &p.fieldWeaver, out);
    lock.lock();
    p.scanoutState.retired = std::move(reads);
    return updated;
}
PresentationFrame GSVulkanBackend::Present(const GSPresentationRequest &request)
{
    auto &p = *m_impl;
    PresentInto(request, p.scanoutState.lastFrame);
    std::lock_guard<std::mutex> lock(p.scanoutState.frameMutex);
    return p.scanoutState.lastFrame;
}

void GSVulkanBackend::SetResolutionScale(uint32_t scale)
{
    auto lock = m_impl->access();
    m_impl->applyOutput(m_impl->supportedScale(scale));
}

uint32_t GSVulkanBackend::GetResolutionScale() const
{
    return m_impl->currentScale.load(std::memory_order_relaxed);
}

void GSVulkanBackend::SetAASamples(uint32_t samples)
{
    if (samples != 1 && samples != 2 && samples != 4 && samples != 8 && samples != 16) return;
    auto lock = m_impl->access();
    auto &p = *m_impl;
    p.requestedSamples = samples;
    p.applyOutput(p.currentScale.load(std::memory_order_relaxed));
}

uint32_t GSVulkanBackend::GetAASamples() const
{
    // Effective AA per output pixel (samples beyond what the output scale needs).
    return std::max(1u, m_impl->aaSamples.load(std::memory_order_relaxed) /
                            Impl::minSamplesFor(m_impl->currentScale.load(std::memory_order_relaxed)));
}

// Issue 068: the graphics card's limit of samples a pixel (what the device can do: it does not change while the
// renderer lives).
uint32_t GSVulkanBackend::GetAASampleLimit() const
{
    return m_impl->maxAASamples();
}

// DW5XL (issue 027): save states. paraLLEl-GS keeps its own copy of VRAM and its register state; both go through
// its own interface (map_vram_read/map_vram_write, the register structs, clobber_register_state() after writing
// them back). Scanout buffers and the field weaver are rebuilt from the next fields, not saved.
void GSVulkanBackend::SerializeState(ps2x::StateArchive &a)
{
    auto lock = m_impl->access();
    auto &p = *m_impl;
    p.gs.flush();
    a.tag("GSVK");
    std::vector<uint8_t> vram(vramBytes);
    if (a.saving())
    {
        const void *mapped = p.gs.map_vram_read(0, vramBytes);
        if (!mapped)
            throw ps2x::StateError("Vulkan GS VRAM readback failed");
        std::memcpy(vram.data(), mapped, vramBytes);
    }
    a.raw(vram.data(), vramBytes);
    ParallelGS::RegisterState regs = p.gs.get_register_state();
    ParallelGS::PrivRegisterState priv = p.gs.get_priv_register_state();
    a.value(regs);
    a.value(priv);
    a.value(p.state);
    a.value(p.valid);
    a.value(p.transfer);
    a.value(p.transferState);
    a.value(p.uploadedBytes);
    a.vector(p.uploadTail);
    a.vector(p.fifo);
    uint64_t fifoRead = p.fifoRead;
    a.value(fifoRead);
    if (a.loading())
    {
        void *mapped = p.gs.map_vram_write(0, vramBytes);
        if (!mapped)
            throw ps2x::StateError("Vulkan GS VRAM mapping failed");
        std::memcpy(mapped, vram.data(), vramBytes);
        p.gs.end_vram_write(0, vramBytes);
        p.gs.get_register_state() = regs;
        p.gs.get_priv_register_state() = priv;
        p.gs.clobber_register_state();
        std::memcpy(p.snapshot.data(), vram.data(), vramBytes);
        p.fifoRead = size_t(fifoRead);
        p.scanoutState.reset();
        p.fieldWeaver.reset();
        p.dirty = true;
    }
}
