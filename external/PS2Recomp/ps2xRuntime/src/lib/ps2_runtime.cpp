#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "runtime/host_input.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_aa_choice.h"
#include "runtime/gs/gs_present_stats.h"
#include "gs/gs_trace.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_device_queue.h"
#include "runtime/ps2_picture_device.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_stdio_pump.h"
#include "runtime/ps2_profile_markers.h"
#include "vif1_capture.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "rlgl.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <map>
#include <iostream>
#include <stdexcept>
#include <fstream>
#include <functional>
#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <cfenv>
#include <initializer_list>
#include <limits>
#include <chrono>
#include <atomic>
#include <deque>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <string>
#include <cmath>
#include "runtime/hotkeys.h"
#include "runtime/fatal_message.h"
#include "runtime/gs/gs_window_message.h"
#include "runtime/ps2_display_clock.h"
#include "runtime/ps2_fps_text.h"
#include "runtime/ps2_screen_on.h"
#include "runtime/gs/gs_shader_store.h"
#include "runtime/picture_rect.h"
#include "runtime/picture_trace.h"
#include "runtime/host_devices.h"
#include "runtime/gs/gs_game_window.h"
#include "runtime/host_window.h"

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
// DW5XL-DEBUG PS2X_WINDOW_SIZE=<width>x<height>: the window's first size, for window pictures of hidden runs at the
// size a player's window has (issue 049: SHARPEN compared between the two windows at 2560x1440). Either window.
static void firstWindowSize(int &width, int &height)
{
    width = HOST_WINDOW_WIDTH;
    height = HOST_WINDOW_HEIGHT;
    int w = 0, h = 0;
    if (const char *v = std::getenv("PS2X_WINDOW_SIZE"); v && std::sscanf(v, "%dx%d", &w, &h) == 2 && w >= 64 && h >= 64 && w <= 16384 && h <= 16384)
    {
        width = w;
        height = h;
    }
}
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;
    // Counts EE checkpoints that unwind generated code back to the scheduler. A call during which one happened
    // did not return, whatever ctx->pc says (a recursive callee can unwind with pc == the caller's own entry).
    thread_local uint64_t g_unwindEpoch = 0;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    [[noreturn]] void raiseTlbAccessFault(R5900Context *ctx, const TlbFault &fault)
    {
        const bool nested = (ctx->cop0_status & COP0_STATUS_EXL) != 0u;
        const uint32_t code = fault.kind == TlbFault::Kind::Modified ? 1u : fault.store ? 3u : 2u;
        ctx->cop0_badvaddr = fault.address;
        ctx->cop0_context = (ctx->cop0_context & 0xFF800000u) | ((fault.address >> 9u) & 0x007FFFF0u);
        ctx->cop0_entryhi = (fault.address & 0xFFFFE000u) | (ctx->cop0_entryhi & 0xFFu);
        if (!nested)
        {
            ctx->cop0_epc = ctx->in_delay_slot ? ctx->branch_pc : ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_BD) | (ctx->in_delay_slot ? COP0_CAUSE_BD : 0u);
        }
        ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) | (code << 2u);
        const bool refill = fault.kind == TlbFault::Kind::Refill && !nested;
        // EE Core v6 table4-1: refill at +0; invalid/modified/nested at +0x180.
        ctx->pc = ((ctx->cop0_status & COP0_STATUS_BEV) ? 0xBFC00200u : 0x80000000u) + (refill ? 0u : 0x180u);
        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->in_delay_slot = false;
        // Reuse the EE dispatcher's existing control transfer; no interpreter.
        throw EeDispatcherTransfer{};
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// ---------------------------------------------------------------------------
// KFIV-PC dev harness (env-driven, no header changes):
//   PS2X_HIDDEN=1            create the window hidden (headless-ish runs)
//   PS2X_LATE_VBLANK=1       log fields emitted >3 ms after their wall-clock time ([late-vblank])
//   PS2X_HUD_LOG=1           log the F2 overlay numbers every 0.5 s ([hud] tick fps vsync frameMs maxFrameMs)
//   PS2X_DUMP_DIR=<dir>      where frame PNGs go (default: cwd)
//   PS2X_DUMP_EVERY=<n>      dump the presented frame every n vsync ticks
//   PS2X_DUMP_FROM / _TO=<n> only dump ticks in [from, to] (issue 009: 4x dumps of a few scenes)
//   PS2X_EXIT_TICK=<n>       dump final.png and _Exit(0) at vsync tick n
//   PS2X_INPUT="t:BTN[+BTN]:dur,..."  scripted pad presses at vsync tick t
//   PS2X_CTRL=<file>         command file polled ~10x/s, consumed on read:
//       press BTN[+BTN] <ticks> | shot <path.png> | hostshot <path.png> | quit | tick <path.txt>
//       threads <path.txt>   (EE threads, semaphores, event flags)
//   PS2X_THREADS_AT_EXIT=1   print the thread dump to stderr at the exit tick
// Buttons: UP DOWN LEFT RIGHT START SELECT CROSS CIRCLE SQUARE TRIANGLE
//          L1 R1 L2 R2 L3 R3
// ---------------------------------------------------------------------------
// DW5XL issue 047: the game picture's shape in the window, width / height; 0 = its own display size.
static std::atomic<float> s_pictureShape{0.0f};
// DW5XL issue 047: PC SETTINGS' SHARPEN, contrast-adaptive sharpening of the picture as the window draws it (above 1x).
static std::atomic<bool> s_presentSharpen{false};
// DW5XL (issue 049, amendment v3.12): the game's one window, drawn by the renderer itself (openRendererWindow).
// A runtime built without the Vulkan renderer has no window (the PS2Recomp tree's own build, for its recompiler
// and its tests); the game's build refuses to be made that way (app/CMakeLists.txt).
#ifdef PS2X_HAS_GAME_WINDOW
static std::unique_ptr<ps2x::gs::GameWindow> s_gameWindow;
#endif

namespace ps2x_dev
{
    std::atomic<uint32_t> g_padPressedMask{0u}; // read by ps2_pad.cpp

    struct PressEvent
    {
        uint64_t start;
        uint64_t duration;
        uint32_t mask;
    };

    static std::vector<uint8_t> s_lastFrame;
    static uint32_t s_lastFrameW = 0u;
    static uint32_t s_lastFrameH = 0u;
    static uint32_t s_lastFrameRows = 1u; // rows in s_lastFrame (FB_HEIGHT)
    // DW5XL (issue 049, amendment v3.12 step 3 part 5): the renderer's own window keeps the game's picture on the
    // graphics card. Whatever needs the shown picture in s_lastFrame (a frame dump, a saved state's picture) calls
    // this first; the window's loop sets it.
    static std::function<void()> s_fetchShownPicture;
    static void fetchShownPicture()
    {
        if (s_fetchShownPicture)
            s_fetchShownPicture();
    }

    static uint32_t buttonMask(const std::string &nameIn)
    {
        std::string n;
        for (char c : nameIn)
            n.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        static const std::unordered_map<std::string, uint32_t> k{
            {"LEFT", 0x0080u}, {"DOWN", 0x0040u}, {"RIGHT", 0x0020u}, {"UP", 0x0010u},
            {"START", 0x0008u}, {"R3", 0x0004u}, {"L3", 0x0002u}, {"SELECT", 0x0001u},
            {"SQUARE", 0x8000u}, {"CROSS", 0x4000u}, {"X", 0x4000u}, {"CIRCLE", 0x2000u},
            {"O", 0x2000u}, {"TRIANGLE", 0x1000u}, {"R1", 0x0800u}, {"L1", 0x0400u},
            {"R2", 0x0200u}, {"L2", 0x0100u}};
        const auto it = k.find(n);
        if (it == k.end())
        {
            std::cerr << "[dev] unknown button '" << nameIn << "'" << std::endl;
            return 0u;
        }
        return it->second;
    }

    static uint32_t parseButtons(const std::string &spec)
    {
        uint32_t mask = 0u;
        std::stringstream ss(spec);
        std::string part;
        while (std::getline(ss, part, '+'))
            mask |= buttonMask(part);
        return mask;
    }

    static uint64_t envU64(const char *name, uint64_t def)
    {
        const char *v = std::getenv(name);
        return (v && *v) ? std::strtoull(v, nullptr, 0) : def;
    }

    // A picture (RGBA rows `stride` bytes apart) as a PNG.
    static bool writePngOf(const uint8_t *pixels, size_t stride, uint32_t width, uint32_t height, const std::string &path)
    {
        std::vector<uint8_t> px(static_cast<size_t>(width) * height * 4u);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(px.data() + static_cast<size_t>(y) * width * 4u,
                        pixels + static_cast<size_t>(y) * stride,
                        static_cast<size_t>(width) * 4u);
        for (size_t i = 3; i < px.size(); i += 4)
            px[i] = 0xFF;
        Image img{};
        img.data = px.data();
        img.width = static_cast<int>(width);
        img.height = static_cast<int>(height);
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        // DW5XL issue 047: a dump shows a wide picture's shape in the window. A 4:3 window keeps the stored picture,
        // so frame comparisons with earlier builds still work.
        const float shape = s_pictureShape.load(std::memory_order_relaxed);
        bool ok = false;
        if (shape > 1.5f)
        {
            Image wide = ImageCopy(img);
            ImageResize(&wide, static_cast<int>(std::lround(static_cast<float>(img.height) * shape)), img.height);
            ok = ExportImage(wide, path.c_str());
            UnloadImage(wide);
        }
        else
        {
            ok = ExportImage(img, path.c_str());
        }
        std::cerr << "[dev] shot " << path << (ok ? " ok" : " FAILED") << std::endl;
        return ok;
    }

    static bool writePng(const std::string &path)
    {
        fetchShownPicture();
        if (s_lastFrame.empty() || s_lastFrameW == 0u || s_lastFrameH == 0u)
            return false;
        // s_lastFrame rows are FB_WIDTH (640) pixels apart
        const size_t stride = s_lastFrame.size() / std::max<size_t>(1u, s_lastFrameRows);
        return writePngOf(s_lastFrame.data(), stride, s_lastFrameW, s_lastFrameH, path);
    }

    static std::string dumpDir()
    {
        const char *d = std::getenv("PS2X_DUMP_DIR");
        return (d && *d) ? std::string(d) : std::string(".");
    }

    // Issue 049 v3.2 (P2.3b): the in-between pictures the GS side has read out, oldest first. A picture between the
    // game's pictures N-1 and N belongs to the field that shows N and waits here until the window has shown that
    // field. P2.5 shows them at the monitor's rate; until then they are kept and counted: "in time" = read out
    // before the window frame that shows its field's own picture.
    // DW5XL-DEBUG PS2X_SMOOTH_DUMP=<dir>: with every frame dump (PS2X_DUMP_EVERY / _FROM / _TO), the in-between
    // pictures waiting for the dumped field are saved as <dir>/inb_<frame field>_<index>of<count>.png, on the frame
    // dumps' pixel grid (frame field: the field their game frame's list was sent in, normally the one before). So an
    // in-between picture and its field's own picture are always saved together.
    struct InBetweenQueue
    {
        std::deque<GSPictureRead> pictures;
        std::vector<GSPictureRead> fresh;

        // Issue 049 v3.5 (P2.5c): timed pictures, each made for one instant on screen, in the order of those
        // instants. The window hands them in as they are finished on the graphics card; the code that made a
        // picture announced its instant under the read's tag (ps2x::display_clock).
        struct TimedPicture
        {
            GSPictureRead read;
            ps2x::display_clock::Timed info;
            uint64_t windowPicture = 0u; // step 5: the window's number for a picture kept on the graphics card
        };
        std::deque<TimedPicture> timed;
        bool readerOwnsReads = false; // the window takes the pictures on the graphics card: collect() below leaves the reads alone
        struct TimedStats
        {
            uint64_t arrived = 0u, shown = 0u, late = 0u, isVoid = 0u, wrongSize = 0u, handedLate = 0u, frames = 0u;
            double readySum = 0.0, readyMax = 0.0;   // first picture of a frame: ready this long after the frame's instant
            double listSum = 0.0, listMax = 0.0;     // the frame's list arrived this long after the frame's instant
            double buildSum = 0.0, deviceSum = 0.0, readSum = 0.0; // of that: building, on the device, the read
            double buildMax = 0.0, deviceMax = 0.0, readMax = 0.0;
            double earlySum = 0.0, earlyMin = 1e9;   // a picture was ready this long before its instant
            double handedSum = 0.0, handedMin = 1e9; // a shown picture was handed over this long before its instant
        } stats;
        uint32_t lastFrame = 0u;
        bool haveFrame = false;
        double lastShownAtMs = 0.0; // the instant of the last timed picture that was shown
        // Issue 049, amendment v3.14: the game moment of the picture on screen (display_clock::Timed::momentMs; the
        // game's own picture of a frame: that frame's instant). Pictures are shown in the order of their moments.
        double lastMomentMs = -1e300;
        double lastHandMs = 0.0;    // what the window last needed from taking a picture to handing it over
        uint64_t shownForStats = 0u, hiddenForStats = 0u; // for [present:stats]: pictures shown / new field pictures not shown

        // One finished picture into the queue of timed pictures, by the instant announced under its tag.
        // `windowPicture`: the window's number for a picture that stayed on the graphics card (issue 049 v3.12 step
        // 5; the read then holds no pixels), 0 for one read into main memory. NotTimed and Void: not queued; the
        // caller keeps or drops the picture.
        enum class Added { Timed, NotTimed, Void };
        Added addTimed(GSPictureRead &picture, uint64_t windowPicture, ps2x::display_clock::Timed *told = nullptr)
        {
            {
                ps2x::display_clock::Timed info;
                if (!ps2x::display_clock::take(picture.tag, info))
                    return Added::NotTimed;
                if (told)
                    *told = info;
                ++stats.arrived;
                if (!haveFrame || info.frame != lastFrame)
                {
                    haveFrame = true;
                    lastFrame = info.frame;
                    ++stats.frames;
                    const double ready = picture.readyMs - info.instantMs, list = info.listMs - info.instantMs;
                    stats.readySum += ready;
                    stats.readyMax = std::max(stats.readyMax, ready);
                    stats.listSum += list;
                    stats.listMax = std::max(stats.listMax, list);
                    const double build = info.queuedMs - info.listMs, device = picture.startedMs - info.queuedMs,
                                 read = picture.readyMs - picture.startedMs;
                    stats.buildSum += build;
                    stats.buildMax = std::max(stats.buildMax, build);
                    stats.deviceSum += device;
                    stats.deviceMax = std::max(stats.deviceMax, device);
                    stats.readSum += read;
                    stats.readMax = std::max(stats.readMax, read);
                }
                const double early = info.atMs - picture.readyMs;
                stats.earlySum += early;
                stats.earlyMin = std::min(stats.earlyMin, early);
                if (info.isVoid)
                {
                    ++stats.isVoid;
                    if (info.loop)
                        ps2x::display_clock::loopEnded(info.tag); // v3.20: it ends here
                    return Added::Void;
                }
                auto at = timed.end();
                while (at != timed.begin() && std::prev(at)->info.atMs > info.atMs)
                    --at;
                timed.insert(at, TimedPicture{std::move(picture), info, windowPicture});
            }
            return Added::Timed;
        }
        // Set by a window that keeps timed pictures on the graphics card: a picture leaves the queue unshown.
        std::function<void(uint64_t)> dropWindowPicture;
        // The front picture is done with: `handedMs` >= 0: shown, handed to the window then; < 0: not shown (reason).
        enum class Dropped { Late, WrongSize };
        void dropFront(Dropped why)
        {
            if (why == Dropped::Late)
                ++stats.late;
            else
                ++stats.wrongSize;
            if (why == Dropped::Late)
            {
                ps2x::display_clock::Outcome outcome;
                outcome.timed = timed.front().info;
                outcome.startedMs = timed.front().read.startedMs;
                outcome.readyMs = timed.front().read.readyMs;
                outcome.handMs = lastHandMs;
                ps2x::display_clock::report(outcome);
            }
            if (why != Dropped::Late && timed.front().info.loop)
                ps2x::display_clock::loopEnded(timed.front().info.tag); // v3.20 (a late one ends with its report)
            if (timed.front().windowPicture != 0u && dropWindowPicture)
                dropWindowPicture(timed.front().windowPicture);
            if (ps2x::display_clock::logTimeline())
                std::fprintf(stderr, "[smooth:missed] refresh=%lld at=%.3f frame=%u t=%.5f ready=%.3f started=%.3f reason=%s\n",
                             static_cast<long long>(timed.front().info.refresh), timed.front().info.atMs, timed.front().info.frame,
                             timed.front().info.t, timed.front().read.readyMs, timed.front().read.startedMs, why == Dropped::Late ? "late" : "size");
            timed.pop_front();
            report();
        }
        void shownFront(double handedMs, double handMs)
        {
            const ps2x::display_clock::Timed &info = timed.front().info;
            ++stats.shown;
            ++shownForStats;
            lastShownAtMs = info.atMs;
            lastMomentMs = std::max(lastMomentMs, info.momentMs);
            lastHandMs = handMs;
            {
                ps2x::display_clock::Outcome outcome;
                outcome.timed = info;
                outcome.startedMs = timed.front().read.startedMs;
                outcome.readyMs = timed.front().read.readyMs;
                outcome.handMs = handMs;
                outcome.shown = true;
                ps2x::display_clock::report(outcome);
            }
            const double before = info.atMs - handedMs;
            stats.handedSum += before;
            stats.handedMin = std::min(stats.handedMin, before);
            stats.handedLate += before < 0.0 ? 1u : 0u;
            if (ps2x::display_clock::logTimeline())
                std::fprintf(stderr, "[smooth:shown] refresh=%lld at=%.3f frame=%u t=%.5f handed=%.3f ready=%.3f started=%.3f\n",
                             static_cast<long long>(info.refresh), info.atMs, info.frame, info.t, handedMs, timed.front().read.readyMs,
                             timed.front().read.startedMs);
            timed.pop_front();
            report();
        }
        void report()
        {
            const uint64_t done = stats.shown + stats.late + stats.wrongSize;
            if (done < 500u)
                return;
            const double frames = static_cast<double>(std::max<uint64_t>(stats.frames, 1u));
            const double arrived = static_cast<double>(std::max<uint64_t>(stats.arrived, 1u));
            const double shown = static_cast<double>(std::max<uint64_t>(stats.shown, 1u));
            std::fprintf(stderr, "[smooth:timed] %llu pictures shown, %llu too late for their instant, %llu void, %llu of another "
                         "size, %llu handed over after their instant; %llu frames: the list arrived %.2f ms after the frame's "
                         "instant (%.2f at most), its first picture was ready %.2f ms after it (%.2f at most); a picture was "
                         "ready %.2f ms before its instant (%.2f at least), handed over %.2f ms before it (%.2f at least); "
                         "the first picture's time after the list: built and queued %.2f ms (%.2f at most), then until its "
                         "read was started %.2f ms (%.2f), then until the read was finished %.2f ms (%.2f)\n",
                         static_cast<unsigned long long>(stats.shown), static_cast<unsigned long long>(stats.late),
                         static_cast<unsigned long long>(stats.isVoid), static_cast<unsigned long long>(stats.wrongSize),
                         static_cast<unsigned long long>(stats.handedLate), static_cast<unsigned long long>(stats.frames),
                         stats.listSum / frames, stats.listMax, stats.readySum / frames, stats.readyMax, stats.earlySum / arrived,
                         stats.earlyMin, stats.handedSum / shown, stats.handedMin, stats.buildSum / frames, stats.buildMax,
                         stats.deviceSum / frames, stats.deviceMax, stats.readSum / frames, stats.readMax);
            stats = TimedStats{};
        }
        uint64_t collected = 0u, inTime = 0u, late = 0u, saved = 0u, logged = 0u, notPaired = 0u;
        size_t longest = 0u;

        // Window thread, right after the window latched the field it shows.
        void collect(PS2Runtime *rt, uint64_t shownField)
        {
            if (readerOwnsReads)
                return;
            fresh.clear();
            rt->pictureGs().collectPictureReads(fresh);
            if (rt->pictureDeviceReady(1u))
                rt->pictureGs(1u).collectPictureReads(fresh); // v3.22 (M4): the second device's picture GS
            for (GSPictureRead &picture : fresh)
            {
                ++collected;
                if (picture.field > shownField)
                    ++inTime;
                else
                    ++late;
                pictures.push_back(std::move(picture));
            }
            longest = std::max(longest, pictures.size());
            if (collected >= logged + 250u)
            {
                logged = collected;
                std::fprintf(stderr, "[smooth:queue] %llu in-between pictures read out: %llu in time, %llu late; longest "
                             "queue %zu; %llu saved; window at field %llu\n",
                             static_cast<unsigned long long>(collected), static_cast<unsigned long long>(inTime),
                             static_cast<unsigned long long>(late), longest, static_cast<unsigned long long>(saved),
                             static_cast<unsigned long long>(shownField));
            }
        }

        // The pictures waiting for `field`, saved next to that field's frame dump. `pictureField` is the field of
        // the picture the window shows: when the GS is behind, the window still shows an earlier field's picture
        // under this field's number and the frame dump holds that one. The in-between pictures are then not
        // saved (they would be paired with another frame's picture), only counted.
        void dump(uint64_t field, uint64_t pictureField)
        {
            static const std::string s_dir = []
            {
                const char *d = std::getenv("PS2X_SMOOTH_DUMP");
                return std::string(d ? d : "");
            }();
            if (s_dir.empty())
                return;
            if (pictureField != field)
            {
                size_t waiting = 0u;
                for (const GSPictureRead &picture : pictures)
                    waiting += picture.field == field ? 1u : 0u;
                if (waiting != 0u)
                {
                    notPaired += waiting;
                    std::fprintf(stderr, "[smooth:dump] field %llu saved with the picture of field %llu (its own was "
                                 "not read out yet): %zu in-between pictures not saved, %llu so far\n",
                                 static_cast<unsigned long long>(field), static_cast<unsigned long long>(pictureField),
                                 waiting, static_cast<unsigned long long>(notPaired));
                }
                return;
            }
            for (const GSPictureRead &picture : pictures)
            {
                if (picture.field != field)
                    continue;
                const PresentationFrame &f = picture.frame;
                const size_t stride = f.strideBytes ? f.strideBytes : static_cast<size_t>(f.width) * 4u;
                if (stride * f.height > f.pixels.size())
                    continue;
                // The same limits as the window's own copy of a field's picture.
                const uint32_t width = std::min<uint32_t>(f.width, FB_WIDTH * 4u);
                const uint32_t height = std::min<uint32_t>(f.height, FB_HEIGHT * 4u);
                char name[96];
                std::snprintf(name, sizeof(name), "/inb_%06llu_%uof%u.png",
                              static_cast<unsigned long long>(gsPictureTagFrameField(picture.tag)),
                              gsPictureTagIndex(picture.tag), gsPictureTagCount(picture.tag));
                if (writePngOf(f.pixels.data(), stride, width, height, s_dir + name))
                    ++saved;
            }
        }

        // The window has shown `shownField`: its in-between pictures are over.
        void retire(uint64_t shownField)
        {
            while (!pictures.empty() && pictures.front().field <= shownField)
            {
                pictures.pop_front();
                ++notShown;
            }
        }

        // Issue 049 P2.5 (step 1): the next picture to show after the field `shownField` and before the one after it:
        // the first waiting picture of field shownField + 1 (they are read out in the order they are shown in).
        const GSPictureRead *next(uint64_t shownField) const
        {
            for (const GSPictureRead &picture : pictures)
            {
                if (picture.field == shownField + 1u)
                    return &picture;
            }
            return nullptr;
        }

        // `picture` (from next()) is done with: shown, or too late for its time.
        void done(const GSPictureRead *picture, bool wasShown, double lateMs)
        {
            for (auto at = pictures.begin(); at != pictures.end(); ++at)
            {
                if (&*at != picture)
                    continue;
                pictures.erase(at);
                break;
            }
            if (wasShown)
            {
                ++shown;
                lateSum += lateMs;
                lateMax = std::max(lateMax, lateMs);
            }
            else
            {
                ++tooLate;
            }
            if ((shown + tooLate) % 500u == 0u)
            {
                std::fprintf(stderr, "[smooth:show] %llu in-between pictures shown, %llu too late for their time, %llu never "
                             "taken; shown %.2f ms after their time on average, %.2f at most; field period %.2f ms\n",
                             static_cast<unsigned long long>(shown), static_cast<unsigned long long>(tooLate),
                             static_cast<unsigned long long>(notShown), shown ? lateSum / static_cast<double>(shown) : 0.0,
                             lateMax, periodMs);
                lateSum = lateMax = 0.0;
                shown = tooLate = notShown = 0u;
            }
        }
        uint64_t shown = 0u, tooLate = 0u, notShown = 0u;
        double lateSum = 0.0, lateMax = 0.0, periodMs = 20.0;
    };
    static InBetweenQueue s_inBetween;

    static void writeThreads(std::ostream &o, PS2Runtime *rt)
    {
        if (!rt)
            return;
        static const char *kStatus[] = {"Running", "Ready", "Waiting", "WaitingSuspended", "Suspended", "Dormant"};
        static const char *kWait[] = {"None", "Sleep", "Semaphore", "EventFlag", "VSync", "External", "Mpeg"};
        const EeKernelSnapshot snap = rt->eeScheduler().snapshot();
        o << "running=" << snap.runningThreadId << " eeCycle=" << snap.eeCycle << "\n";
        for (const EeThreadSnapshot &t : snap.threads)
        {
            o << std::hex << "thread " << std::dec << t.id
              << " status=" << kStatus[std::min<size_t>(static_cast<size_t>(t.status), 5u)]
              << " wait=" << kWait[std::min<size_t>(static_cast<size_t>(t.waitReason), 6u)]
              << " waitId=" << t.waitId << " prio=" << t.currentPriority << std::hex
              << " pc=0x" << t.pc << " ra=0x" << t.ra << " sp=0x" << t.sp
              << " entry=0x" << t.entry << std::dec << " wakeups=" << t.wakeupCount << "\n";
        }
        for (const EeSemaphoreSnapshot &sem : snap.semaphores)
            o << "sema " << sem.id << " count=" << sem.count << "/" << sem.maxCount << " waiters=" << sem.waiters << "\n";
        for (const EeEventFlagSnapshot &ef : snap.eventFlags)
            o << std::hex << "evf " << std::dec << ef.id << std::hex << " bits=0x" << ef.bits << std::dec << " waiters=" << ef.waiters << "\n";
        o.flush();
    }

    struct Harness
    {
        PS2Runtime *runtime = nullptr;
        std::vector<PressEvent> events;
        uint64_t dumpEvery = 0u;
        uint64_t dumpFrom = 0u;
        uint64_t dumpTo = std::numeric_limits<uint64_t>::max();
        uint64_t exitTick = 0u;
        uint64_t lastDumpBucket = std::numeric_limits<uint64_t>::max();
        std::string ctrlPath;
        std::vector<std::string> hostShots;
        std::chrono::steady_clock::time_point lastCtrlPoll{};
        bool stats = false;
        std::chrono::steady_clock::time_point statsStart{};
        uint64_t statsTick = 0u;
        uint64_t statsFlips = 0u;
        uint64_t statsLoads = 0u;
        uint64_t lastDispfb = 0u;

        void init()
        {
            dumpEvery = envU64("PS2X_DUMP_EVERY", 0u);
            dumpFrom = envU64("PS2X_DUMP_FROM", 0u);
            dumpTo = envU64("PS2X_DUMP_TO", std::numeric_limits<uint64_t>::max());
            exitTick = envU64("PS2X_EXIT_TICK", 0u);
            if (const char *c = std::getenv("PS2X_CTRL"))
                ctrlPath = c;
            if (const char *st = std::getenv("PS2X_STATS"))
                stats = *st && *st != '0';
            if (const char *in = std::getenv("PS2X_INPUT"))
            {
                std::stringstream ss(in);
                std::string item;
                while (std::getline(ss, item, ','))
                {
                    const size_t a = item.find(':');
                    const size_t b = item.find(':', a == std::string::npos ? a : a + 1);
                    if (a == std::string::npos)
                        continue;
                    PressEvent ev{};
                    ev.start = std::strtoull(item.substr(0, a).c_str(), nullptr, 0);
                    ev.mask = parseButtons(item.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1));
                    ev.duration = (b == std::string::npos) ? 6u : std::strtoull(item.substr(b + 1).c_str(), nullptr, 0);
                    events.push_back(ev);
                }
            }
            std::cerr << "[dev] harness: dumpEvery=" << dumpEvery << " exitTick=" << exitTick
                      << " events=" << events.size() << " ctrl=" << ctrlPath << std::endl;
        }

        void pollCtrl(uint64_t tick)
        {
            if (ctrlPath.empty())
                return;
            const auto now = std::chrono::steady_clock::now();
            if (now - lastCtrlPoll < std::chrono::milliseconds(100))
                return;
            lastCtrlPoll = now;
            std::ifstream f(ctrlPath);
            if (!f)
                return;
            std::vector<std::string> lines;
            std::string line;
            while (std::getline(f, line))
                lines.push_back(line);
            f.close();
            std::remove(ctrlPath.c_str());
            uint64_t at = tick;
            for (const std::string &l : lines)
            {
                std::stringstream ls(l);
                std::string cmd;
                ls >> cmd;
                if (cmd == "press")
                {
                    std::string btns;
                    uint64_t dur = 6u;
                    ls >> btns >> dur;
                    events.push_back(PressEvent{at, dur, parseButtons(btns)});
                    at += dur + 4u; // queue sequential presses with a release gap
                }
                else if (cmd == "shot")
                {
                    std::string path;
                    ls >> path;
                    writePng(path);
                }
                else if (cmd == "hostshot")
                {
                    std::string path;
                    std::getline(ls >> std::ws, path);
                    if (!path.empty()) hostShots.push_back(path);
                }
                else if (cmd == "threads")
                {
                    std::string path;
                    ls >> path;
                    std::ofstream o(path);
                    writeThreads(o, runtime);
                }
                else if (cmd == "tick")
                {
                    std::string path;
                    ls >> path;
                    std::ofstream o(path);
                    o << tick << std::endl;
                }
                else if (cmd == "quit")
                {
                    std::cerr << "[dev] quit at tick " << tick << std::endl;
                    ps2x::device::quiesceAll(std::chrono::milliseconds(2000));
                    ps2x::gs::shader_store::writeNow(); // issue 066: _Exit skips the renderer's end
                    ps2prof::flush(); // DW5XL-DEBUG issue 025: _Exit skips atexit
                    GSTrace::shutdown();
                    if (runtime) runtime->audioBackend().stopPcmStream();
                    std::cout.flush();
                    std::cerr.flush();
                    ps2x::stdio_pump::drain(); // issue 025: _Exit skips atexit; write out the queued log
                    std::_Exit(0);
                }
            }
        }

        // PS2X_STATS=1: once per wall-clock second, print guest VSync ticks
        // and display flips (DISPFB1/DISPFB2 changes, sampled per host frame).
        void stepStats(uint64_t tick)
        {
            if (!stats || !runtime)
                return;
            const uint64_t dispfb = runtime->memory().gs().dispfb1 ^ (runtime->memory().gs().dispfb2 << 1);
            if (dispfb != lastDispfb)
            {
                lastDispfb = dispfb;
                ++statsFlips;
            }
            const auto now = std::chrono::steady_clock::now();
            // A state load (issue 027) jumps the field number: the second it falls in played none of those fields.
            if (statsStart == std::chrono::steady_clock::time_point{} || runtime->stateLoadCount() != statsLoads)
            {
                statsStart = now;
                statsTick = tick;
                statsFlips = 0u;
                statsLoads = runtime->stateLoadCount();
                return;
            }
            const double secs = std::chrono::duration<double>(now - statsStart).count();
            if (secs < 1.0)
                return;
            static const auto s_statsEpoch = now;
            std::fprintf(stderr, "[stats] t=%.2f tick=%llu vsync/s=%.1f flips/s=%.1f\n",
                         std::chrono::duration<double>(now - s_statsEpoch).count(),
                         static_cast<unsigned long long>(tick),
                         static_cast<double>(tick - statsTick) / secs,
                         static_cast<double>(statsFlips) / secs);
            statsStart = now;
            statsTick = tick;
            statsFlips = 0u;
        }

        // DW5XL-DEBUG: PS2X_RAM_DUMP_TICKS="t1,t2" writes ram_<tick>.bin (32 MiB RDRAM) to the dump dir;
        // PS2X_RAM_WATCH="addr:len" logs every tick on which that RDRAM range changed, with its new bytes.
        std::vector<uint64_t> ramDumpTicks;
        uint32_t ramWatchAddr = 0u, ramWatchLen = 0u;
        std::vector<uint8_t> ramWatchLast;
        bool ramDebugInit = false;

        void stepRamDebug(uint64_t tick)
        {
            if (!runtime)
                return;
            if (!ramDebugInit)
            {
                ramDebugInit = true;
                if (const char *t = std::getenv("PS2X_RAM_DUMP_TICKS"))
                {
                    std::stringstream ss(t);
                    std::string item;
                    while (std::getline(ss, item, ','))
                        ramDumpTicks.push_back(std::strtoull(item.c_str(), nullptr, 0));
                }
                if (const char *w = std::getenv("PS2X_RAM_WATCH"))
                {
                    char *end = nullptr;
                    ramWatchAddr = static_cast<uint32_t>(std::strtoul(w, &end, 0)) & PS2_RAM_MASK;
                    ramWatchLen = (end && *end == ':') ? static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 0)) : 16u;
                    ramWatchLen = std::min<uint32_t>(ramWatchLen, PS2_RAM_SIZE - ramWatchAddr);
                }
            }
            const uint8_t *ram = runtime->memory().getRDRAM();
            for (uint64_t &t : ramDumpTicks)
            {
                if (t != 0u && tick >= t)
                {
                    char name[64];
                    std::snprintf(name, sizeof(name), "/ram_%06llu.bin", static_cast<unsigned long long>(tick));
                    if (FILE *f = std::fopen((dumpDir() + name).c_str(), "wb"))
                    {
                        std::fwrite(ram, 1, PS2_RAM_SIZE, f);
                        std::fclose(f);
                    }
                    t = 0u;
                }
            }
            if (ramWatchLen != 0u)
            {
                const uint8_t *cur = ram + ramWatchAddr;
                if (ramWatchLast.size() != ramWatchLen || std::memcmp(ramWatchLast.data(), cur, ramWatchLen) != 0)
                {
                    ramWatchLast.assign(cur, cur + ramWatchLen);
                    std::fprintf(stderr, "[ramwatch] tick=%llu addr=%08x:", static_cast<unsigned long long>(tick), ramWatchAddr);
                    for (uint32_t i = 0; i + 4u <= ramWatchLen; i += 4u)
                    {
                        uint32_t v;
                        std::memcpy(&v, cur + i, 4u);
                        std::fprintf(stderr, "%s%08x", (i % 16u) == 0u ? " | " : " ", v);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
        }

        // Issue 049: a frame dump holds the picture this window frame shows, named by the field it shows; called right
        // after the window latched it (with field pacing exactly the field the scheduler announced). Before, the dump
        // was written before the latch and named by the scheduler's current field, so it could hold the previous window
        // frame's picture under a later field: which picture a field's dump held depended on a race with the game's
        // flips. A field the window does not show is not saved.
        // Returns true when it saved the field.
        bool dumpPresented(uint64_t field)
        {
            if (dumpEvery == 0u || field < dumpFrom || field > dumpTo)
                return false;
            const uint64_t bucket = field / dumpEvery;
            if (bucket == lastDumpBucket)
                return false;
            lastDumpBucket = bucket;
            char name[64];
            std::snprintf(name, sizeof(name), "/frame_%06llu.png", static_cast<unsigned long long>(field));
            writePng(dumpDir() + name);
            return true;
        }

        void step(uint64_t tick)
        {
            GSTrace::onTick(tick);
            stepRamDebug(tick);
            pollCtrl(tick);
            stepStats(tick);
            uint32_t mask = 0u;
            for (const PressEvent &ev : events)
                if (tick >= ev.start && tick < ev.start + ev.duration)
                    mask |= ev.mask;
            g_padPressedMask.store(mask, std::memory_order_relaxed);

            if (exitTick != 0u && tick >= exitTick)
            {
                writePng(dumpDir() + "/final.png");
                if (const char *t = std::getenv("PS2X_THREADS_AT_EXIT"); t && *t && *t != '0')
                    writeThreads(std::cerr, runtime);
                // Issue 023 amendment 8M: the exit field that was asked for; the window loop can first see a later one
                // when its frame was late (then named too).
                if (tick == exitTick)
                    std::cerr << "[dev] exit tick " << exitTick << " reached" << std::endl;
                else
                    std::cerr << "[dev] exit tick " << exitTick << " reached (window at " << tick << ")" << std::endl;
                ps2x::device::quiesceAll(std::chrono::milliseconds(2000));
                ps2x::gs::shader_store::writeNow(); // issue 066: _Exit skips the renderer's end
                ps2prof::flush(); // DW5XL-DEBUG issue 025: _Exit skips atexit
                GSTrace::shutdown();
                if (runtime) runtime->audioBackend().stopPcmStream();
                std::cout.flush();
                std::cerr.flush();
                ps2x::stdio_pump::drain(); // issue 025: _Exit skips atexit; write out the queued log
                std::_Exit(0);
            }
        }
    };
}

namespace
{
// The settings file: dw5xl.ini in the working directory. DW5XL-DEBUG: PS2X_SETTINGS_FILE=<path> uses another file
// (test runs, so they never change the player's settings).
static const char *iniPath()
{
    static const std::string path = [] { const char *v = std::getenv("PS2X_SETTINGS_FILE"); return std::string(v && *v ? v : "dw5xl.ini"); }();
    return path.c_str();
}

// The value of `wantedKey` in the settings file, trimmed; false if the file or the key is missing.
static bool loadIniString(const char *wantedKey, std::string &out)
{
    std::ifstream file(iniPath());
    if (!file.is_open())
        return false;
    std::string line;
    while (std::getline(file, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        size_t commentPos = line.find_first_of(";#");
        if (commentPos != std::string::npos)
            line.erase(commentPos);

        size_t eqPos = line.find('=');
        if (eqPos == std::string::npos)
            continue;

        std::string key = line.substr(0, eqPos);
        std::string val = line.substr(eqPos + 1);

        auto trim = [](std::string &s) {
            size_t first = s.find_first_not_of(" \t");
            if (first == std::string::npos) { s.clear(); return; }
            size_t last = s.find_last_not_of(" \t");
            s = s.substr(first, (last - first + 1));
        };
        trim(key);
        trim(val);

        if (key == wantedKey)
        {
            out = val;
            return true;
        }
    }
    return false;
}

// Unknown or missing values return fallback. Older SSAA-based scale values are
// treated as native output (anti-aliasing is configured separately).
static uint32_t loadIniValue(const char *wantedKey, std::initializer_list<uint32_t> allowed, uint32_t fallback)
{
    std::string val;
    if (!loadIniString(wantedKey, val))
        return fallback;
    try {
        const int value = std::stoi(val);
        for (uint32_t a : allowed)
            if (value >= 0 && static_cast<uint32_t>(value) == a)
                return a;
        return fallback;
    } catch (...) {
        return fallback;
    }
}

static uint32_t loadResolutionScaleFromIni() { return loadIniValue("resolution_scale", {1u, 2u, 4u}, 1u); }
static uint32_t loadAASamplesFromIni() { return loadIniValue("aa_samples", {1u, 2u, 4u, 8u, 16u}, 0u); }

static void saveIniText(const std::string &wantedKey, const std::string &value)
{
    std::vector<std::string> lines;
    bool found = false;
    {
        std::ifstream file(iniPath());
        if (file.is_open())
        {
            std::string line;
            while (std::getline(file, line))
            {
                std::string rawLine = line;
                if (!rawLine.empty() && rawLine.back() == '\r')
                    rawLine.pop_back();

                std::string trimmed = rawLine;
                std::string comment;
                size_t commentPos = trimmed.find_first_of(";#");
                if (commentPos != std::string::npos)
                {
                    comment = trimmed.substr(commentPos);
                    trimmed.erase(commentPos);
                }

                size_t eqPos = trimmed.find('=');
                if (eqPos != std::string::npos)
                {
                    std::string key = trimmed.substr(0, eqPos);
                    size_t first = key.find_first_not_of(" \t");
                    if (first != std::string::npos)
                    {
                        size_t last = key.find_last_not_of(" \t");
                        key = key.substr(first, (last - first + 1));
                    }
                    else
                    {
                        key.clear();
                    }

                    if (key == wantedKey)
                    {
                        std::string newLine = wantedKey + "=" + value;
                        if (!comment.empty())
                            newLine += " " + comment;
                        lines.push_back(newLine);
                        found = true;
                        continue;
                    }
                }
                lines.push_back(rawLine);
            }
        }
    }

    if (!found)
    {
        lines.push_back(wantedKey + "=" + value);
    }

    std::ofstream out(iniPath());
    if (out.is_open())
    {
        for (const auto &l : lines)
        {
            out << l << "\n";
        }
    }
}

static void saveIniValue(const std::string &wantedKey, uint32_t value) { saveIniText(wantedKey, std::to_string(value)); }

// The player's F3 anti-aliasing choice (kept when F4 changes the output scale).
static uint32_t s_aaChoice = 1u;

// Environment variables override the saved F4 settings for test runs.
static void applySavedOutputSettings(GS &gs)
{
    const char *scaleEnv = std::getenv("PS2X_GS_SCALE");
    if (!scaleEnv || !*scaleEnv)
    {
        const uint32_t iniScale = loadResolutionScaleFromIni();
        if (iniScale != gs.getResolutionScale())
            gs.setResolutionScale(iniScale);
    }
    const char *aaEnv = std::getenv("PS2X_GS_SSAA");
    if (!aaEnv || !*aaEnv)
    {
        if (const uint32_t iniSamples = loadAASamplesFromIni())
        {
            // Issue 068: a choice counts as far as this graphics card can draw it at any render scale (a file of
            // before may hold 8 or 16, which never drew another picture than 4).
            namespace aa = ps2x::gs::aa;
            s_aaChoice = aa::counted(iniSamples, aa::most(aa::samplesNeeded(1u), gs.getAASampleLimit()));
            gs.setAASamples(s_aaChoice);
        }
    }
    // Always state the effective output so test logs show which scale a run used.
    std::fprintf(stderr, "[output] scale=%ux aa=%ux (source: scale %s, aa %s)\n", gs.getResolutionScale(), gs.getAASamples(),
                 (scaleEnv && *scaleEnv) ? "PS2X_GS_SCALE" : "dw5xl.ini", (aaEnv && *aaEnv) ? "PS2X_GS_SSAA" : "dw5xl.ini");
}

// Issue 023 step 3S: vsync and window mode are player settings, `vsync=on|off` (off by default for now) and
// `display=window|fullscreen` in dw5xl.ini; PS2X_VSYNC=on|off (or 1|0) overrides vsync. `source` names where the
// value came from (for the log).
static bool parseOnOff(const std::string &v, bool &on)
{
    if (v == "on" || v == "1" || v == "true") { on = true; return true; }
    if (v == "off" || v == "0" || v == "false") { on = false; return true; }
    return false;
}
static bool loadVsyncSetting(const char *&source)
{
    bool on = false;
    if (const char *env = std::getenv("PS2X_VSYNC"); env && parseOnOff(env, on)) { source = "PS2X_VSYNC"; return on; }
    std::string v;
    if (loadIniString("vsync", v) && parseOnOff(v, on)) { source = "dw5xl.ini"; return on; }
    source = "default";
    return false;
}
// Issue 023 3S: the F2 frame rate overlay is a player setting too, `show_fps=on|off` (off by default); PS2X_FPS=1
// turns it on for a run.
static bool loadShowFpsSetting()
{
    if (const char *env = std::getenv("PS2X_FPS"); env && *env && *env != '0') return true;
    std::string v;
    bool on = false;
    return loadIniString("show_fps", v) && parseOnOff(v, on) && on;
}
static bool loadFullscreenSetting()
{
    std::string v;
    return loadIniString("display", v) && v == "fullscreen";
}
} // namespace

namespace ps2x::settings
{
    bool loadText(const char *key, std::string &value) { return loadIniString(key, value); }
    void saveText(const std::string &key, const std::string &value) { saveIniText(key, value); }
    void saveNumber(const std::string &key, uint32_t value) { saveIniValue(key, value); }
    void setAntiAliasing(GS &gs, uint32_t samples)
    {
        s_aaChoice = samples;
        gs.setAASamples(samples);
        saveIniValue("aa_samples", samples);
    }
    void setResolutionScale(GS &gs, uint32_t scale)
    {
        gs.setResolutionScale(scale);
        saveIniValue("resolution_scale", gs.getResolutionScale());
    }
}



// The field the window frame being drawn shows and whether it carries a new picture (set by the window's loop;
// frame dumps and the picture trace name the field by it).
static uint64_t s_windowFrameField = 0;
static bool s_windowFrameNewPicture = false;

namespace
{
    std::vector<const RecompiledCodeImage *> &staticCodeImages()
    {
        static std::vector<const RecompiledCodeImage *> images;
        return images;
    }
}

RecompiledCodeImageRegistration::RecompiledCodeImageRegistration(const RecompiledCodeImage &image)
{
    staticCodeImages().push_back(&image);
}

PS2Runtime::PS2Runtime()
{
    for (const auto *image : staticCodeImages())
        if (!registerCompiledCodeImage(*image))
            throw std::runtime_error("Invalid generated copied-code metadata");
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        // Join the device worker before the GS/VU1/arbiter members it drives go away.
        ps2x::device::detach(m_memory);
        // Issue 049 v3.7: the pictures' devices (v3.22: one or two) and what the GS side still holds of their packets.
        m_pictureDevices.clear();
        // v3.22 (M4): their readers, before the picture GS memories they read into.
        for (std::unique_ptr<GifArbiter> &reader : m_pictureReaders)
        {
            if (!reader)
                continue;
            reader->dropSideBefore(~0ull);
            reader->setWorkerEnabled(false);
        }
        m_gifArbiter.dropSideBefore(~0ull);
        // Then the GS worker. m_gs is declared after m_gifArbiter, so it and its renderer are destroyed first, and
        // the arbiter's own destructor would join the worker only after that, with GS work still running through
        // them (a crash at exit on a busy PC; CTest gs_worker_teardown).
        m_gifArbiter.setWorkerEnabled(false);
        m_iopSubsystem.reset();
        m_iopHost.reset();
        m_audioBackend.stopPcmStream();
        m_audioBackend.stopAll();
#if defined(PLATFORM_VITA)
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

void PS2Runtime::setPictureReadSubmitted(std::function<void()> submitted)
{
    std::lock_guard<std::mutex> lock(m_pictureReadSubmittedMutex);
    m_pictureReadSubmitted = submitted;
    m_gs.setPictureReadSubmitted(submitted);
    if (m_pictureGs)
        m_pictureGs->setPictureReadSubmitted(submitted);
    if (m_pictureGs2)
        m_pictureGs2->setPictureReadSubmitted(submitted);
}

GifArbiter::SideTotals PS2Runtime::pictureSideTotals()
{
    // One device: the game's GS thread's side stream (v3.23). Two: their readers' (v3.22, M4); the other is empty.
    GifArbiter::SideTotals all = m_gifArbiter.sideTotals();
    for (const std::unique_ptr<GifArbiter> &reader : m_pictureReaders)
    {
        if (!reader)
            continue;
        const GifArbiter::SideTotals one = reader->sideTotals();
        all.packets += one.packets;
        all.bytes += one.bytes;
        all.ns += one.ns;
        all.gaveWay += one.gaveWay;
    }
    return all;
}

ps2x::PictureDevice &PS2Runtime::pictureDevice()
{
    return pictureDevice(0u);
}

// Amendment v3.25 (M3): the picture memories on the pictures' own device object of the renderer. DW5XL-DEBUG
// PS2X_SMOOTH_OWN_RENDERER=0: on the game's device object, as before (for comparing).
bool PS2Runtime::ownPicturesRenderer()
{
    static const bool on = [] {
        const char *v = std::getenv("PS2X_SMOOTH_OWN_RENDERER");
        return !(v && *v == '0');
    }();
    return on;
}

bool PS2Runtime::picturesByFrameMemory()
{
    return ownPicturesRenderer() || pictureDeviceCount() == 1u;
}

size_t PS2Runtime::pictureDeviceCount()
{
    pictureDevice(0u);
    return m_pictureDevices.size();
}

ps2x::PictureDevice &PS2Runtime::pictureDevice(size_t index)
{
    std::lock_guard<std::mutex> made(m_pictureDevicesMutex);
    if (m_pictureDevices.empty())
    {
        const char *setting = std::getenv("PS2X_SMOOTH_DEVICES"); // DW5XL-DEBUG (v3.22): 1 or 2 for tests
        const unsigned processors = std::thread::hardware_concurrency();
        const unsigned count = ps2x::PictureDevice::devicesFor(processors, setting);
        // Amendment v3.23 (M2): one device (the default) is read by the game's GS thread as its side stream, the
        // game's packets first (v3.7 to v3.21's path; within it the pictures are read whole, in the order they were
        // handed over, M3). Two devices are v3.22's parked path (DW5XL-DEBUG PS2X_SMOOTH_DEVICES=2).
        // Amendment v3.22 (M4), two devices: each device's packets are read on a thread of their own (a side stream
        // with no main stream) into that device's picture GS (syncPictureGs makes them); the game's GS thread reads
        // only the game's packets.
        // Amendment v3.25 (M3): with the picture memories on the pictures' own device object (the default; DW5XL-DEBUG
        // PS2X_SMOOTH_OWN_RENDERER=0: on the game's, as before) each memory has a reading thread of its own, and the
        // game's GS thread reads only the game's packets. One device's packets go to the reader of their frame's memory.
        // Amendment v3.25 (M4): so do both devices' (the second maker): a frame's pictures, of either, are read on its
        // memory one after the other in the order they were started (announced). With PS2X_SMOOTH_OWN_RENDERER=0 two
        // devices are v3.22's parked path, each with a memory and a reader of its own.
        const bool byMemory = ownPicturesRenderer();
        const bool ownReaders = count >= 2u || byMemory;
        const unsigned readers = byMemory ? 2u : count >= 2u ? count : 0u;
        if (!ownReaders)
        {
            // Amendment v3.9: before a picture's first packet is read on the GS thread: is there a place for its
            // read? If the three reads before it are unfinished on the graphics card, the picture is cut off there.
            // v3.25 (M2): the place is asked of the memory of the picture's frame.
            m_gifArbiter.setSideStartFn([this]
            {
                GS *picture = pictureGsForFrame(m_gifArbiter.currentSideGroup());
                return !picture || picture->pictureReadHasPlace();
            });
            // M3: a picture that ends part way through leaves the picture GS's GIF input reset before the next
            // (v3.25: both memories; only the one it was read into had input open).
            m_gifArbiter.setSideCutFn([this]
            {
                if (GS *picture = m_pictureGsPtr.load(std::memory_order_acquire))
                    picture->resetGifInput();
                if (GS *second = m_pictureGs2Ptr.load(std::memory_order_acquire))
                    second->resetGifInput();
            });
        }
        for (unsigned i = 0; ownReaders && i < readers; ++i)
        {
            std::atomic<GS *> *memory = i == 0u ? &m_pictureGsPtr : &m_pictureGs2Ptr;
            auto reader = std::make_unique<GifArbiter>();
            reader->setProcessPacketFn([](const uint8_t *, uint32_t) {}); // no main stream: a worker needs one
            // Without a picture GS (the renderer has no second memory) the packets are dropped.
            reader->setSideProcessFn([memory](GifPathId, const uint8_t *data, uint32_t size)
            {
                if (GS *picture = memory->load(std::memory_order_acquire))
                    picture->processGIFPacket(data, size);
            });
            // Amendment v3.9: before a picture's first packet is read: is there a place for its read? If the three
            // reads before it are unfinished on the graphics card, the picture is cut off there.
            reader->setSideStartFn([memory]
            {
                GS *picture = memory->load(std::memory_order_acquire);
                return !picture || picture->pictureReadHasPlace();
            });
            // M3: a picture that ends part way through leaves its picture GS's GIF input reset before the next.
            reader->setSideCutFn([memory]
            {
                if (GS *picture = memory->load(std::memory_order_acquire))
                    picture->resetGifInput();
            });
            reader->setWorkerEnabled(GifArbiter::workerRequestedByEnv());
            m_pictureReaders[i] = std::move(reader);
        }
        for (unsigned i = 0; i < count; ++i)
        {
            GifArbiter *reader = ownReaders ? m_pictureReaders[i].get() : &m_gifArbiter;
            ps2x::PictureDevice::Hooks hooks;
            hooks.gif = [reader](std::shared_ptr<GifArbiter::SideBatch> batch) { return reader->submitSide(std::move(batch)); };
            hooks.announce = [reader](uint64_t unit, uint64_t frame) { reader->announceSide(unit, frame); };
            hooks.end = [reader](uint64_t unit) { reader->endSide(unit); };
            if (byMemory)
            {
                // v3.25 (M3): to the reader of the frame's memory (noted at the frame's end, before any of its
                // pictures is handed over); a unit's end to the reader it was announced to.
                struct Units
                {
                    std::mutex mutex;
                    std::map<uint64_t, unsigned> of;
                };
                auto units = std::make_shared<Units>();
                hooks.gif = [this](std::shared_ptr<GifArbiter::SideBatch> batch)
                {
                    const unsigned m = pictureMemoryOfFrame(batch->group);
                    return m_pictureReaders[m]->submitSide(std::move(batch));
                };
                hooks.announce = [this, units](uint64_t unit, uint64_t frame)
                {
                    const unsigned m = pictureMemoryOfFrame(frame);
                    {
                        std::lock_guard<std::mutex> lock(units->mutex);
                        units->of[unit] = m;
                        while (units->of.size() > 64u) // drawn units end by their last batch, not here
                            units->of.erase(units->of.begin());
                    }
                    m_pictureReaders[m]->announceSide(unit, frame);
                };
                hooks.end = [this, units](uint64_t unit)
                {
                    unsigned m = 0u;
                    {
                        std::lock_guard<std::mutex> lock(units->mutex);
                        auto it = units->of.find(unit);
                        if (it == units->of.end())
                            return;
                        m = it->second;
                        units->of.erase(it);
                    }
                    m_pictureReaders[m]->endSide(unit);
                };
            }
            // A frame's opening (in the game's GS order, on its GS thread) drops what every reader holds of earlier
            // frames (each waits for its reader between two packets) and, after the page copy, allows the frame.
            hooks.dropBefore = [this, ownReaders](uint64_t frame)
            {
                if (!ownReaders)
                {
                    const bool one = m_gifArbiter.dropSideBefore(frame);
                    // A picture that was cut off may have left a GIF tag unfinished on a picture GS (v3.25: either).
                    if (one)
                    {
                        if (GS *picture = m_pictureGsPtr.load(std::memory_order_acquire))
                            picture->resetGifInput();
                        if (GS *second = m_pictureGs2Ptr.load(std::memory_order_acquire))
                            second->resetGifInput();
                    }
                    return one;
                }
                bool cut = false;
                for (size_t r = 0; r < 2u; ++r)
                {
                    if (!m_pictureReaders[r])
                        continue;
                    const bool one = m_pictureReaders[r]->dropSideBefore(frame);
                    // A picture that was cut off may have left a GIF tag unfinished on its picture GS.
                    GS *picture = (r == 0u ? m_pictureGsPtr : m_pictureGs2Ptr).load(std::memory_order_acquire);
                    if (one && picture)
                        picture->resetGifInput();
                    cut = cut || one;
                }
                return cut;
            };
            hooks.allow = [this, ownReaders](uint64_t frame)
            {
                if (!ownReaders)
                {
                    m_gifArbiter.allowSide(frame);
                    return;
                }
                for (const std::unique_ptr<GifArbiter> &r : m_pictureReaders)
                    if (r)
                        r->allowSide(frame);
            };
            m_pictureDevices.push_back(std::make_unique<ps2x::PictureDevice>(m_gs, std::move(hooks), i));
        }
        std::fprintf(stderr, "[smooth] pictures' devices: %u, %s (logical processors %u%s%s)\n", count,
                     byMemory ? "a reading thread for each picture GS, on the pictures' own device object (v3.25)"
                     : ownReaders ? "each with a picture GS and a reading thread" : "read by the game's GS thread",
                     processors, setting && *setting ? ", PS2X_SMOOTH_DEVICES=" : "",
                     setting && *setting ? setting : "");
    }
    return *m_pictureDevices[index < m_pictureDevices.size() ? index : 0u];
}

bool PS2Runtime::syncPictureGs(bool everything, uint32_t *pages, uint32_t *differ)
{
    if (!m_pictureGs)
    {
        const auto t0 = std::chrono::steady_clock::now();
        m_pictureVram.assign(PS2_GS_VRAM_SIZE, 0u);
        // The privileged registers are the game's (read only: a picture is read with the game's display settings).
        std::unique_ptr<GS> picture = GS::makePictureMemory(m_gs, m_pictureVram.data(),
                                                            static_cast<uint32_t>(m_pictureVram.size()), &m_memory.gs(),
                                                            ownPicturesRenderer());
        if (!picture)
            return false;
        // Amendment v3.25.1, step 3: how long the making took (the pictures' device object included, the first time).
        std::fprintf(stderr, "[smooth] a picture memory made in %.1f ms (the first)\n",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        std::lock_guard<std::mutex> lock(m_pictureReadSubmittedMutex);
        picture->setPictureReadSubmitted(m_pictureReadSubmitted);
        m_pictureGs = std::move(picture);
        m_pictureGsPtr.store(m_pictureGs.get(), std::memory_order_release);
        everything = true;
    }
    // Amendment v3.22 (M4): the second device's picture GS, made with the first. It hands its pictures to the
    // first's hand-over, so the window takes the pictures of both from one place (and puts them in order by their
    // instants, as it does). Without that it is not made, and the second device's pictures are dropped.
    // Amendment v3.25 (M4): only on v3.22's parked path. Where the frame's memory decides (picturesByFrameMemory), a
    // fixed choice of FRAME RATE draws every picture on the first memory, as with one device (v3.24's rules), and the
    // second memory gets every page when UNLOCKED takes it up again (a change of keep).
    const bool parked = !picturesByFrameMemory();
    if (parked && !m_pictureGs2 && !m_pictureGs2Tried && pictureDeviceCount() > 1u)
    {
        makePictureGs2();
        everything = true;
    }
    // The game's pages written since the last copy, taken once, go to every picture GS with the pages it wrote itself.
    const std::bitset<512> gameWritten = m_gs.takeWrittenPages();
    std::bitset<512> changed = gameWritten | m_pictureGs->takeWrittenPages();
    if (everything)
        changed.set();
    if (pages)
        *pages = static_cast<uint32_t>(changed.count());
    if (!m_pictureGs->copyPagesFrom(m_gs, changed))
        return false;
    if (m_pictureGs2 && parked)
    {
        std::bitset<512> second = gameWritten | m_pictureGs2->takeWrittenPages();
        if (everything)
            second.set();
        if (!m_pictureGs2->copyPagesFrom(m_gs, second))
            return false;
    }
    if (differ)
    {
        std::vector<uint8_t> game, picture;
        m_gs.snapshotVram(game);
        m_pictureGs->snapshotVram(picture);
        uint32_t count = 0;
        if (game.size() == picture.size() && !game.empty())
        {
            for (size_t page = 0; page * 8192u < game.size(); ++page)
                count += std::memcmp(&game[page * 8192u], &picture[page * 8192u], 8192u) != 0 ? 1u : 0u;
        }
        else
        {
            count = 512u;
        }
        *differ = count;
    }
    return true;
}

// Amendment v3.22 (M4), v3.25 (M2): the second picture GS. Tried once: making a memory waits for the graphics device
// to be idle.
bool PS2Runtime::makePictureGs2()
{
    if (m_pictureGs2)
        return true;
    if (m_pictureGs2Tried || !m_pictureGs)
        return false;
    m_pictureGs2Tried = true;
    const auto t0 = std::chrono::steady_clock::now();
    m_pictureVram2.assign(PS2_GS_VRAM_SIZE, 0u);
    std::unique_ptr<GS> picture = GS::makePictureMemory(m_gs, m_pictureVram2.data(),
                                                        static_cast<uint32_t>(m_pictureVram2.size()), &m_memory.gs(),
                                                        ownPicturesRenderer());
    if (picture && picture->sharePictureHandoverWith(*m_pictureGs))
    {
        std::lock_guard<std::mutex> lock(m_pictureReadSubmittedMutex);
        picture->setPictureReadSubmitted(m_pictureReadSubmitted);
        m_pictureGs2 = std::move(picture);
        m_pictureGs2Ptr.store(m_pictureGs2.get(), std::memory_order_release);
        std::fprintf(stderr, "[smooth] a second picture GS (v3.25: the memories by turns; v3.22: the second device's)\n");
        // Amendment v3.25.1, step 3: how long the making took.
        std::fprintf(stderr, "[smooth] a picture memory made in %.1f ms (the second)\n",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }
    std::fprintf(stderr, "[smooth] no second picture GS: the pictures meant for it are dropped\n");
    return false;
}

// Amendment v3.25.1: the second picture memory made at a frame start (GS side), the first before it if need be.
bool PS2Runtime::makeSecondPictureMemory()
{
    if (!m_pictureGs && !syncPictureGs(true))
        return false;
    return makePictureGs2();
}

bool PS2Runtime::syncPictureGsFor(uint64_t frame, unsigned memory, const PictureGsChoose &choose, uint32_t *pages,
                                  uint32_t *differ)
{
    // The first picture GS is made as syncPictureGs makes it (with every page).
    bool first = false;
    if (!m_pictureGs)
    {
        if (!syncPictureGs(true))
            return false;
        first = true;
    }
    GS *target = m_pictureGs.get();
    if (memory != 0u)
    {
        if (!makePictureGs2())
            return false;
        target = m_pictureGs2.get();
    }
    const size_t slot = static_cast<size_t>(frame & 7u);
    m_frameMemory[slot].store(memory, std::memory_order_relaxed);
    m_frameMemoryFrame[slot].store(frame + 1u, std::memory_order_release);
    const PictureGsPages game = m_gs.takeWrittenPages();
    const PictureGsPages own = target->takeWrittenPages();
    PictureGsPages changed = choose(game, own);
    if (first && memory == 0u)
        changed.reset(); // syncPictureGs(true) has just copied every page into it
    if (pages)
        *pages = static_cast<uint32_t>(changed.count());
    if (changed.any() && !target->copyPagesFrom(m_gs, changed))
        return false;
    if (differ)
    {
        std::vector<uint8_t> a, b;
        m_gs.snapshotVram(a);
        target->snapshotVram(b);
        uint32_t count = 0;
        if (a.size() == b.size() && !a.empty())
        {
            for (size_t page = 0; page * 8192u < a.size(); ++page)
                count += std::memcmp(&a[page * 8192u], &b[page * 8192u], 8192u) != 0 ? 1u : 0u;
        }
        else
        {
            count = 512u;
        }
        *differ = count;
    }
    return true;
}

void PS2Runtime::notePictureFrameMemory(uint64_t frame, unsigned memory)
{
    const size_t slot = static_cast<size_t>(frame & 7u);
    m_frameMemory[slot].store(memory, std::memory_order_relaxed);
    m_frameMemoryFrame[slot].store(frame + 1u, std::memory_order_release);
}

unsigned PS2Runtime::pictureMemoryOfFrame(uint64_t frame) const
{
    const size_t slot = static_cast<size_t>(frame & 7u);
    if (m_frameMemoryFrame[slot].load(std::memory_order_acquire) == frame + 1u)
        return m_frameMemory[slot].load(std::memory_order_relaxed);
    return 0u;
}

GS *PS2Runtime::pictureGsForFrame(uint64_t frame, size_t device)
{
    const size_t slot = static_cast<size_t>(frame & 7u);
    if (m_frameMemoryFrame[slot].load(std::memory_order_acquire) == frame + 1u)
        return m_frameMemory[slot].load(std::memory_order_relaxed) != 0u ? m_pictureGs2Ptr.load(std::memory_order_acquire)
                                                                          : m_pictureGsPtr.load(std::memory_order_acquire);
    if (device == 1u)
        if (GS *second = m_pictureGs2Ptr.load(std::memory_order_acquire))
            return second;
    return m_pictureGsPtr.load(std::memory_order_acquire);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

bool PS2Runtime::hasEmulatedIopRpcServer(uint32_t sid) const noexcept
{
    return m_iopSubsystem->hasEmulatedRpcServer(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

uint64_t PS2Runtime::startIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->startRpc(request);
}

bool PS2Runtime::iopBusy() const noexcept
{
    return m_iopSubsystem->busy();
}

bool PS2Runtime::iopRpcInFlight() const noexcept
{
    return m_iopSubsystem->rpcInFlight();
}

void PS2Runtime::syncIopToHostClock() noexcept
{
    m_iopSubsystem->runToHostClock();
}

void PS2Runtime::onIopRpcCompleted(uint64_t token)
{
    // Called on the executor while the IOP runs (EE cycle accounting); the EE side finishes the call at its next
    // event service, outside guest code.
    if (m_eeScheduler)
        m_eeScheduler->postEvent(EeEvent{EeEventType::IopRpcComplete, 0u, token});
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

// Issue 027 v4: the states folder, and a picture of the game saved with each state asked from the window.
std::filesystem::path PS2Runtime::stateDirectory()
{
    const char *dir = std::getenv("PS2X_STATE_DIR");
    return dir && *dir ? std::filesystem::path(dir) : getIoPaths().elfDirectory / "states";
}

void PS2Runtime::requestStateWithPicture(bool save, const std::string &path, const std::string &backup)
{
    const std::string &target = save ? path : backup;
    if (!target.empty())
        ps2x_dev::fetchShownPicture(); // issue 049: the renderer's own window reads the shown picture from the card
    const uint32_t w = ps2x_dev::s_lastFrameW, h = ps2x_dev::s_lastFrameH;
    if (!target.empty() && w != 0u && h != 0u && !ps2x_dev::s_lastFrame.empty())
    {
        // the last game picture (no overlays), each output pixel the average of the pixels it covers
        constexpr uint32_t kW = 256u, kH = 224u;
        const size_t stride = ps2x_dev::s_lastFrame.size() / std::max<size_t>(1u, ps2x_dev::s_lastFrameRows);
        std::vector<uint8_t> px(size_t(kW) * kH * 4u);
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x)
            {
                const uint32_t x0 = x * w / kW, x1 = std::max(x0 + 1u, (x + 1u) * w / kW);
                const uint32_t y0 = y * h / kH, y1 = std::max(y0 + 1u, (y + 1u) * h / kH);
                uint32_t sum[3] = {}, n = 0;
                for (uint32_t sy = y0; sy < y1; ++sy)
                    for (uint32_t sx = x0; sx < x1; ++sx, ++n)
                        for (int c = 0; c < 3; ++c)
                            sum[c] += ps2x_dev::s_lastFrame[size_t(sy) * stride + size_t(sx) * 4u + size_t(c)];
                for (int c = 0; c < 3; ++c)
                    px[(size_t(y) * kW + x) * 4u + size_t(c)] = uint8_t(sum[c] / std::max(n, 1u));
                px[(size_t(y) * kW + x) * 4u + 3u] = 255u;
            }
        std::erase_if(m_statePictures, [&](const auto &p) { return p.first == target; });
        m_statePictures.emplace_back(target, std::move(px));
    }
    eeScheduler().requestState(save ? EeScheduler::StateRequestKind::Save : EeScheduler::StateRequestKind::Load, path, backup);
}

void PS2Runtime::writeSavedStatePictures()
{
    std::vector<std::string> saved;
    {
        std::lock_guard lock(m_savedStatesMutex);
        saved.swap(m_savedStates);
    }
    for (const std::string &path : saved)
    {
        const std::filesystem::path png = std::filesystem::path(path).replace_extension(".png");
        const auto it = std::find_if(m_statePictures.begin(), m_statePictures.end(), [&](const auto &p) { return p.first == path; });
        if (it == m_statePictures.end())
        {
            std::error_code ec;   // saved without a picture (a test switch): no older picture next to it
            std::filesystem::remove(png, ec);
            continue;
        }
        Image img{it->second.data(), 256, 224, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        if (!ExportImage(img, png.string().c_str()))
            std::fprintf(stderr, "[state] could not write the picture %s\n", png.string().c_str());
        m_statePictures.erase(it);
    }
}

void PS2Runtime::setHostPaused(bool paused)
{
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    {
        std::lock_guard<std::mutex> lock(m_hostPauseMutex);
        if (paused == m_hostPauseAsked)
            return;
        m_hostPauseAsked = paused;
        // Issue 009 v4.7: the IOP clock and the sound stop when the EE holds (onHostPauseHeld), not here: until then
        // the IOP finishes what is in progress with the EE (a request in flight is not a quiet point), and its sound
        // plays on, so nothing piles up to come out late or in a burst after the resume. Both go on here.
        if (!paused)
        {
            if (m_hostPauseStartNs != 0u)
            {
                m_hostPausedTotalNs += now - m_hostPauseStartNs;
                m_hostPauseStartNs = 0u;
            }
            m_audioBackend.setPcmPaused(false);
            m_lastHostResumeNs.store(static_cast<int64_t>(now), std::memory_order_release); // DW5XL-DEBUG 009 v4.7
        }
    }
    if (m_eeScheduler)
        m_eeScheduler->setHostPaused(paused);
    // DW5XL-DEBUG issue 009 v4.7: the sound queued at the pause and at the resume (frames at 48 kHz): sound added to the
    // queue while paused plays later than the picture after the resume.
    std::fprintf(stderr, "[pause] %s: %u sound frames queued (%.1f ms)\n", paused ? "asked" : "resumed",
                 m_audioBackend.pcmStats().queuedFrames, m_audioBackend.pcmStats().queuedFrames / 48.0);
}

void PS2Runtime::onHostPauseHeld()
{
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    std::lock_guard<std::mutex> lock(m_hostPauseMutex);
    if (m_hostPauseAsked && m_hostPauseStartNs == 0u)
    {
        m_hostPauseStartNs = now;
        m_audioBackend.setPcmPaused(true); // with the IOP clock (under the same lock as the resume)
    }
}

void PS2Runtime::onHostPauseReleased()
{
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    std::lock_guard<std::mutex> lock(m_hostPauseMutex);
    if (m_hostPauseStartNs != 0u)
    {
        m_hostPausedTotalNs += now - m_hostPauseStartNs;
        m_hostPauseStartNs = 0u;
        m_audioBackend.setPcmPaused(false);
    }
}

uint64_t PS2Runtime::hostPausedNanoseconds(uint64_t steadyNowNs) const
{
    std::lock_guard<std::mutex> lock(m_hostPauseMutex);
    const uint64_t current = m_hostPauseStartNs != 0u && steadyNowNs > m_hostPauseStartNs ? steadyNowNs - m_hostPauseStartNs : 0u;
    return m_hostPausedTotalNs + current;
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    // Re-binding replaces the GS/VU1 state the device worker drives: stop it first.
    ps2x::device::detach(m_memory);
    // Issue 066: the Vulkan renderer keeps its compiled shader programs in a file beside the settings file.
    ps2x::gs::shader_store::setPath((std::filesystem::path(iniPath()).parent_path() / "shaders.bin").string());
    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_gifArbiter.setWorkerEnabled(GifArbiter::workerRequestedByEnv());
    // Issue 049 v3.7: the packets of the pictures' device (the side stream) go to the picture GS, never to the
    // game's: without a picture GS (the renderer has no second memory) they are dropped.
    // Amendment v3.25 (M2): to the picture memory of the packet's frame (by turns at UNLOCKED).
    m_gifArbiter.setSideProcessFn([this](GifPathId, const uint8_t *data, uint32_t size)
                                  {
                                      if (GS *picture = pictureGsForFrame(m_gifArbiter.currentSideGroup()))
                                          picture->processGIFPacket(data, size);
                                  });
    m_memory.setGifArbiter(&m_gifArbiter);
    // VIF1 MSCAL/MSCNT. On the async device worker the VU1 D/T enables come from
    // the kick-time FBRST snapshot and the D/T stop bits go to the command's
    // completion record (VPU-STAT is device state; the EE applies it after the
    // drain). Elsewhere (PS2X_VU1_ASYNC=0, VIF1_FIFO) the legacy path is used:
    // the current guest context is read and written directly.
    auto runVu1 = [this](bool resume, uint32_t startPC, uint32_t top, uint32_t itop)
    {
        R5900Context *cpuContext = nullptr;
        uint32_t fbrst = 0u;
        if (ps2x::device::onDeviceWorker())
        {
            fbrst = ps2x::device::workerVu0Fbrst();
        }
        else
        {
            cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
            if (!cpuContext)
            {
                cpuContext = &m_cpuContext;
            }
            fbrst = cpuContext->vu0_fbrst;
        }
        m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
        m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
        ps2x::device::ProfileScope profile(ps2x::device::ProfilePart::Vu1);
        if (resume)
        {
            m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                         m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                         m_gs, &m_memory, top, itop, 65536);
        }
        else
        {
            m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                          m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                          m_gs, &m_memory, startPC, top, itop, 65536);
        }
        const uint32_t stopBits = (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                  (m_vu1.state().stoppedByT ? 0x0400u : 0u);
        if (cpuContext)
        {
            cpuContext->vu0_vpu_stat = (cpuContext->vu0_vpu_stat & ~0x0600u) | stopBits;
        }
        else
        {
            ps2x::device::workerRecordVu1StopBits(stopBits);
        }
    };
    m_memory.setVu1MscalCallback([runVu1](uint32_t startPC, uint32_t top, uint32_t itop)
                                 { runVu1(false, startPC, top, itop); });
    m_memory.setVu1MscntCallback([runVu1](uint32_t top, uint32_t itop)
                                 { runVu1(true, 0u, top, itop); });
    // DW5XL-DEBUG: PS2X_VIF1_CAPTURE records VU1 state and the D/T enable bits.
    Vif1Capture::attach(&m_vu1, [this]() -> uint32_t
                        {
                            const R5900Context *context = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                            return (context ? context : &m_cpuContext)->vu0_fbrst; });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;

    {
        auto currentContext = [this]() -> R5900Context *
        {
            R5900Context *ctx = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
            return ctx ? ctx : &m_cpuContext;
        };
        ps2x::device::Config deviceConfig;
        deviceConfig.async = ps2x::device::asyncRequestedByEnv();
        deviceConfig.trace = ps2x::device::traceRequestedByEnv();
        deviceConfig.gsWriteRegister = [this](uint8_t reg, uint64_t value)
        { m_gs.writeRegister(reg, value); };
        deviceConfig.controlWrite = [this](uint32_t address, uint32_t value)
        {
            m_memory.writeIORegister(address, value);
            if (address == 0x10003000u && (value & 1u))
            {
                m_gifArbiter.reset();
                m_gs.resetGifInput();
            }
        };
        deviceConfig.controlQwordWrite = [this](uint32_t address, uint64_t lo, uint64_t hi)
        { m_memory.write128(address, _mm_set_epi64x(hi, lo)); };
        deviceConfig.resetVu1 = [this] { m_vu1.resetMicroExecution(); };
        deviceConfig.currentVu0Fbrst = [currentContext]() -> uint32_t
        { return currentContext()->vu0_fbrst; };
        deviceConfig.applyVu1StopBits = [currentContext](uint32_t stopBits)
        {
            R5900Context *ctx = currentContext();
            ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & ~0x0600u) | (stopBits & 0x0600u);
        };
        deviceConfig.localToHost = [this](uint8_t *dst, uint32_t maxBytes) -> uint32_t
        { return m_gs.consumeLocalToHostBytes(dst, maxBytes); };
        deviceConfig.workerIdle = [this]()
        {
            if (m_eeScheduler)
                m_eeScheduler->postEvent(EeEvent{EeEventType::ExternalWake, ps2x::device::kDeviceIdleWaitType,
                                                 ps2x::device::kDeviceIdleWaitToken});
        };
        deviceConfig.callerRa = [currentContext]() -> uint32_t
        { return getRegU32(currentContext(), 31); };
        ps2x::device::attach(m_memory, std::move(deviceConfig));
    }
    return true;
}

// DW5XL (issue 049, amendment v3.12): the game is shown by the window the renderer draws itself
// (runtime/gs/gs_game_window.h), a Vulkan swap chain without OpenGL. The default since step 6 (owner 2026-11-14)
// and the game's only window since step 7 (owner 2026-11-15). It shows the game's pictures: those finished on the
// graphics card straight from there, those that only exist in main memory uploaded; frame dumps and the pictures
// of saved states read the shown picture when they need it; the pages and overlays, SHARPEN and fullscreen are
// drawn by it. With a renderer that does not draw with Vulkan (the CPU renderer) the window makes a Vulkan
// device of its own.
// Where the window cannot be opened (no Vulkan driver, no device, no swap chain) the game says what is missing
// and ends: there is no second window to fall back on (runtime/gs/gs_window_message.h; the message also in a
// box where the system has one, unless the window was asked for hidden).
// DW5XL-DEBUG PS2X_WINDOW_FAIL=<reason>: the window is not opened, as on a PC without a Vulkan driver, with
// that reason (a hidden test of the message and of the game's end).
// Issue 049, amendment v3.13: the window's waits for the graphics driver have a limit (GameWindowOptions::
// waitLimitMs); one that ran into it is written down by the window's loop (ps2x::gs::noAnswerRecord).
// True: the window is open, and its keys, mouse and pads are the ones the game reads.
#ifdef PS2X_HAS_GAME_WINDOW
static double s_windowWaitLimitMs = 0.0;

// The record of such a wait is also added to a small file beside the settings file that is never started anew (the
// installed game's own log is, at every start), with the date: it is still there when the game was started again.
static void appendWindowWaitRecord(const std::string &line)
{
    const std::filesystem::path file = std::filesystem::path(iniPath()).parent_path() / "window-waits.log";
    std::ofstream out(file, std::ios::app);
    if (!out.is_open())
        return;
    char stamp[32] = {};
    const std::time_t now = std::time(nullptr);
    if (const std::tm *local = std::localtime(&now))
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", local);
    out << stamp << ' ' << line << '\n';
}
#endif

static bool openRendererWindow(const std::shared_ptr<GSVulkanPresenterLink> &link, const char *title)
{
    const char *hidden = std::getenv("PS2X_HIDDEN");
    const bool wantHidden = hidden && *hidden && *hidden != '0';
    std::string why = "this program was built without the Vulkan renderer";
#ifdef PS2X_HAS_GAME_WINDOW
    const char *vsyncSource = "default";
    ps2x::gs::GameWindowOptions options;
    firstWindowSize(options.width, options.height);
    options.title = title ? title : "";
    options.hidden = wantHidden;
    options.vsync = loadVsyncSetting(vsyncSource);
    // DW5XL-DEBUG issue 049, amendment v3.13: PS2X_WINDOW_NO_ANSWER=<image|shown>:<from turn>:<how many>: after
    // that many turns of the window, that many of its waits for the graphics driver (for a free swap chain image, or
    // for the answer that an earlier picture was shown) get no answer, as when the driver stays silent.
    if (const char *v = std::getenv("PS2X_WINDOW_NO_ANSWER"); v && *v)
    {
        char kind[16] = {};
        unsigned long long from = 0u;
        unsigned count = 0u;
        if (std::sscanf(v, "%15[a-z]:%llu:%u", kind, &from, &count) == 3 && (!std::strcmp(kind, "image") || !std::strcmp(kind, "shown")))
        {
            options.noAnswerWait = !std::strcmp(kind, "image") ? ps2x::gs::GameWindowNoAnswer::FreeImage : ps2x::gs::GameWindowNoAnswer::ShownPicture;
            options.noAnswerFrom = from;
            options.noAnswerCount = count;
            std::fprintf(stderr, "[window] PS2X_WINDOW_NO_ANSWER: after %llu turns, %u waits for %s get no answer\n", from, count,
                         !std::strcmp(kind, "image") ? "a free swap chain image" : "the answer that a picture was shown");
        }
        else
            std::fprintf(stderr, "[window] PS2X_WINDOW_NO_ANSWER=%s is not <image|shown>:<from turn>:<how many>: ignored\n", v);
    }
    s_windowWaitLimitMs = options.waitLimitMs;
    why.clear();
    if (const char *fail = std::getenv("PS2X_WINDOW_FAIL"); fail && *fail)
        why = fail;
    else
        s_gameWindow = ps2x::gs::GameWindow::open(link, options, why);
    if (s_gameWindow)
    {
        ps2x::host::setDevices(&s_gameWindow->devices());
        ps2x::host::setWindow(&s_gameWindow->control());
        if (loadFullscreenSetting() && !s_gameWindow->hidden()) // issue 023 3S: display=fullscreen (borderless)
            s_gameWindow->control().setFullscreen(true);
        std::fprintf(stderr, "[window] the renderer's own window%s%s\n", options.hidden ? ", hidden" : "",
                     link ? "" : ", on a graphics device of its own (the renderer does not draw with Vulkan)");
        return true;
    }
#else
    (void)link;
#endif
    const std::string message = ps2x::gs::windowNotOpenedMessage(why);
    std::string oneLine = message;
    std::replace(oneLine.begin(), oneLine.end(), '\n', ' ');
    std::fprintf(stderr, "[window] %s\n", oneLine.c_str());
    if (!wantHidden)
        ps2x::showFatalMessage(title ? title : "", message);
    return false;
}

// Issue 067: the window's title, for the reason the system shows for the game's request to keep the screen on.
static std::string s_programTitle = "The game";

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (title && *title)
            s_programTitle = title;
        ps2prof::openFromEnv(); // DW5XL-DEBUG issue 025: PS2X_PROFILE_MARKERS=<file> (diagnostic builds only)
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }

        applySavedOutputSettings(m_gs);
        {
            // Issue 023 step 3S: with vsync on the window presents on a display refresh instead of immediately;
            // one picture per PS2 field, shown on a refresh.
            const char *vsyncSource = "default";
            const bool vsyncOn = loadVsyncSetting(vsyncSource);
            std::fprintf(stderr, "[window] vsync %s (%s)\n", vsyncOn ? "on" : "off", vsyncSource);
        }
        // Issue 049 (amendment v3.12 step 7): the game has one window. Where it cannot be opened the game has said
        // why (openRendererWindow) and ends here.
        if (!openRendererWindow(gs().presenterLink(), title))
            return false;
        InitAudioDevice();
        // DW5XL-DEBUG (issue 025): PS2X_MUTE=1 silences the output for test runs where no silent sink exists
        // (Windows); the audio device and stream keep running exactly as in normal play, only the volume is 0.
        if (const char *mute = std::getenv("PS2X_MUTE"); mute && *mute == '1')
            SetMasterVolume(0.0f);
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        m_audioBackend.startPcmStream();
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    // Even a failed reload must not retain dispatch for the previous game data.
    deactivateCompiledModule();
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }
    // PS2X_MC_ROOT=<dir> uses another folder as memory card slot 1 (the tests run on their own copy of a save,
    // the player's mc0 next to the game stays untouched).
    if (const char *mc = std::getenv("PS2X_MC_ROOT"); mc && *mc)
    {
        paths.mcRoot = std::filesystem::path(mc);
    }

    setIoPaths(paths);
    std::fprintf(stderr, "[io] memory card slot 1: %s\n", runtimeIoPaths().mcRoot.string().c_str());
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::registerCompiledCodeImage(const RecompiledCodeImage &image)
{
    const auto &module = image.module;
    const uint64_t end = uint64_t(module.guestBase) + module.fileSize;
    const uint32_t physical = module.guestBase & 0x1fffffffu;
    if (!module.identity || !*module.identity || (module.guestBase & 3u) || !module.fileSize ||
        end > 0x100000000ull || uint64_t(physical) + module.fileSize > PS2_RAM_SIZE ||
        !(module.guestBase < PS2_RAM_SIZE || (module.guestBase >= 0x80000000u && module.guestBase < 0xc0000000u)) ||
        !module.entries || !module.entryCount || module.entryCount > module.fileSize/4u ||
        !image.words || !image.wordCount || image.wordCount > module.fileSize/4u ||
        (module.guestBase < g_ps2RecompiledFunctionTableEnd && end > g_ps2RecompiledFunctionTableBase))
        return false;
    bool nonzero = false;
    for (size_t i = 0; i < image.wordCount; ++i)
    {
        const auto &word = image.words[i];
        if ((word.address & 3u) || word.address < module.guestBase || uint64_t(word.address)+4u > end ||
            (i && word.address <= image.words[i-1].address)) return false;
        nonzero |= word.word != 0;
    }
    if (!nonzero) return false; // empty RAM cannot stand in for a copied all-zero image
    for (size_t i = 0; i < module.entryCount; ++i)
    {
        const auto &entry = module.entries[i];
        if (!entry.function || (entry.address & 3u) || entry.address < module.guestBase || uint64_t(entry.address)+4u > end ||
            (i && entry.address <= module.entries[i-1].address)) return false;
        const auto *finish = image.words + image.wordCount;
        const auto *word = std::lower_bound(image.words, finish, entry.address,
            [](const RecompiledCodeWord &candidate,uint32_t pc) { return candidate.address < pc; });
        if (word == finish || word->address != entry.address) return false;
    }
    for (const auto *other : m_compiledCodeImages)
    {
        if (std::string_view(other->module.identity) == module.identity) return other == &image;
        const uint32_t otherPhysical = other->module.guestBase & 0x1fffffffu;
        if (physical < uint64_t(otherPhysical)+other->module.fileSize && uint64_t(physical)+module.fileSize > otherPhysical)
            return false;
    }
    for (const auto *other : m_compiledModules)
        if (physical < uint64_t(other->guestBase)+other->fileSize && uint64_t(physical)+module.fileSize > other->guestBase)
            return false;
    m_compiledCodeImages.push_back(&image);
    return true;
}

bool PS2Runtime::registerCompiledModule(const RecompiledModule &module)
{
    const uint64_t end = static_cast<uint64_t>(module.guestBase) + module.fileSize;
    auto reject = [&]() {
        std::cerr << "[compiled-module] invalid descriptor for "
                  << (module.identity ? module.identity : "<null>") << std::endl;
        return false;
    };
    if (!module.identity || !*module.identity || (module.guestBase & 3u) != 0u ||
        module.fileSize < sizeof(uint32_t) || end > PS2_RAM_SIZE ||
        !module.entries || module.entryCount == 0u ||
        module.entryCount > module.fileSize / sizeof(uint32_t))
    {
        return reject();
    }
    // A module owns its loaded file envelope. Main ELF dispatch must never be
    // shadowed, even by addresses without an existing dense-table entry.
    if (g_ps2RecompiledFunctionTableSlotCount != 0u &&
        module.guestBase < g_ps2RecompiledFunctionTableEnd &&
        end > g_ps2RecompiledFunctionTableBase)
    {
        return reject();
    }
    for (const auto *copy : m_compiledCodeImages)
    {
        const uint32_t physical = copy->module.guestBase & 0x1fffffffu;
        if (module.guestBase < uint64_t(physical)+copy->module.fileSize && end > physical) return reject();
    }
    uint32_t previous = 0u;
    for (size_t i = 0; i < module.entryCount; ++i)
    {
        const RecompiledModuleEntry &entry = module.entries[i];
        if (!entry.function || (entry.address & 3u) != 0u ||
            entry.address < module.guestBase ||
            static_cast<uint64_t>(entry.address) + sizeof(uint32_t) > end ||
            (i != 0u && entry.address <= previous))
        {
            return reject();
        }
        previous = entry.address;
    }
    for (const RecompiledModule *existing : m_compiledModules)
    {
        if (std::string_view(existing->identity) == module.identity)
        {
            // Reapplying game overrides to the same static descriptor is safe.
            return existing == &module;
        }
    }
    m_compiledModules.push_back(&module);
    return true;
}

bool PS2Runtime::activateCompiledModule(std::string_view identity)
{
    // An unknown identity must not leave an earlier module callable.
    deactivateCompiledModule();
    for (const RecompiledModule *module : m_compiledModules)
    {
        if (identity == module->identity)
        {
            m_activeCompiledModule = module;
            return true;
        }
    }
    std::cerr << "[compiled-module] unknown identity '" << identity << "'" << std::endl;
    return false;
}

void PS2Runtime::deactivateCompiledModule()
{
    m_activeCompiledModule = nullptr;
    ++m_compiledModuleGeneration;
}

PS2Runtime::RecompiledFunction PS2Runtime::resolveFunctionExact(uint32_t address) const
{
    if ((address & 3u) != 0u)
    {
        return nullptr;
    }
    // Both module kinds are forbidden to shadow the dense main envelope.
    // Preserve its hot path without copied-image scans or byte checks.
    uint32_t mainSlot = 0u;
    if (generatedFunctionTableSlot(address,mainSlot)) return g_ps2RecompiledFunctionTable[mainSlot];
    for (const auto *image : m_compiledCodeImages)
    {
        const auto &module = image->module;
        if (address < module.guestBase || uint64_t(address) >= uint64_t(module.guestBase)+module.fileSize) continue;
        const auto *finish = module.entries + module.entryCount;
        const auto *entry = std::lower_bound(module.entries, finish, address,
            [](const RecompiledModuleEntry &candidate,uint32_t pc) { return candidate.address < pc; });
        if (entry == finish || entry->address != address) return nullptr;
        const auto *ram = m_memory.getRDRAM();
        if (!ram) return nullptr;
        for (size_t i = 0; i < image->wordCount; ++i)
        {
            uint32_t word;
            std::memcpy(&word,ram+(image->words[i].address & 0x1fffffffu),sizeof(word));
            if (word != image->words[i].word) return nullptr;
        }
        return entry->function;
    }
    // All registered module envelopes are reserved, including currently inactive
    // modules and tails that are longer than the active module's file.
    bool moduleAddress = false;
    for (const RecompiledModule *module : m_compiledModules)
    {
        if (address >= module->guestBase &&
            static_cast<uint64_t>(address) < static_cast<uint64_t>(module->guestBase) + module->fileSize)
        {
            moduleAddress = true;
            break;
        }
    }
    if (moduleAddress)
    {
        const RecompiledModule *module = m_activeCompiledModule;
        if (!module || address < module->guestBase ||
            static_cast<uint64_t>(address) >= static_cast<uint64_t>(module->guestBase) + module->fileSize)
        {
            return nullptr;
        }
        const RecompiledModuleEntry *const end = module->entries + module->entryCount;
        const RecompiledModuleEntry *entry = std::lower_bound(
            module->entries, end, address,
            [](const RecompiledModuleEntry &candidate, uint32_t pc) { return candidate.address < pc; });
        return entry != end && entry->address == address ? entry->function : nullptr;
    }
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    return resolveFunctionExact(address) != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    if (RecompiledFunction fn = resolveFunctionExact(address))
    {
        return fn;
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " module=" << (m_activeCompiledModule ? m_activeCompiledModule->identity : "<none>")
              << " generation=" << std::dec << m_compiledModuleGeneration
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " module=" << (m_activeCompiledModule ? m_activeCompiledModule->identity : "<none>")
            << " generation=" << std::dec << m_compiledModuleGeneration << std::hex
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        ++g_unwindEpoch;
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    RecompiledFunction targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint64_t unwindEpoch = g_unwindEpoch;
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u || g_unwindEpoch != unwindEpoch)
    {
        return false;
    }

    // A stub that never set pc returned normally.
    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    constexpr uint32_t kVu0MicroprogramCycles = 4096u;
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, kVu0MicroprogramCycles);
    // Hardware runs a microprogram to completion; one cut off by the budget
    // leaves partial results. Report each entry point once.
    if (m_vu0.state().cycles >= kVu0MicroprogramCycles)
    {
        static std::unordered_set<uint32_t> s_reported;
        if (s_reported.insert(startPC).second)
            std::cerr << "[vu0] microprogram at 0x" << std::hex << startPC << " stopped at pc 0x"
                      << m_vu0.state().pc << std::dec << " after the cycle budget" << std::endl;
    }
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbReadRegisters(index, ctx->cop0_pagemask, ctx->cop0_entryhi,
                                  ctx->cop0_entrylo0, ctx->cop0_entrylo1))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbWriteRegisters(index, ctx->cop0_pagemask, ctx->cop0_entryhi,
                                   ctx->cop0_entrylo0, ctx->cop0_entrylo1))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    if (!m_memory.tlbWriteRegisters(random, ctx->cop0_pagemask, ctx->cop0_entryhi,
                                   ctx->cop0_entrylo0, ctx->cop0_entrylo1))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::setPresentSharpen(bool on) { s_presentSharpen.store(on, std::memory_order_relaxed); }
bool PS2Runtime::presentSharpen() const { return s_presentSharpen.load(std::memory_order_relaxed); }

void PS2Runtime::setPictureShape(float widthOverHeight)
{
    s_pictureShape.store(widthOverHeight, std::memory_order_relaxed);
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);

    // Interrupt handlers and async callbacks run on the EE kernel's stacks,
    // in kernel RAM below 0x80000 that user programs (loaded at 0x100000)
    // never use. Carving them from the top of RAM put them on top of the
    // main thread's stack (which the kernel also places at the top of RAM),
    // so every VBlank/DMAC handler overwrote saved registers of the
    // interrupted frames.
    {
        constexpr uint32_t kKernelStackFloor = 0x00020000u;
        constexpr uint32_t kKernelStackCeiling = 0x00080000u;
        static uint32_t s_kernelStackTop = kKernelStackCeiling;
        const uint32_t kernelTop = s_kernelStackTop & ~(kGuestHeapDefaultAlignment - 1u);
        if (kernelTop > allocSize)
        {
            const uint32_t kernelBase = (kernelTop - allocSize) & ~(normalizedAlignment - 1u);
            if (kernelBase >= kKernelStackFloor && kernelBase < kernelTop)
            {
                s_kernelStackTop = kernelBase;
                return kernelTop - 0x10u;
            }
        }
    }

    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value, static_cast<uint8_t>(ctx->cop0_entryhi));
        drainCompletedDmacHandlers(rdram);
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value, static_cast<uint8_t>(ctx->cop0_entryhi));
    }
    catch (const TlbFault &fault)
    {
        raiseTlbAccessFault(ctx, fault);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    const bool due = m_eeScheduler->checkpointDue(cycles);
    g_unwindEpoch += due ? 1u : 0u;
    return due;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    ps2_host_input::poll();
    std::atomic<bool> gameThreadFinished{false};

    applySavedOutputSettings(m_gs);

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            // General EE/VU0 arithmetic uses chop; COP1 DIV/SQRT/RSQRT helpers
            // select nearest locally. The comparison switch affects only the
            // general EE mode and never leaks to another host thread.
            const char *eeRound = std::getenv("PS2X_EE_ROUND");
            const bool compareNearest = eeRound && std::strcmp(eeRound, "nearest") == 0;
            const Ps2ScopedHostRounding guestRounding(compareNearest ? FE_TONEAREST : FE_TOWARDZERO);
            std::fprintf(stderr, "[ee:round] general EE arithmetic uses %s; COP1 divide/root uses nearest\n",
                compareNearest ? "nearest (comparison)" : "round-toward-zero");
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t lastShownField = ps2x::presentation::kNoField; // issue 023 fix 2: the field the last frame showed
    uint64_t shownLoads = stateLoadCount();                  // issue 027: states loaded when lastShownField was set
    ps2x_dev::Harness devHarness;
    devHarness.runtime = this;
    devHarness.init();
    // Issue 049 v3.5 (P2.5c): with in-between pictures on, in a battle the window shows timed pictures only, each made
    // for one instant on screen (the code that makes them asks the time line, app/src/dw5xl_smooth_time.h), on a test
    // display (PS2X_TEST_DISPLAY=<Hz>|follow) or the real one. A field's own picture is still taken every field (tests
    // save it) but is not shown while timed pictures cover the present. v3.18: they are on while FRAME RATE is above
    // the game's 50 (the game says so, display_clock::setPicturesOn) and follow it while the game runs; DW5XL-DEBUG
    // PS2X_SMOOTH_SHOW=1 (the tests) switches them on from the start.
    using SmoothClock = std::chrono::steady_clock;
    namespace dc = ps2x::display_clock;
    if (const char *v = std::getenv("PS2X_SMOOTH_SHOW"); v && *v && *v != '0')
        dc::setPicturesOn(true);
    dc::Grid displayGrid;
    const bool haveDisplay = dc::parseTestDisplay(std::getenv("PS2X_TEST_DISPLAY"), dc::nowMs(), displayGrid);
    if (haveDisplay)
    {
        dc::publish(displayGrid);
        if (displayGrid.follows)
            std::fprintf(stderr, "[window] test display: follows the window%s\n", displayGrid.periodMs > 0.0 ? ", with a top rate" : "");
        else
            std::fprintf(stderr, "[window] test display: fixed rate, %.4f ms per refresh (%.3f Hz)\n", displayGrid.periodMs,
                         1000.0 / displayGrid.periodMs);
    }
    SmoothClock::time_point fieldAnnouncedAt{};
    double fieldPeriodMs = 20.0;
    // Following display: how long a turn takes from its start to its swap, the longest of the last 32 (measured; not
    // while the game is paused: issue 049, fixed 2026-11-18 night, display_clock::TurnTimes).
    ps2x::display_clock::TurnTimes turnMs;
    // Issue 049 (fixed 2026-11-18 night): whether a turn has read the keys since the window last polled.
    bool keysRead = true;
    // The function keys of the output and of the saved states, and the F2 numbers ([hud]).
    const auto outputAndStateKeys = [this]()
    {
        // F4 cycles native/2x/4x output; F3 cycles the anti-aliasing choice (1-16 samples
        // per output pixel). The two are independent: 2x/4x use 4/16 samples to build the
        // larger image and AA multiplies that, up to the 16-sample limit (4x: no extra AA).
        // DW5XL-DEBUG (issue 049, M2): a scripted press, "<tick>:F4:1" in PS2X_HOST_INPUT, as F5 and F9 have one:
        // the output scale changed while the game runs, for hidden tests.
        const bool scriptedScale = m_eeScheduler && ps2_host_input::scriptedKeyPress("F4", eeScheduler().currentVSyncTick());
        if (ps2x::host::devices().keyPressed(ps2x::hotkeys::key(ps2x::hotkeys::Action::OutputScale)) || scriptedScale)
        {
            const uint32_t current = m_gs.getResolutionScale();
            m_gs.setResolutionScale(current == 1u ? 2u : current == 2u ? 4u : 1u);
            if (m_gs.getResolutionScale() == current)
                m_gs.setResolutionScale(1u);
            saveIniValue("resolution_scale", m_gs.getResolutionScale());
        }
        if (ps2x::host::devices().keyPressed(ps2x::hotkeys::key(ps2x::hotkeys::Action::AntiAliasing)))
        {
            // Issue 068: through the values that have an effect at this render scale, then off again, as the
            // ANTI-ALIASING row of PC SETTINGS; where none has an effect the choice stays as it is.
            const uint32_t next = ps2x::gs::aa::next(s_aaChoice, m_gs.getMaxAASamples());
            if (next != s_aaChoice)
            {
                s_aaChoice = next;
                m_gs.setAASamples(s_aaChoice);
                saveIniValue("aa_samples", s_aaChoice);
            }
        }
        // Issue 027 v3: F5 saves the game to the quick slot; F9 loads it, keeping the running game in before-load.state
        // first; Shift+F9 goes back to that. The scheduler carries them out at its next quiet point, in the states
        // folder (stateDirectory). Issue 027 v4: each saved state gets a picture of the game (the states menu).
        {
            static const std::filesystem::path s_stateDir = stateDirectory();
            const uint64_t tick = eeScheduler().currentVSyncTick();
            const bool shift = ps2x::host::devices().keyDown(KEY_LEFT_SHIFT) || ps2x::host::devices().keyDown(KEY_RIGHT_SHIFT);
            const bool loadKey = ps2x::host::devices().keyPressed(ps2x::hotkeys::key(ps2x::hotkeys::Action::LoadState));
            const std::string quick = (s_stateDir / "quick.state").string(), backup = (s_stateDir / "before-load.state").string();
            if (ps2x::host::devices().keyPressed(ps2x::hotkeys::key(ps2x::hotkeys::Action::SaveState)) || ps2_host_input::scriptedKeyPress("F5", tick))
                requestStateWithPicture(true, quick);
            else if ((loadKey && shift) || ps2_host_input::scriptedKeyPress("SHIFT+F9", tick))
                eeScheduler().requestState(EeScheduler::StateRequestKind::Load, backup);
            else if (loadKey || ps2_host_input::scriptedKeyPress("F9", tick))
                requestStateWithPicture(false, quick, backup);
            writeSavedStatePictures();
        }
    };
    float hudGameFps = 0.0f, hudVsyncRate = 0.0f;
    // DW5XL issue 049 v3.18: new pictures the window showed (the game's and the in-between ones), and their rate for
    // the FPS line.
    uint64_t hudShownPictures = 0u;
    float hudPictureRate = 0.0f;
    const auto hudNumbers = [this, &hudGameFps, &hudVsyncRate, &hudShownPictures, &hudPictureRate](float frameMs, uint64_t currentVsync)
    {
        static uint64_t s_lastShownPictures = 0;
        static float s_pictureRate = 0.0f;
        static auto s_lastFpsTime = std::chrono::steady_clock::now();
        static uint64_t s_lastVsyncTick = 0;
        static int64_t s_lastVsyncNs = 0;
        static uint64_t s_lastGameFrames = 0;
        static uint64_t s_lastMoviePictures = 0;
        static float s_vsyncRate = 0.0f;
        static float s_gameFps = 0.0f;
        static float s_maxFrameMs = 0.0f; // worst host frame in the HUD window
        s_maxFrameMs = std::max(s_maxFrameMs, frameMs);

        const auto nowFps = std::chrono::steady_clock::now();
        const float elapsedFps = std::chrono::duration<float>(nowFps - s_lastFpsTime).count();
        if (elapsedFps >= 1.0f)
        {
            auto &gsRegs = m_memory.gs();
            uint64_t tick = 0;
            int64_t tickNs = 0;
            do
            {
                tick = gsRegs.vsyncTick.load(std::memory_order_acquire);
                tickNs = m_memory.vsyncTickNs().load(std::memory_order_relaxed);
            } while (tick != gsRegs.vsyncTick.load(std::memory_order_acquire));
            const uint64_t gameFrames = ps2x::device::gameFrameCount();
            const uint64_t moviePictures = ps2_stubs::moviePictureCount();
            // DW5XL (issue 027): a state load jumps the field number, and this window played none of those fields;
            // the numbers start again from the next window.
            static uint64_t s_stateLoads = 0;
            const uint64_t stateLoads = stateLoadCount();
            if (stateLoads == s_stateLoads)
            {
                const double frames = static_cast<double>(std::max(gameFrames - s_lastGameFrames, moviePictures - s_lastMoviePictures));
                const int64_t spanNs = tickNs - s_lastVsyncNs;
                if (s_lastVsyncNs != 0 && tick > s_lastVsyncTick && spanNs > 0)
                {
                    const double span = static_cast<double>(spanNs) * 1e-9;
                    s_vsyncRate = static_cast<float>(static_cast<double>(tick - s_lastVsyncTick) / span);
                    // A screen shows at most one frame per field: frames are counted at the sample moments, not
                    // exactly on field boundaries, so clamp the +-1 slack.
                    s_gameFps = std::min(s_vsyncRate, static_cast<float>(frames / span));
                }
                else
                {
                    s_vsyncRate = 0.0f; // no new field: the guest clock is stalled
                    s_gameFps = static_cast<float>(frames / elapsedFps);
                }
                // PS2X_HUD_LOG=1 logs the F2 overlay numbers (game FPS, guest VSync, worst host frame) for unattended runs.
                s_pictureRate = static_cast<float>(static_cast<double>(hudShownPictures - s_lastShownPictures) / elapsedFps);
                static const bool s_hudLog = [] { const char *v = std::getenv("PS2X_HUD_LOG"); return v && *v && *v != '0'; }();
                if (s_hudLog)
                    std::fprintf(stderr, "[hud] tick=%llu fps=%.1f vsync=%.1f frameMs=%.1f maxFrameMs=%.1f pictures=%.1f\n",
                                 static_cast<unsigned long long>(currentVsync), s_gameFps, s_vsyncRate, frameMs, s_maxFrameMs,
                                 s_pictureRate);
            }
            s_lastShownPictures = hudShownPictures;
            s_stateLoads = stateLoads;
            s_lastVsyncTick = tick;
            s_lastVsyncNs = tickNs;
            s_lastGameFrames = gameFrames;
            s_lastMoviePictures = moviePictures;
            s_lastFpsTime = nowFps;
            s_maxFrameMs = 0.0f;
        }
        hudGameFps = s_gameFps;
        hudVsyncRate = s_vsyncRate;
        hudPictureRate = s_pictureRate;
    };
    // DW5XL (issue 049, amendment v3.12 step 4): the F2 and F8 lines and the state message, drawn by the window
    // (runtime/host_window.h): the boxes, places, sizes and colours the raylib window had (its Fade(BLACK, 0.75),
    // GREEN, YELLOW, RED and WHITE), the letters in the pages' font. Not drawn in a hidden
    // window, unless a test asks for them there (DW5XL-DEBUG PS2X_OVERLAY_HIDDEN=1: window pictures of hidden runs).
    static const bool s_overlayHidden = [] { const char *v = std::getenv("PS2X_OVERLAY_HIDDEN"); return v && *v && *v != '0'; }();
    bool showBuildOverlay = false; // F8: build ID and game tick, to match screenshots with logs (off by default)
    const auto overlayLines = [this, &showBuildOverlay, &hudGameFps, &hudVsyncRate, &hudPictureRate](uint32_t pictureWidth, uint32_t pictureHeight,
                                                                                                     uint64_t currentVsync)
    {
        using ps2x::host::Colour;
        ps2x::host::Window &window = ps2x::host::window();
        if (window.hidden() && !s_overlayHidden)
            return;
        const auto over = ps2x::host::Window::Layer::OverPages;
        const Colour box{0, 0, 0, 191}, white{255, 255, 255, 255};
        const bool showFpsOverlay = showFps();
        if (showFpsOverlay)
        {
            const uint32_t aaNow = m_gs.getAASamples();
            // Issue 049 v3.18: with in-between pictures on, the pictures on screen a second and the game's rate beside it.
            const std::string fpsFigure = ps2x::fpsFigure(hudPictureRate, hudGameFps, ps2x::display_clock::picturesOn());
            const char *fpsText = TextFormat("%s  |  VSync: %.1f  |  Output: %ux (%ux%u)  |  AA: %ux%s",
                fpsFigure.c_str(), hudVsyncRate, m_gs.getResolutionScale(), pictureWidth, pictureHeight, aaNow,
                aaNow < s_aaChoice ? TextFormat(" (set %ux, max at this output)", s_aaChoice) : "");
            constexpr int kFontSize = 18;
            const int textW = window.textWidth(kFontSize, fpsText);
            window.fillRect(over, 8, 8, textW + 16, kFontSize + 10, box);
            const Colour statColor = (hudGameFps >= 45.0f && hudVsyncRate >= 45.0f) ? Colour{0, 228, 48, 255} :
                                     (hudGameFps >= 25.0f && hudVsyncRate >= 25.0f) ? Colour{253, 249, 0, 255} : Colour{230, 41, 55, 255};
            window.text(over, 16, 13, kFontSize, statColor, fpsText);
        }
        if (showBuildOverlay)
        {
            const char *buildText = TextFormat("Build: %s  |  Tick: %llu",
                m_buildId.empty() ? "unknown" : m_buildId.c_str(), static_cast<unsigned long long>(currentVsync));
            constexpr int kFontSize = 18;
            const int y = showFpsOverlay ? 44 : 8;
            window.fillRect(over, 8, y, window.textWidth(kFontSize, buildText) + 16, kFontSize + 10, box);
            window.text(over, 16, y + 5, kFontSize, white, buildText);
        }
        // Issue 027 v3: the result of F5 / F9 for a few seconds, centred at the bottom of the window. While a host screen
        // pauses the game (027 v4: the states menu), that screen shows it in its own help line.
        if (const std::string message = stateMessage(); !message.empty() && !eeScheduler().hostPaused())
        {
            constexpr int kFontSize = 22;
            const int textW = window.textWidth(kFontSize, message.c_str());
            int renderWidth = 0, renderHeight = 0;
            window.renderSize(renderWidth, renderHeight);
            const int x = (renderWidth - textW) / 2, y = renderHeight - kFontSize - 40;
            window.fillRect(over, x - 12, y - 7, textW + 24, kFontSize + 14, box);
            window.text(over, x, y, kFontSize, white, message.c_str());
        }
    };
    // Issue 067 (rule A, owner 2026-11-14): the system is asked to keep the screen on while the game runs in a
    // shown window; not while the port's MENU or a page holds the game, not hidden or minimised, not at exit. A
    // controller does not count as input to the system, and a movie has none. Asked once per change
    // (ps2x::screen_on::Keeper), by the window's loop at the start of its turn.
    // DW5XL-DEBUG PS2X_SCREEN_ON_HIDDEN=1: a hidden window counts as shown, for the test (issue_067_screen_on.py).
    static const bool s_screenOnHidden = [] { const char *v = std::getenv("PS2X_SCREEN_ON_HIDDEN"); return v && *v && *v != '0'; }();
    const std::unique_ptr<ps2x::screen_on::System> screenSystem = ps2x::screen_on::makeSystem(s_programTitle);
    ps2x::screen_on::Keeper screenOn(*screenSystem);
    // Part 2: a switch of the screen from outside stalls the game once, in a hidden window too. The game says in
    // its log when the system told it of one, with the field it is at ("[display] the system switched the screen
    // off (field N)"), so that a timing run knows it was disturbed (the go, issue 065 amendment v4.3).
    const std::unique_ptr<ps2x::screen_on::Watch> screenWatch = ps2x::screen_on::makeWatch();
    ps2x::screen_on::SwitchLog screenLog;
    std::vector<ps2x::screen_on::Screen> screenReports;
    const auto keepScreenOn = [this, &screenOn, &screenWatch, &screenLog, &screenReports](bool exiting)
    {
        ps2x::screen_on::State now;
        now.paused = m_eeScheduler && m_eeScheduler->hostPaused();
        now.hidden = !s_screenOnHidden && ps2x::host::window().hidden();
        now.minimized = ps2x::host::window().minimized();
        now.exiting = exiting;
        screenOn.update(now);
        screenReports.clear();
        screenWatch->take(screenReports);
        for (const ps2x::screen_on::Screen report : screenReports)
        {
            const std::string line = screenLog.report(report, m_memory.gs().vsyncTick.load(std::memory_order_acquire));
            if (!line.empty())
                std::fprintf(stderr, "%s\n", line.c_str());
        }
    };
#ifdef PS2X_HAS_GAME_WINDOW
    if (s_gameWindow)
    {
        // The renderer's own window: one window frame per PS2 field, the field's picture taken on the graphics card.
        ps2x::gs::GameWindow &window = *s_gameWindow;
        // Step 5: in-between pictures in this window. They are shown in the test mode
        // (PS2X_SMOOTH_SHOW=1 with a test display), each at the instant it was made for; here they stay on the
        // graphics card: the window is handed them (GameWindow::takeTimed), the queue of timed pictures keeps each
        // one's number with its instant, and the turn that presents one tells the window which.
        // Step 5, second half: the real display's clock. Without a test display, in a window that is shown, the
        // display is learned from the driver's reports of when each presented picture left for the display
        // (ps2x::display_clock::RealDisplay): a fixed-rate display's refresh grid, or that the display follows the
        // window. A hidden window has no display and no reports; it shows in-between pictures on a test display.
        // DW5XL-DEBUG PS2X_DISPLAY_TRACE=1: every report, and every in-between picture's present, as log lines
        // ([display:report], [display:timed]); it asks for the reports without in-between pictures too.
        static const bool s_displayTrace = [] { const char *v = std::getenv("PS2X_DISPLAY_TRACE"); return v && *v && *v != '0'; }();
        // v3.18: asked for while in-between pictures are on (switchPictures below), or for the trace from the start.
        bool realDisplay = !haveDisplay && s_displayTrace && window.askShownReports(true);
        dc::RealDisplay realClock;
        std::vector<ps2x::gs::GameWindowReport> shownReports;
        std::vector<ps2x::gs::GameWindowNoAnswer> noAnswers; // amendment v3.13
        const auto loopBegan = std::chrono::steady_clock::now();
        std::deque<std::pair<uint64_t, double>> aimedPresents; // presents of pictures aimed at a refresh: its instant
        // Known and open (work log 2026-11-14): a picture handed over on the graphics card counts as ready when it
        // was sent there, though the card may still be drawing it. The driver's report says when the card had
        // finished everything a present needed (`gpu=` in the trace); it is only logged. Feeding it to the head
        // start's measure made the head start run away on a display that follows the window (82 ms within half a
        // minute): the card's other work delays a present too, and no head start changes that.
        bool displayKnown = haveDisplay; // a test display, or the real one once its clock is known
        int realSaid = -1;               // what the log last said of the real display
        uint64_t realChains = 0u;        // the window's swap chains when the clock last started
        bool timedOwn = false;           // in-between pictures are taken and shown at their instants (switchPictures)
        // The renderer memory that draws the pictures is made when the game first makes one (syncPictureGs): the
        // window is attached to its hand-over in the turn after that.
        GS *timedFor = nullptr;
        std::mutex timedMutex;
        std::deque<double> timedStartedAt; // GS side: when each in-between picture not yet taken was handed over
        std::vector<ps2x::gs::GameWindowTimed> freshTimed;
        std::vector<GSPictureRead> strayReads;
        uint64_t strayPictures = 0u, statTimed = 0u;
        auto &turnTimes = turnMs; // following display: what the last 32 turns took up to their present
        // Issue 049, amendment v3.15 (approved 2026-11-16): a field's own picture has its place on the time line like
        // every other picture and waits here for it (the code that keeps the time line announces the place,
        // display_clock::announceOwn). One without a place is shown as soon as it is there.
        struct OwnWaiting
        {
            uint64_t field = 0u;       // the field its frame was sent in
            double momentMs = 0.0;     // the game moment it shows: its frame's instant
            double fieldAfterMs = 0.0; // when the field after its frame's began (0: not known)
            double readyMs = 0.0;      // when the window was told of it: it could have been taken then
            double placeMs = 0.0;      // its place on the time line (0: none)
            double atMs = 0.0;         // the instant it is to be on screen: its place, on a fixed-rate display the
                                       // refresh at or after it (0: at once: no place, or it had passed when the picture came)
            bool onLine = false;       // a time line was running for its frame
            bool onGrid = true;        // v3.19: its place is on the rate's grid (off it: shown only where no in-between came)
        };
        std::deque<OwnWaiting> ownWaiting;
        // Amendment v3.20: the loop's pictures are shown in the order they come, each as soon as the frame limiter lets
        // it (display_clock::loopDue): the slot and instant of the last one shown, and the slot of the one this turn shows.
        dc::LoopLast loopLast;
        double loopSlotMs = 0.0;
        // Issue 049, amendment v3.16 (approved 2026-11-16), step 1: the graphics card's time for every picture, the
        // game's own and the in-between ones, from when each was sent to the card and when the card had finished it
        // (display_clock::CardClock). DW5XL-DEBUG PS2X_SMOOTH_TIMELINE=1 writes it down:
        //   [smooth:card] own field=<F> sent=<ms> finished=<ms> took=<ms>
        //   [smooth:card] picture frame=<n> t=<t> sent=<ms> finished=<ms> took=<ms>
        struct CardPiece
        {
            bool own = false;     // a field's own picture
            bool drawing = false; // the game's own drawing (step 2)
            uint64_t field = 0u;
            uint32_t frame = 0u;
            double t = 0.0, sentMs = 0.0, finishedMs = 0.0;
        };
        std::vector<CardPiece> cardPieces;
        std::vector<ps2x::gs::GameWindowFieldDone> fieldsDone;
        dc::CardClock cardClock;
        double cardOwnMs = 0.0; // step 2: the card's time for the game's own drawing since the last field's picture
        // v3.18: in-between pictures follow FRAME RATE while the game runs (display_clock::picturesOn, set by the game):
        // switched on and off here, between two turns. On: the driver's reports are asked for (the real display), the
        // pictures are taken on the graphics card and shown at their instants. Off: as without them, the reports let go
        // (unless the trace asks for them), what was waiting for a place dropped.
        bool picturesActive = false;
        const auto switchPictures = [&](bool on)
        {
            picturesActive = on;
            if (on)
            {
                if (!haveDisplay && !realDisplay)
                    realDisplay = window.askShownReports(true);
                timedOwn = (haveDisplay || realDisplay) && m_eeScheduler;
                if (timedOwn)
                {
                    ps2x_dev::s_inBetween.readerOwnsReads = true; // collect() leaves the reads alone: there are none to read
                    ps2x_dev::s_inBetween.dropWindowPicture = [&window](uint64_t id) { window.dropTimed(id); };
                    setPictureReadSubmitted([this, &timedMutex, &timedStartedAt] {
                        {
                            std::lock_guard<std::mutex> lock(timedMutex);
                            timedStartedAt.push_back(dc::nowMs());
                        }
                        m_eeScheduler->wakePresentationWait();
                    });
                    window.onTimedFinished([this] { m_eeScheduler->wakePresentationWait(); });
                    window.watchFields(true); // amendment v3.16: when the card has finished the game's own pictures
                    std::fprintf(stderr, "[window] in-between pictures are taken on the graphics card and shown at their instants\n");
                }
                else
                {
                    std::fprintf(stderr, "[window] in-between pictures are not shown: %s\n",
                                 !(haveDisplay || realDisplay) ? "a hidden window has no display; it needs a test display (PS2X_TEST_DISPLAY)"
                                                               : "the game has no field clock");
                }
                return;
            }
            if (timedOwn)
            {
                setPictureReadSubmitted({});
                window.onTimedFinished({});
                window.watchFields(false);
                // v3.20: the loop's pictures still waiting are left out, and the loop forgets those on their way.
                while (!ps2x_dev::s_inBetween.timed.empty())
                    ps2x_dev::s_inBetween.dropFront(ps2x_dev::InBetweenQueue::Dropped::Late);
                dc::loopForget();
                loopLast = dc::LoopLast{};
                ps2x_dev::s_inBetween.dropWindowPicture = nullptr;
                ps2x_dev::s_inBetween.readerOwnsReads = false;
                window.attachTimedPictures(nullptr);
                timedFor = nullptr;
                ownWaiting.clear();
                aimedPresents.clear();
                {
                    std::lock_guard<std::mutex> lock(timedMutex);
                    timedStartedAt.clear();
                }
                std::fprintf(stderr, "[window] in-between pictures are off\n");
            }
            timedOwn = false;
            if (realDisplay && !s_displayTrace)
            {
                window.askShownReports(false);
                dc::withdraw();
                realDisplay = false;
                displayKnown = haveDisplay;
                realSaid = -1;
                realClock.reset();
            }
        };
        static const bool s_stats = [] { const char *v = std::getenv("PS2X_PRESENT_STATS"); return v && *v && *v != '0'; }();
        // DW5XL-DEBUG issue 023 / 049 step 7a: the picture trace (see below).
        static const bool s_weaveTrace = [] { const char *v = std::getenv("PS2X_WEAVE_TRACE"); return v && *v && *v != '0'; }();
        auto lastTurn = std::chrono::steady_clock::now(), statsSince = lastTurn;
        uint64_t statFrames = 0u, statNew = 0u, statFailed = 0u, statSlow = 0u, statFromMemory = 0u, statFetched = 0u;
        uint64_t lastReadGeneration = gs().hostPresentationGeneration();
        double statMaxMs = 0.0;
        bool latchedOnce = false;
        // Which picture s_lastFrame holds and which one the window shows, by their place among all finished
        // pictures (ps2x::gs::nextPictureOrder). A picture from main memory is in s_lastFrame from its arrival; one
        // on the graphics card is read into it when something asks (ps2x_dev::fetchShownPicture).
        uint64_t lastFrameOrder = 0u, shownOrder = 0u;
        bool shownHave = false;
        ps2x_dev::s_fetchShownPicture = [&window, &lastFrameOrder, &shownOrder, &shownHave, &statFetched]
        {
            if (!shownHave || lastFrameOrder == shownOrder)
                return;
            uint32_t width = 0u, height = 0u;
            if (!window.shownPixels(ps2x_dev::s_lastFrame, width, height))
                return;
            ps2x_dev::s_lastFrameW = width;
            ps2x_dev::s_lastFrameH = height;
            ps2x_dev::s_lastFrameRows = height;
            lastFrameOrder = shownOrder;
            ++statFetched;
        };
        if (dc::picturesOn())
            switchPictures(true);
        while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
        {
            keepScreenOn(false); // issue 067
            if (dc::picturesOn() != picturesActive) // v3.18: FRAME RATE switched the in-between pictures on or off
                switchPictures(!picturesActive);
            // Issue 027: a state load sets the field number back; the loaded game's fields are new to the window.
            if (const uint64_t loads = stateLoadCount(); loads != shownLoads)
            {
                shownLoads = loads;
                lastShownField = ps2x::presentation::kNoField;
                ps2x_dev::s_inBetween.lastMomentMs = -1e300; // v3.14: the loaded game's moments are new as well
                ownWaiting.clear();                          // v3.15: and no picture of the game before waits for a place
                cardClock.reset();
                cardOwnMs = 0.0;
            }
            EeScheduler::PresentationField paced{};
            bool inBetween = false; // this turn presents an in-between picture (the queue's front)
            bool ownTurn = false;   // v3.15: this turn presents a field's own picture that waited for its place
            OwnWaiting showing;     // ... that picture
            bool showsOwn = false;  // ... and it is shown (no later moment is on screen)
            bool wokeEarly = false;
            double turnStartMs = 0.0;
            auto timedWake = SmoothClock::time_point::max();
            if (realDisplay)
            {
                double refreshMs = 0.0;
                bool saysFollows = false;
                window.takeShownReports(shownReports, refreshMs, saysFollows);
                // A new swap chain (the window's size, fullscreen or vsync changed): the system may show the window
                // another way from now on, so the clock starts anew.
                if (const uint64_t chains = window.counts().swapChains; chains != realChains)
                {
                    realChains = chains;
                    realClock.reset();
                }
                realClock.refresh(refreshMs);
                for (const ps2x::gs::GameWindowReport &report : shownReports)
                {
                    dc::ShownReport shownReport;
                    shownReport.present = report.present;
                    shownReport.calledMs = report.calledMs;
                    shownReport.outMs = report.outMs;
                    while (!aimedPresents.empty() && aimedPresents.front().first < report.present)
                        aimedPresents.pop_front();
                    if (!aimedPresents.empty() && aimedPresents.front().first == report.present)
                    {
                        shownReport.meantMs = aimedPresents.front().second;
                        aimedPresents.pop_front();
                    }
                    realClock.report(shownReport);
                    if (s_displayTrace)
                        std::fprintf(stderr, "[display:report] present=%llu called=%.3f out=%.3f meant=%.3f lead=%.3f kind=%d gpu=%.3f\n",
                                     static_cast<unsigned long long>(report.present), report.calledMs, report.outMs, shownReport.meantMs,
                                     realClock.leadMs(), static_cast<int>(realClock.kind()), report.gpuDoneMs);
                }
                dc::Grid real;
                bool known = realClock.grid(real);
                if (saysFollows && refreshMs > 0.0)
                {
                    // The driver itself names the display as one that follows the window.
                    real = dc::Grid{};
                    real.follows = true;
                    real.periodMs = refreshMs;
                    known = true;
                }
                if (known)
                {
                    displayGrid = real;
                    dc::publish(real);
                }
                else if (displayKnown)
                {
                    dc::withdraw();
                }
                displayKnown = known;
                const int says = !known ? 0 : real.follows ? 2 : 1;
                if (says != realSaid)
                {
                    realSaid = says;
                    if (says == 0)
                        std::fprintf(stderr, "[window] the display's clock is not known (%zu reports from the driver so far)\n", realClock.reports());
                    else if (says == 2)
                        std::fprintf(stderr, "[window] the display follows the window%s; its shortest time between two pictures is %.4f ms\n",
                                     saysFollows ? " (the driver says so)" : " (its reports follow the hand-overs)", real.periodMs);
                    else
                        std::fprintf(stderr, "[window] the display: fixed rate, %.4f ms per refresh (%.3f Hz); a picture is shown %.2f ms "
                                             "after its hand-over deadline\n",
                                     real.periodMs, 1000.0 / real.periodMs, realClock.leadMs());
                }
            }
            if (timedOwn)
            {
                // Today's loop, step for step, with the pictures on the graphics card.
                auto &queue = ps2x_dev::s_inBetween;
                if (GS *picture = m_pictureGsPtr.load(std::memory_order_acquire); picture != timedFor)
                {
                    timedFor = picture;
                    const std::shared_ptr<GSVulkanPresenterLink> link = picture ? picture->presenterLink() : nullptr;
                    window.attachTimedPictures(link);
                    if (picture && !link)
                        std::fprintf(stderr, "[window] the renderer of the in-between pictures hands none over: they are not shown\n");
                }
                freshTimed.clear();
                window.takeTimed(freshTimed);
                for (const ps2x::gs::GameWindowTimed &handed : freshTimed)
                {
                    GSPictureRead picture; // what the queue keeps of it: its tag and times; the picture is the window's
                    picture.tag = handed.tag;
                    {
                        std::lock_guard<std::mutex> lock(timedMutex);
                        picture.startedMs = timedStartedAt.empty() ? dc::nowMs() : timedStartedAt.front();
                        if (!timedStartedAt.empty())
                            timedStartedAt.pop_front();
                    }
                    // Amendment v3.16: the picture itself says when it was sent to the card. (Until then the time was
                    // paired with the pictures by their order, which fell out of step when a picture was cut off:
                    // measured 2026-11-16 at 4X, a frame or more off.)
                    if (handed.sentMs > 0.0)
                        picture.startedMs = handed.sentMs;
                    // Ready when the graphics card had finished it (the window waits for that on a thread of its
                    // own): what was sent to the card is not drawn yet, and the head start has to cover the drawing.
                    picture.readyMs = std::max(picture.startedMs, handed.finishedMs);
                    dc::Timed told;
                    const ps2x_dev::InBetweenQueue::Added added = queue.addTimed(picture, handed.id, &told);
                    if (added != ps2x_dev::InBetweenQueue::Added::NotTimed && handed.sentMs > 0.0)
                    {
                        CardPiece piece;
                        piece.frame = told.frame;
                        piece.t = told.t;
                        piece.sentMs = handed.sentMs;
                        piece.finishedMs = handed.finishedMs;
                        cardPieces.push_back(piece);
                    }
                    if (added != ps2x_dev::InBetweenQueue::Added::Timed)
                        window.dropTimed(handed.id); // its time line moved on, or no instant was announced for it
                }
                // A picture the hand-over had no place for was read back instead. It is not shown; it is taken out so
                // that such reads do not fill the renderer's ring, and its instant is forgotten.
                strayReads.clear();
                pictureGs().collectPictureReads(strayReads);
                if (pictureDeviceReady(1u))
                    pictureGs(1u).collectPictureReads(strayReads); // v3.22 (M4)
                for (const GSPictureRead &stray : strayReads)
                {
                    dc::Timed gone;
                    if (dc::take(stray.tag, gone) && gone.loop)
                        dc::loopEnded(gone.tag); // v3.20
                    {
                        std::lock_guard<std::mutex> lock(timedMutex);
                        if (!timedStartedAt.empty())
                            timedStartedAt.pop_front();
                    }
                    if (strayPictures++ == 0u)
                        std::fprintf(stderr, "[window] an in-between picture was read back instead of handed over (no place); such "
                                             "pictures are not shown\n");
                }
                // Amendment v3.16, step 1: the card's time of the pictures it has finished since the last turn, in
                // the order it finished them.
                fieldsDone.clear();
                window.takeFieldsFinished(fieldsDone);
                for (const ps2x::gs::GameWindowFieldDone &done : fieldsDone)
                {
                    if (!(done.sentMs > 0.0))
                        continue;
                    CardPiece piece;
                    piece.own = !done.drawing;
                    piece.drawing = done.drawing;
                    piece.field = done.field;
                    piece.sentMs = done.sentMs;
                    piece.finishedMs = done.finishedMs;
                    cardPieces.push_back(piece);
                }
                if (!cardPieces.empty())
                {
                    std::stable_sort(cardPieces.begin(), cardPieces.end(),
                                     [](const CardPiece &a, const CardPiece &b) { return a.finishedMs < b.finishedMs; });
                    for (const CardPiece &piece : cardPieces)
                    {
                        const double took = cardClock.add(piece.sentMs, piece.finishedMs);
                        // Step 2: handed on to the code that decides the count: an in-between picture's time, and
                        // the game's own drawing of a frame: all its pieces and its field's picture together.
                        if (piece.drawing)
                        {
                            cardOwnMs += took;
                        }
                        else if (piece.own)
                        {
                            dc::noteCardOwn(cardOwnMs + took);
                            cardOwnMs = 0.0;
                        }
                        else
                        {
                            dc::noteCardPicture(took);
                        }
                        if (!dc::logTimeline())
                            continue;
                        if (piece.drawing)
                            std::fprintf(stderr, "[smooth:card] drawing sent=%.3f finished=%.3f took=%.3f\n", piece.sentMs,
                                         piece.finishedMs, took);
                        else if (piece.own)
                            std::fprintf(stderr, "[smooth:card] own field=%llu sent=%.3f finished=%.3f took=%.3f\n",
                                         static_cast<unsigned long long>(piece.field), piece.sentMs, piece.finishedMs, took);
                        else
                            std::fprintf(stderr, "[smooth:card] picture frame=%u t=%.5f sent=%.3f finished=%.3f took=%.3f\n",
                                         piece.frame, piece.t, piece.sentMs, piece.finishedMs, took);
                    }
                    cardPieces.clear();
                }
                // Amendment v3.20 (approved 2026-11-18; replaces the turns by instants of v3.15 to v3.19): the loop's
                // pictures are shown in the order they come, each as soon as it may be: a number of FRAME RATE is a frame
                // limiter (no picture sooner than one step after the one before; a late one at the first refresh it can
                // make, the rhythm going on from there), the screen's rate and UNLOCKED at the next refresh (a display
                // that follows: at once). A real fixed-rate display: the picture is handed over soon after the deadline
                // before its refresh (display_clock::kAimBeforeDeadline). The game's own pictures have no place: their
                // turn is at once, and the window decides there whether they are shown (ownShownInLoop). A picture of a
                // moment at or before the one on screen is left out, and so is one that is not the loop's.
                while (!queue.timed.empty() && (queue.timed.front().info.momentMs <= queue.lastMomentMs + 0.01 ||
                                                !queue.timed.front().info.loop))
                    queue.dropFront(ps2x_dev::InBetweenQueue::Dropped::Late);
                if (!ownWaiting.empty())
                {
                    ownTurn = true;
                    turnStartMs = dc::nowMs();
                }
                else if (!queue.timed.empty())
                {
                    const double now = dc::nowMs();
                    const double turnTakes = turnTimes.longest();
                    const double lead = displayGrid.follows ? turnTakes
                                        : realDisplay ? dc::kAimBeforeDeadline * displayGrid.periodMs + turnTakes : displayGrid.periodMs;
                    // The rhythm goes from slot to slot (a frame limiter); the picture's own readiness, not the window's
                    // wake, decides whether it is late (display_clock::loopTurn).
                    const dc::LoopTurn turn = dc::loopTurn(displayGrid, loopLast, dc::loopStep(), dc::loopUnlocked(),
                                                           queue.timed.front().read.readyMs, now, turnTakes, lead);
                    if (turn.present)
                    {
                        dc::Timed &info = queue.timed.front().info;
                        info.atMs = turn.aimedMs;
                        info.refresh = !displayGrid.follows && displayGrid.periodMs > 0.0
                                           ? dc::refreshAtOrAfter(displayGrid, turn.aimedMs - 1e-6) : -1;
                        loopSlotMs = turn.slotMs;
                        inBetween = true;
                        turnStartMs = now;
                    }
                    else
                    {
                        timedWake = dc::fromMs(turn.wakeMs);
                    }
                }
                if (ownTurn)
                {
                    // The turn of a field's own picture: as a fresh field's turn was until v3.15, at its place.
                    showing = ownWaiting.front();
                    ownWaiting.pop_front();
                    paced.field = showing.field;
                    paced.fresh = true;
                    s_windowFrameField = showing.field;
                }
            }
            if (!inBetween && !ownTurn)
            {
                if (timedOwn)
                {
                    // Also woken by a picture's arrival and at the next picture's hand-over time.
                    const auto got = m_eeScheduler->waitForPresentationFieldUntil(lastShownField, timedWake);
                    paced.field = got.field;
                    paced.fresh = got.fresh;
                    wokeEarly = got.early;
                }
                else
                {
                    paced = m_eeScheduler->waitForPresentationField(lastShownField);
                }
                if (paced.fresh)
                {
                    // Issue 049 v3.14 (2026-11-16): fields went by without the window's turn (it was held up, measured
                    // at 4X: turns of 60 ms while the graphics card had more pictures than it drew): their own pictures
                    // were never shown. Counted as the game's own pictures held up (not across a load or a pause).
                    if (timedOwn && lastShownField != ps2x::presentation::kNoField && paced.field > lastShownField + 1u &&
                        paced.field - lastShownField <= 6u)
                        dc::noteOwnLate(paced.field - lastShownField - 1u);
                    lastShownField = paced.field;
                    // The field period as the window sees it (issue 049 P2.5): the time between two announcements, smoothed.
                    const auto announced = SmoothClock::now();
                    if (fieldAnnouncedAt != SmoothClock::time_point{})
                    {
                        const double ms = std::chrono::duration<double, std::milli>(announced - fieldAnnouncedAt).count();
                        if (ms > 10.0 && ms < 40.0)
                            fieldPeriodMs += (ms - fieldPeriodMs) * 0.05;
                    }
                    fieldAnnouncedAt = announced;
                    ps2x_dev::s_inBetween.periodMs = fieldPeriodMs;
                }
            }
            // DW5XL-DEBUG PS2X_PRESENT_STATS=1: where a turn spends its time (the [present:own:slow] line below).
            using TurnClock = std::chrono::steady_clock;
            const auto partMs = [](TurnClock::time_point from, TurnClock::time_point to) {
                return std::chrono::duration<double, std::milli>(to - from).count();
            };
            const TurnClock::time_point waited = s_stats ? TurnClock::now() : TurnClock::time_point{};
            m_audioBackend.updatePcmStream();
            devHarness.step(m_eeScheduler->currentVSyncTick());
            // Issue 049 (fixed 2026-11-18 night, work log 22:53, cause 4): the keys are read in the overlays below; a
            // turn that ends before them (woken early, a game's own picture not shown) leaves its presses to the
            // next turn, or Esc, F2 and F8 pressed in it were lost.
            window.poll(!keysRead);
            keysRead = false;
            ps2_host_input::poll(m_eeScheduler->currentVSyncTick());
            const TurnClock::time_point polled = s_stats ? TurnClock::now() : TurnClock::time_point{};
            if (timedOwn && !inBetween && !paced.fresh && wokeEarly)
                continue; // woken for a picture's arrival or its hand-over time: the next turn decides
            // A fresh field is waited for until the GS side has finished it, and
            // what the GS side read back is collected in every turn, so that a read finished between two fields
            // does not wait for the next field. A renderer read at window time is read once per fresh field.
            // A turn that presents an in-between picture leaves the field's own picture alone, as today's does; so
            // does the turn of an own picture that waited for its place (v3.15: its field was taken in when it came).
            const bool fieldTurn = !inBetween && !ownTurn;
            if (fieldTurn && (paced.fresh || !latchedOnce || gs().fieldScanoutsActive()))
            {
                gs().latchHostPresentationFrame(paced.fresh ? paced.field : std::numeric_limits<uint64_t>::max(), paced.field);
                latchedOnce = true;
            }
            if (fieldTurn && paced.fresh)
                s_windowFrameField = paced.field;
            const TurnClock::time_point latched = s_stats ? TurnClock::now() : TurnClock::time_point{};
            // Issue 049 v3.2 (P2.3b): in-between pictures read out on the GS side are collected as with today's
            // window (kept, counted, saved with a dumped field). This window shows them from step 5 on.
            if (fieldTurn && (pictureGs().pictureReadsActive() || (pictureDeviceReady(1u) && pictureGs(1u).pictureReadsActive())))
                ps2x_dev::s_inBetween.collect(this, s_windowFrameField);
            // A picture that only exists in main memory (two fields put together by the CPU at 1x, the CPU
            // renderer): into s_lastFrame, and to the window, which uploads it.
            if (const uint64_t generation = gs().hostPresentationGeneration(); fieldTurn && generation != lastReadGeneration)
            {
                lastReadGeneration = generation;
                uint32_t width = 0u, height = 0u, memoryDisplayWidth = 0u, memoryDisplayHeight = 0u;
                if (gs().copyLatchedHostPresentationFrame(ps2x_dev::s_lastFrame, width, height, nullptr, nullptr, nullptr,
                                                          &memoryDisplayWidth, &memoryDisplayHeight))
                {
                    ps2x_dev::s_lastFrameW = width;
                    ps2x_dev::s_lastFrameH = height;
                    ps2x_dev::s_lastFrameRows = height;
                    lastFrameOrder = gs().hostPresentationOrder();
                    ps2x::gs::GameWindowPixels pixels;
                    pixels.rgba = ps2x_dev::s_lastFrame.data();
                    pixels.width = width;
                    pixels.height = height;
                    pixels.displayWidth = memoryDisplayWidth;
                    pixels.displayHeight = memoryDisplayHeight;
                    pixels.field = gs().hostPresentationField();
                    pixels.order = lastFrameOrder;
                    window.memoryPicture(pixels);
                }
            }
            if (timedOwn && fieldTurn)
            {
                if (paced.fresh)
                {
                    // Amendment v3.15: the field's own picture is there. It stands for the instant of the frame it
                    // shows: the start of the field it is named by (the game sends a frame's list at that field's
                    // start; the window is told of the picture when the field after it begins: measured 2026-11-15,
                    // field 3808's picture came 21.2 ms after the instant of the frame sent in field 3808). It waits
                    // for its place on the time line, and gets its turn at once when it has none or the place has
                    // passed (v3.20: it never has one; its turn is at once).
                    OwnWaiting waiting;
                    waiting.field = paced.field;
                    waiting.readyMs = dc::nowMs();
                    std::chrono::steady_clock::time_point lastStart{};
                    uint64_t lastField = 0u;
                    std::chrono::nanoseconds lastPeriod{};
                    waiting.momentMs = waiting.readyMs - fieldPeriodMs;
                    if (m_eeScheduler->lastFieldStart(lastStart, lastField, lastPeriod) && lastPeriod.count() > 0)
                    {
                        const double periodMs = static_cast<double>(lastPeriod.count()) * 1e-6;
                        waiting.momentMs = dc::toMs(lastStart) - (static_cast<double>(lastField) - static_cast<double>(paced.field)) * periodMs;
                        waiting.fieldAfterMs = waiting.momentMs + periodMs;
                    }
                    double place = 0.0;
                    waiting.onLine = dc::takeOwnPlace(paced.field, place, waiting.onGrid);
                    if (waiting.onLine)
                        waiting.placeMs = place;
                    if (waiting.onLine && place > waiting.readyMs)
                    {
                        waiting.atMs = displayGrid.follows || !(displayGrid.periodMs > 0.0)
                                           ? place : dc::instantOf(displayGrid, dc::refreshAtOrAfter(displayGrid, place));
                    }
                    ownWaiting.push_back(waiting);
                    continue; // its turn comes with its place
                }
                if (!ownWaiting.empty())
                    continue; // a turn without a new field while a picture waits for its place: that picture's turn is next
            }
            ps2x::gs::GameWindowLook look;
            look.shape = s_pictureShape.load(std::memory_order_relaxed);
            look.smooth = m_gs.getResolutionScale() > 1u; // issue 047: above 1x the picture is scaled smoothly
            look.sharpen = look.smooth && s_presentSharpen.load(std::memory_order_relaxed); // issue 047: SHARPEN, above 1x
            const TurnClock::time_point given = s_stats ? TurnClock::now() : TurnClock::time_point{};
            // The window's turn in two halves (step 4): the picture is chosen and placed, the overlays are drawn over
            // it by the code below, then the window is presented.
            ps2x::gs::GameWindowShown shown;
            bool turnDumped = false; // this turn saved a frame dump: it says nothing about what a turn takes
            if (inBetween)
            {
                // An in-between picture's turn: the queue's front, which the window holds under its number.
                shown = window.takeTimedPicture(ps2x_dev::s_inBetween.timed.front().windowPicture, look);
                if (!shown.have)
                {
                    ps2x_dev::s_inBetween.dropFront(ps2x_dev::InBetweenQueue::Dropped::WrongSize); // not the window's any more
                    continue;
                }
            }
            else
            {
                shown = window.take(paced.field, look);
                shownHave = shown.have;
                shownOrder = shown.order;
                s_windowFrameNewPicture = shown.newPicture;
                // Issue 049: a frame dump holds the picture this window frame shows, named by the field it shows.
                // The picture is read from the graphics card for it (fetchShownPicture).
                const bool fieldDumped = devHarness.dumpPresented(s_windowFrameField);
                turnDumped = fieldDumped;
                if (pictureGs().pictureReadsActive() || (pictureDeviceReady(1u) && pictureGs(1u).pictureReadsActive()))
                {
                    if (fieldDumped)
                        ps2x_dev::s_inBetween.dump(s_windowFrameField, shown.have ? shown.field : std::numeric_limits<uint64_t>::max());
                    ps2x_dev::s_inBetween.retire(s_windowFrameField);
                }
                if (ownTurn)
                {
                    // A field's own picture is shown when its moment is later than the one on screen: no timed picture
                    // covered it. Otherwise, while timed pictures cover the present (one was shown for an instant less
                    // than a field ago), it was taken (and saved if a test asked) but is not shown. Amendment v3.19
                    // (changes v3.14 point 3): its place is its stretch's end only where that is one of the grid's
                    // places; elsewhere the refresh after the grid's next place, so it stands in for a missing picture.
                    auto &queue = ps2x_dev::s_inBetween;
                    // Amendment v3.20 (replaces v3.19's G): not shown where the game said the loop draws for its frame
                    // (announced off the grid); otherwise shown when its moment is the newest. No fallback.
                    const bool hiddenByGame = showing.onLine && !showing.onGrid;
                    const bool shownNow = dc::ownShownInLoop(hiddenByGame, showing.momentMs, queue.lastMomentMs);
                    if (shownNow)
                    {
                        queue.lastMomentMs = showing.momentMs;
                        showsOwn = true;
                    }
                    else
                    {
                        queue.hiddenForStats += s_windowFrameNewPicture ? 1u : 0u;
                        // Amendment v3.16, step 3: its turn came, and a later moment is on screen already: whether
                        // the turn was in time is told as for a picture that is shown.
                        const double coveredDue = showing.atMs > 0.0 ? showing.atMs
                                                  : displayGrid.follows && showing.placeMs > 0.0 ? showing.placeMs
                                                  : showing.fieldAfterMs > 0.0 ? showing.fieldAfterMs + dc::ownEarliestMs() : 0.0;
                        if (coveredDue > 0.0)
                            dc::noteOwnShown(dc::nowMs() - coveredDue, fieldPeriodMs);
                        continue;
                    }
                }
            }
            if (shown.have)
            {
                m_pictureRect[0] = shown.x; m_pictureRect[1] = shown.y;
                m_pictureRect[2] = shown.rectWidth; m_pictureRect[3] = shown.rectHeight;
                // DW5XL-DEBUG issue 023 / 049 step 7a: PS2X_WEAVE_TRACE=1 logs the window's size and the picture's
                // rectangle whenever they change (issue 047's window-place test reads it).
                if (s_weaveTrace)
                {
                    static float s_lastRect[6] = {};
                    uint32_t screenWidth = 0u, screenHeight = 0u;
                    window.drawableSize(screenWidth, screenHeight);
                    const float rect[6] = {static_cast<float>(screenWidth), static_cast<float>(screenHeight), shown.x, shown.y,
                                           shown.rectWidth, shown.rectHeight};
                    if (std::memcmp(rect, s_lastRect, sizeof(rect)) != 0)
                    {
                        std::fprintf(stderr, "[draw:rect] tick=%llu screen=%ux%u dst=%.1f,%.1f %.1fx%.1f src=%ux%u\n",
                                     static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()), screenWidth, screenHeight,
                                     shown.x, shown.y, shown.rectWidth, shown.rectHeight, shown.width, shown.height);
                        std::memcpy(s_lastRect, rect, sizeof(rect));
                    }
                }
            }
            // The overlays, in today's order: the mouse-capture mark under the pages, the pages (and the debugger),
            // then the F2 and F8 lines and the state message over them.
            ps2_host_input::drawMouseCaptureIndicator(shown.x, shown.y, shown.rectWidth, shown.rectHeight);
            if (m_debugUiInitialized && m_debugUiDrawCallback)
                m_debugUiDrawCallback(*this, m_debugUiUserData);
            // Function keys: one table, runtime/hotkeys.h (F2 FPS, F8 build ID; F3, F4, F5, F9 in outputAndStateKeys).
            static const bool s_showFpsInit = [this]() { m_showFps.store(loadShowFpsSetting(), std::memory_order_relaxed); return true; }();
            (void)s_showFpsInit;
            if (ps2x::host::devices().keyPressed(ps2x::hotkeys::key(ps2x::hotkeys::Action::FpsOverlay)))
            {
                setShowFps(!showFps());
                ps2x::settings::saveText("show_fps", showFps() ? "on" : "off");
            }
            if (ps2x::host::devices().keyPressed(ps2x::hotkeys::key(ps2x::hotkeys::Action::BuildOverlay)))
                showBuildOverlay = !showBuildOverlay;
            outputAndStateKeys();
            keysRead = true; // the pages (Esc, the MENU), F2, F8 and the state keys have read this poll's presses
            overlayLines(shown.width, shown.height, eeScheduler().currentVSyncTick());
            const TurnClock::time_point overlaid = s_stats ? TurnClock::now() : TurnClock::time_point{};
            double handedMs = 0.0, handMs = 0.0, aimedAtMs = 0.0;
            if (inBetween || showsOwn)
            {
                handMs = dc::nowMs() - turnStartMs; // what this turn needed up to its present
                if (!turnDumped)
                    turnTimes.note(handMs, m_eeScheduler && m_eeScheduler->hostPaused());
                aimedAtMs = inBetween ? ps2x_dev::s_inBetween.timed.front().info.atMs : showing.atMs; // 0: at once
                if (aimedAtMs > 0.0 && (displayGrid.follows || realDisplay))
                {
                    // A following display: presented at its instant. A real fixed-rate display: handed over soon
                    // after the deadline before its own. Sleep close to that time, then spin.
                    const double before = displayGrid.follows ? 0.0
                                          : (inBetween ? dc::kAimBeforeDeadline : 1.0 - dc::kAimBeforeDeadline) * displayGrid.periodMs;
                    const auto due = dc::fromMs(aimedAtMs - before);
                    if (due - SmoothClock::now() > std::chrono::milliseconds(2))
                        std::this_thread::sleep_until(due - std::chrono::milliseconds(1));
                    while (SmoothClock::now() < due)
                        std::this_thread::yield();
                }
                handedMs = dc::nowMs();
            }
            window.present(shown, look);
            if (showsOwn)
            {
                // Amendment v3.15. The earliest: when the window could have handed this picture over (told of it,
                // plus what this turn needed up to its present), after the field after its frame's began. Held up:
                // presented more than a quarter field after its place (one without a place: after the earliest; so
                // on a fixed-rate display where the line runs ahead of the game's own pictures, which is no fault).
                const double presentedMs = dc::nowMs();
                if (showing.fieldAfterMs > 0.0 && !turnDumped)
                    dc::noteOwnReady(showing.readyMs + handMs - showing.fieldAfterMs);
                const double dueMs = showing.atMs > 0.0 ? showing.atMs
                                     : displayGrid.follows && showing.placeMs > 0.0 ? showing.placeMs
                                     : showing.fieldAfterMs > 0.0 ? showing.fieldAfterMs + dc::ownEarliestMs() : 0.0;
                if (dueMs > 0.0 && shown.presented)
                    dc::noteOwnShown(presentedMs - dueMs, fieldPeriodMs);
                // DW5XL-DEBUG PS2X_SMOOTH_TIMELINE=1: a field's own picture: its moment, when it was handed over, its
                // place on the time line (0: none), when the window was told of it and when the present had returned.
                // Issue 049 v3.24: also while the in-between pictures are on (an own picture whose pair decided only
                // after its turn has no word from the game, and the test's readers count every one shown).
                if (dc::logTimeline() && (showing.onLine || dc::picturesOn() ||
                                          ps2x_dev::s_inBetween.lastShownAtMs >= presentedMs - 5.0 * fieldPeriodMs))
                    std::fprintf(stderr, "[smooth:own] field=%llu moment=%.3f at=%.3f place=%.3f ready=%.3f presented=%.3f\n",
                                 static_cast<unsigned long long>(showing.field), showing.momentMs, handedMs, showing.placeMs,
                                 showing.readyMs, presentedMs);
            }
            // Issue 049, amendment v3.13: a wait for the graphics driver that ran into its limit in this turn. The
            // window has gone on by itself; here it is written down, with what is needed to find out why.
            noAnswers.clear();
            window.takeNoAnswers(noAnswers);
            for (const ps2x::gs::GameWindowNoAnswer &one : noAnswers)
            {
                ps2x::gs::NoAnswerFacts facts;
                facts.wait = one.wait;
                facts.present = one.present;
                facts.swapChain = one.swapChain;
                facts.waitedMs = one.waitedMs;
                facts.limitMs = s_windowWaitLimitMs;
                facts.renewed = one.renewed;
                facts.vsync = ps2x::host::window().vsync();
                uint32_t contentWidth = 0u, contentHeight = 0u;
                window.drawableSize(contentWidth, contentHeight);
                facts.width = static_cast<int>(contentWidth);
                facts.height = static_cast<int>(contentHeight);
                facts.kind = window.hidden() ? 3 : ps2x::host::window().fullscreen() ? 2 : ps2x::host::window().maximized() ? 1 : 0;
                facts.screen = !screenLog.known() ? -1 : screenLog.screen() == ps2x::screen_on::Screen::Off ? 0
                               : screenLog.screen() == ps2x::screen_on::Screen::On ? 1 : 2;
                facts.reports = realDisplay;
                facts.field = m_memory.gs().vsyncTick.load(std::memory_order_acquire);
                facts.paused = m_eeScheduler && m_eeScheduler->hostPaused();
                facts.ranSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - loopBegan).count();
                const std::string line = ps2x::gs::noAnswerRecord(facts);
                std::fprintf(stderr, "%s\n", line.c_str());
                appendWindowWaitRecord(line);
            }
            if ((inBetween || (showsOwn && aimedAtMs > 0.0)) && realDisplay && shown.presented)
            {
                if (!displayGrid.follows)
                {
                    aimedPresents.emplace_back(shown.present, aimedAtMs);
                    while (aimedPresents.size() > 64u)
                        aimedPresents.pop_front();
                }
                if (s_displayTrace)
                    std::fprintf(stderr, "[display:timed] present=%llu at=%.3f handed=%.3f follows=%d period=%.4f\n",
                                 static_cast<unsigned long long>(shown.present), aimedAtMs, handedMs, displayGrid.follows ? 1 : 0,
                                 displayGrid.periodMs);
            }
            if (inBetween)
            {
                // A real fixed-rate display: the window needs the picture that long before its instant (the hand-over
                // comes soon after the deadline before its own), which is part of what the head start has to cover.
                const double aimLead = realDisplay && !displayGrid.follows ? dc::kAimBeforeDeadline * displayGrid.periodMs : 0.0;
                const bool loopPicture = ps2x_dev::s_inBetween.timed.front().info.loop;
                // Amendment v3.20 (fixed 2026-11-18 evening): handed to the screen; at a number of FRAME RATE the
                // loop starts the next picture now (display_clock::loopHanded, dw5xl::smooth::loopRoom).
                if (loopPicture)
                    dc::loopHanded(ps2x_dev::s_inBetween.timed.front().info.tag);
                ps2x_dev::s_inBetween.shownFront(handedMs, handMs + aimLead);
                ++statTimed;
                if (loopPicture)
                {
                    // Amendment v3.20: the frame limiter's next step counts from this picture's slot.
                    loopLast.have = true;
                    loopLast.slotMs = loopSlotMs;
                    loopLast.atMs = aimedAtMs;
                }
            }
            const bool ownInLoop = showsOwn && timedOwn;
            if (ownInLoop)
            {
                // Amendment v3.20: a game's own picture shown (no in-between pictures for its frame): the loop's next
                // picture comes no sooner than the refresh after it.
                const double presented = dc::nowMs();
                loopLast.have = true;
                loopLast.atMs = !displayGrid.follows && displayGrid.periodMs > 0.0
                                    ? dc::instantOf(displayGrid, dc::refreshAfter(displayGrid, presented)) : presented;
                loopLast.slotMs = loopLast.atMs;
            }
            if ((ownInLoop || (!inBetween && paced.fresh)) && dc::logTimeline())
            {
                // DW5XL-DEBUG issue 049 v3.5: PS2X_SMOOTH_TIMELINE=1: a field's own picture and the refresh that shows it.
                // (Amendment v3.20, fixed 2026-11-18 evening: also an own picture shown in the loop's path; the
                // readers of F4 and E1 count these lines. As before v3.20, not for a turn that shows an in-between one.)
                const double presented = dc::nowMs();
                if (displayKnown && !displayGrid.follows)
                {
                    const int64_t refresh = dc::refreshAfter(displayGrid, presented);
                    std::fprintf(stderr, "[smooth:game] refresh=%lld at=%.3f field=%llu\n", static_cast<long long>(refresh),
                                 dc::instantOf(displayGrid, refresh), static_cast<unsigned long long>(s_windowFrameField));
                }
                else
                {
                    std::fprintf(stderr, "[smooth:game] refresh=-1 at=%.3f field=%llu\n", presented,
                                 static_cast<unsigned long long>(s_windowFrameField));
                }
            }
            const auto now = std::chrono::steady_clock::now();
            const double turnMs = std::chrono::duration<double, std::milli>(now - lastTurn).count();
            // DW5XL-DEBUG PS2X_PRESENT_STATS=1: a turn over 25 ms with its parts, in milliseconds. `before`: the
            // end of the turn before (a window picture, the stats line); `wait`: for the next field; `step`:
            // sound, the test harness, the window's events; `collect`: the wait for the field's picture on the GS
            // side and the collecting of reads; `memory`: a picture from main memory copied; `overlays`: choosing
            // the picture, a frame dump, the pages, the keys and the lines; `show`: the window presented (its own
            // parts in brackets).
            if (s_stats && turnMs > 25.0)
                std::fprintf(stderr, "[present:own:slow] field=%llu fresh=%d turn=%.1f before+wait=%.1f step=%.1f collect=%.1f memory=%.1f "
                                     "overlays=%.1f show=%.1f (acquire=%.1f draw=%.1f present=%.1f) new=%d fromMemory=%d\n",
                             static_cast<unsigned long long>(paced.field), paced.fresh ? 1 : 0, turnMs, partMs(lastTurn, waited),
                             partMs(waited, polled), partMs(polled, latched), partMs(latched, given), partMs(given, overlaid),
                             partMs(overlaid, now), shown.acquireMs, shown.drawMs, shown.presentMs, shown.newPicture ? 1 : 0,
                             shown.fromMemory ? 1 : 0);
            lastTurn = now;
            hudNumbers(static_cast<float>(turnMs), eeScheduler().currentVSyncTick());
            // DW5XL-DEBUG issue 023 / 049 step 7a: PS2X_WEAVE_TRACE=1, the lines the raylib window wrote for its
            // pictures until step 7, so that the tests that follow the window's pictures read the same here. For
            // every new picture this window has shown: its fingerprints and row profile ([upload:hash],
            // [upload:rows]; columns from PS2X_WEAVE_TRACE_COLS). For one taken on the graphics card also the line
            // of a window picture, [weave:out] with kind=card and the field it was made for (the renderer writes
            // that line itself for a picture it read back into main memory, which is how every picture reached
            // the raylib window). The picture is read from the card for it, after the present; the lines are made on
            // the log helper from a copy. Never for timing: a read waits for the card.
            if (s_weaveTrace && !inBetween && shown.have && shown.newPicture)
            {
                ps2x_dev::fetchShownPicture();
                const uint32_t traceWidth = ps2x_dev::s_lastFrameW, traceHeight = ps2x_dev::s_lastFrameH;
                const size_t stride = ps2x_dev::s_lastFrame.size() / std::max<size_t>(1u, ps2x_dev::s_lastFrameRows);
                if (traceWidth != 0u && traceHeight != 0u && stride >= static_cast<size_t>(traceWidth) * 4u &&
                    ps2x_dev::s_lastFrame.size() >= stride * traceHeight)
                {
                    static const std::pair<uint32_t, uint32_t> s_cols = ps2x::picture_trace::columns(std::getenv("PS2X_WEAVE_TRACE_COLS"));
                    std::vector<uint8_t> copy(ps2x_dev::s_lastFrame.begin(),
                                              ps2x_dev::s_lastFrame.begin() + static_cast<std::ptrdiff_t>(stride * traceHeight));
                    const size_t copyBytes = copy.size();
                    ps2x::stdio_pump::postDeferred([pixels = std::move(copy), stride, w = traceWidth, h = traceHeight, cols = s_cols,
                                                    windowField = s_windowFrameField, field = shown.field, card = !shown.fromMemory]
                    {
                        namespace trace = ps2x::picture_trace;
                        const std::string rows = trace::rowProfile(pixels.data(), stride, w, h, cols.first, cols.second);
                        std::fprintf(stderr, "[upload:hash] tick=%llu all=%016llx top=%016llx bottom=%016llx h=%u\n",
                                     static_cast<unsigned long long>(windowField),
                                     static_cast<unsigned long long>(trace::fingerprint(pixels.data(), stride, w, 0u, h)),
                                     static_cast<unsigned long long>(trace::fingerprint(pixels.data(), stride, w, 0u, h / 2u)),
                                     static_cast<unsigned long long>(trace::fingerprint(pixels.data(), stride, w, h / 2u, h)), h);
                        std::fprintf(stderr, "[upload:rows] tick=%llu w=%u h=%u %s\n", static_cast<unsigned long long>(windowField), w, h,
                                     rows.c_str());
                        if (card)
                            std::fprintf(stderr, "[weave:out] tick=%llu odd=%d kind=card h=%u %s target=-1\n",
                                         static_cast<unsigned long long>(field), static_cast<int>(field & 1ull), h, rows.c_str());
                    }, copyBytes);
                }
            }
            // DW5XL-DEBUG issue 023 3S: PS2X_WINDOW_SHOT=<field>:<path.png>: what the window
            // shows on the first frame at or after that field, drawn once more into a picture of the window's size
            // and saved (the frame dumps hold only the game picture, at its own size).
            {
                static uint64_t s_shotTick = 0; static std::string s_shotPath; static bool s_shotInit = false;
                if (!s_shotInit) {
                    s_shotInit = true;
                    if (const char *v = std::getenv("PS2X_WINDOW_SHOT"); v && std::strchr(v, ':')) {
                        s_shotTick = std::strtoull(v, nullptr, 10); s_shotPath = std::strchr(v, ':') + 1;
                    }
                }
                if (!m_windowShotRequest.empty() && s_shotPath.empty()) { s_shotPath = m_windowShotRequest; s_shotTick = 0; m_windowShotRequest.clear(); }
                if (const uint64_t fieldNow = eeScheduler().currentVSyncTick(); !s_shotPath.empty() && fieldNow >= s_shotTick) {
                    std::vector<uint8_t> rgba;
                    uint32_t shotWidth = 0u, shotHeight = 0u;
                    bool saved = false;
                    if (window.picture(look, rgba, shotWidth, shotHeight)) {
                        ::Image shot{rgba.data(), static_cast<int>(shotWidth), static_cast<int>(shotHeight), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                        saved = ExportImage(shot, s_shotPath.c_str());
                    }
                    std::fprintf(stderr, "[window:shot] field %llu (the picture of field %llu) -> %s%s\n", static_cast<unsigned long long>(fieldNow),
                                 static_cast<unsigned long long>(shown.field), s_shotPath.c_str(), saved ? "" : " (not saved)");
                    // DW5XL-DEBUG issue 049 (criterion 9b at 4x) PS2X_WINDOW_SHOT_PARTS=1: with every window picture
                    // its parts, beside it: <picture>.frame.png, the game's picture the window shows, as a frame dump
                    // holds it; .picture.png, that picture alone as the window draws it; .black.png and .white.png,
                    // what the port draws over it, over black and over white. A test works the window picture out
                    // from the first and judges the window by it.
                    static const bool s_shotParts = [] { const char *v = std::getenv("PS2X_WINDOW_SHOT_PARTS"); return v && *v && *v != '0'; }();
                    if (s_shotParts && saved)
                    {
                        const std::string stem = s_shotPath.size() > 4u && s_shotPath.compare(s_shotPath.size() - 4u, 4u, ".png") == 0
                                                     ? s_shotPath.substr(0, s_shotPath.size() - 4u) : s_shotPath;
                        std::string made = ps2x_dev::writePng(stem + ".frame.png") ? " frame" : "";
                        const std::pair<ps2x::gs::WindowPicturePart, const char *> parts[] = {
                            {ps2x::gs::WindowPicturePart::Picture, "picture"},
                            {ps2x::gs::WindowPicturePart::PagesOnBlack, "black"},
                            {ps2x::gs::WindowPicturePart::PagesOnWhite, "white"}};
                        for (const auto &[part, name] : parts)
                        {
                            if (!window.picture(look, rgba, shotWidth, shotHeight, part))
                                continue;
                            ::Image image{rgba.data(), static_cast<int>(shotWidth), static_cast<int>(shotHeight), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                            if (ExportImage(image, (stem + "." + name + ".png").c_str()))
                                made += std::string(" ") + name;
                        }
                        std::fprintf(stderr, "[window:shot] parts of the picture of field %llu saved:%s\n",
                                     static_cast<unsigned long long>(shown.field), made.empty() ? " none" : made.c_str());
                    }
                    s_shotPath.clear();
                }
            }
            // The control file's `hostshot`: the window as it was just presented, overlays included.
            if (!devHarness.hostShots.empty())
            {
                std::vector<uint8_t> rgba;
                uint32_t shotWidth = 0u, shotHeight = 0u;
                const bool have = window.picture(look, rgba, shotWidth, shotHeight);
                for (const std::string &path : devHarness.hostShots)
                {
                    ::Image shot{rgba.data(), static_cast<int>(shotWidth), static_cast<int>(shotHeight), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                    const bool ok = have && ExportImage(shot, path.c_str());
                    const auto indicator = ps2_host_input::mouseCaptureIndicator();
                    std::cerr << "[dev] hostshot " << path << (ok ? " ok" : " FAILED")
                              << " mouse=" << indicator.captured << " alpha=" << indicator.alpha << std::endl;
                }
                devHarness.hostShots.clear();
            }
            // DW5XL-DEBUG PS2X_PRESENT_STATS=1: one line a second ([present:own]):
            // window frames, the game's new pictures shown, of them the ones that came from main memory (uploaded),
            // reads the renderer copied into main memory, shown pictures read from the graphics card on request
            // (a frame dump, a saved state's picture), frames that could not be presented. `slow` and `maxMs` are
            // taken from one turn's end to the next, as the [hud] frame time is; today's [present:stats] reads its
            // clock at a turn's start, before the wait for the field's picture, so its `slow` does not count that
            // wait and the two are not one measure (issue 049 work log, part 6).
            hudShownPictures += shown.newPicture ? 1u : 0u; // issue 049 v3.18: the FPS line's pictures a second
            if (s_stats)
            {
                ++statFrames;
                statNew += shown.newPicture ? 1u : 0u;
                statFailed += shown.presented ? 0u : 1u;
                statSlow += turnMs > 25.0 ? 1u : 0u;
                statMaxMs = std::max(statMaxMs, turnMs);
                statFromMemory += shown.newPicture && shown.fromMemory ? 1u : 0u;
                if (now - statsSince >= std::chrono::seconds(1))
                {
                    std::fprintf(stderr, "[present:own] tick=%llu frames=%llu newPictures=%llu fromMemory=%llu readsCopied=%llu fetched=%llu notPresented=%llu slow=%llu maxMs=%.1f inBetween=%llu\n",
                                 static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()),
                                 static_cast<unsigned long long>(statFrames), static_cast<unsigned long long>(statNew),
                                 static_cast<unsigned long long>(statFromMemory),
                                 static_cast<unsigned long long>(g_dw5xlReadsCopied.exchange(0u)),
                                 static_cast<unsigned long long>(statFetched),
                                 static_cast<unsigned long long>(statFailed), static_cast<unsigned long long>(statSlow), statMaxMs,
                                 static_cast<unsigned long long>(statTimed));
                    statFrames = statNew = statFailed = statSlow = statFromMemory = statFetched = statTimed = 0u;
                    statMaxMs = 0.0;
                    statsSince = now;
                }
            }
            if (window.closeAsked())
            {
                RUNTIME_LOG("[run] window close requested, breaking out of loop");
                requestStop();
                break;
            }
        }
        ps2x_dev::s_fetchShownPicture = nullptr; // it refers to this block's variables
        if (timedOwn)
        {
            setPictureReadSubmitted({});
            window.onTimedFinished({});
            window.watchFields(false);
            ps2x_dev::s_inBetween.dropWindowPicture = nullptr;
            window.attachTimedPictures(nullptr);
        }
        if (realDisplay)
        {
            window.askShownReports(false);
            dc::withdraw();
        }
    }
#endif
    keepScreenOn(true); // issue 067: the game is closing, the screen is the system's again
    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    // The EE is gone: let the device worker finish queued GS work, then stop it.
    ps2x::device::detach(m_memory);
    GSTrace::shutdown();

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
#ifdef PS2X_HAS_GAME_WINDOW
    ps2x::host::setDevices(nullptr);
    ps2x::host::setWindow(nullptr);
    s_gameWindow.reset();
#endif

    RUNTIME_LOG("[run] exiting loop");
}

