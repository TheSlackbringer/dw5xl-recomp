#ifndef PS2_RUNTIME_H
#define PS2_RUNTIME_H

#include <cstddef>
#include <cstring>
#include <cstdint>
#include <vector>
#include <string>
#include <string_view>
#include <bitset>
#include <functional>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX instructions
#include <smmintrin.h> // For SSE4.1 instructions
#endif
#include <atomic>
#include <chrono>
#include <array>
#include <mutex>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "ps2_log.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_audio.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_rom_device.h"
#include "runtime/ps2_vfs.h"
#include "ps2x/iop/iop_types.h"
#include "ps2x/iop/spu2_sound.h"

namespace ps2x::iop
{
    class IopSubsystem;
}

class PS2IopHostAdapter;
class PS2IopTransport;
class EeScheduler;
struct EeEvent;

enum PS2Exception
{
    EXCEPTION_TLB_REFILL = 0x02,          // TLB refill/load exception
    EXCEPTION_ADDRESS_ERROR_LOAD = 0x04,  // Address error on load
    EXCEPTION_ADDRESS_ERROR_STORE = 0x05, // Address error on store
    EXCEPTION_SYSCALL = 0x08,             // SYSCALL instruction
    EXCEPTION_BREAKPOINT = 0x09,          // BREAK instruction
    EXCEPTION_RESERVED_INSTRUCTION = 0x0A,
    EXCEPTION_INTEGER_OVERFLOW = 0x0C, // From MIPS spec
    EXCEPTION_TRAP = 0x0D,             // Trap instruction condition met
};

// PS2 CPU context (R5900)
struct alignas(16) R5900Context
{
    // General Purpose Registers (128-bit)
    __m128i r[32]; // Main registers

    // Control registers
    uint32_t pc;         // Program counter
    uint64_t insn_count; // Instruction counter
    uint64_t hi, lo;     // HI/LO registers for mult/div results
    uint64_t hi1, lo1;   // Secondary HI/LO registers for MULT1/DIV1
    uint32_t sa;         // Shift amount register

    // VU0 registers (when used in macro mode)
    __m128 vu0_vf[32];        // VU0 vector float registers
    uint16_t vi[16];          // VU0 vector integer registers
    float vu0_q;              // VU0 Q register (quotient)
    float vu0_p;              // VU0 P register (EFU result)
    float vu0_i;              // VU0 I register (integer value)
    __m128 vu0_r;             // VU0 R register
    __m128 vu0_acc;           // VU0 ACC accumulator register
    uint16_t vu0_status;      // VU0 status register
    uint32_t vu0_mac_flags;   // VU0 MAC flags
    uint32_t vu0_clip_flags;  // VU0 clipping flags
    uint32_t vu0_clip_flags2; // VU0 clipping flags
    uint32_t vu0_cmsar0;      // VU0 microprogram start address
    uint32_t vu0_cmsar1;      // VU0 microprogram start address
    uint32_t vu0_cmsar2;      // VU0 microprogram start address
    uint32_t vu0_cmsar3;      // VU0 microprogram start address
    uint32_t vu0_vpu_stat;
    uint32_t vu0_vpu_stat2; // extra VPU status (used by CR_VPU_STAT2)
    uint32_t vu0_vpu_stat3; // extra VPU status 3
    uint32_t vu0_vpu_stat4; // extra VPU status 4
    uint32_t vu0_tpc;       // TPC (VU0 PC)
    uint32_t vu0_tpc2;      // second TPC
    uint32_t vu0_fbrst;     // VIF/VU reset register
    uint32_t vu0_fbrst2;    // FBRST2
    uint32_t vu0_fbrst3;    // FBRST3
    uint32_t vu0_fbrst4;    // FBRST4
    uint32_t vu0_itop;
    uint32_t vu0_top;
    uint32_t vu0_info;
    uint32_t vu0_xitop; // VU0 XITOP - input ITOP for VIF/VU sync
    uint32_t vu0_pc;

    float vu0_cf[4]; // VU0 FMAC control floating-point registers

    // COP0 System control registers
    uint32_t cop0_index;
    uint32_t cop0_random;
    uint32_t cop0_entrylo0;
    uint32_t cop0_entrylo1;
    uint32_t cop0_context;
    uint32_t cop0_pagemask;
    uint32_t cop0_wired;
    uint32_t cop0_badvaddr;
    uint32_t cop0_count;
    uint32_t cop0_entryhi;
    uint32_t cop0_compare;
    uint32_t cop0_status;
    uint32_t cop0_cause;
    uint32_t cop0_epc;
    uint32_t cop0_prid;
    uint32_t cop0_config;
    uint32_t cop0_badpaddr;
    uint32_t cop0_debug;
    uint32_t cop0_perf;
    uint32_t cop0_taglo;
    uint32_t cop0_taghi;
    uint32_t cop0_errorepc;

    // LL/SC reservation state (not part of COP0 Status bits).
    uint32_t llbit;
    uint32_t lladdr;

    // Delay slot state tracking
    bool in_delay_slot;
    uint32_t branch_pc;

    // COP2 control registers (VU0 integer + control)
    uint32_t cop2_ccr[32];

    // FPU registers (COP1)
    float f[32];
    float f_acc;    // FPU accumulator
    uint32_t fcr31; // Control/status register

    R5900Context()
    {
        std::memset(this, 0, sizeof(*this));

        // Initialize VU0 registers
        vu0_q = 1.0f; // Q register usually initialized to 1.0

        // Reset COP0 registers
        cop0_random = 47; // Start at maximum value
        // Status as the EE kernel leaves it at handoff. IE (bit 0) and EIE
        // (bit 16) are separate enables and guest code reads both; libkernel's
        // StartThread refuses to run while IE is clear.
        cop0_status = 0x00010001; // EIE | IE
        cop0_prid = 0x00002e20; // CPU ID for R5900

        in_delay_slot = false;
        branch_pc = 0;
    }

    void dump() const
    {
        std::ios_base::fmtflags flags = std::cout.flags();
        std::cout << std::hex << std::setfill('0');
        std::cout << "--- R5900 Context Dump ---\n";
        std::cout << "PC: 0x" << std::setw(8) << pc << "\n";
        std::cout << "HI: 0x" << std::setw(8) << hi << " LO: 0x" << std::setw(8) << lo << "\n";
        std::cout << "HI1:0x" << std::setw(8) << hi1 << " LO1:0x" << std::setw(8) << lo1 << "\n";
        std::cout << "SA: 0x" << std::setw(8) << sa << "\n";
        for (int i = 0; i < 32; ++i)
        {
            std::cout << "R" << std::setw(2) << std::dec << i << ": 0x" << std::hex
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 3))
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 2)) << "_"
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 1))
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 0)) << "\n";
        }
        std::cout << "Status: 0x" << std::setw(8) << cop0_status
                  << " Cause: 0x" << std::setw(8) << cop0_cause
                  << " EPC: 0x" << std::setw(8) << cop0_epc << "\n";
        std::cout << "--- End Context Dump ---\n";
        std::cout.flags(flags); // Restore format flags
    }

    ~R5900Context() = default;
};

inline uint32_t getRegU32(const R5900Context *ctx, int reg)
{
    // Check if reg is valid (0-31)
    if (reg < 0 || reg > 31)
        return 0;
    if (reg == 0)
        return 0;
    return static_cast<uint32_t>(_mm_extract_epi32(ctx->r[reg], 0));
}

inline void setReturnU32(R5900Context *ctx, uint32_t value)
{
    // R5900 sign-extends 32-bit results into 64-bit GPR, even for unsigned values.
    ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(value))); // $v0
}

inline void setReturnS32(R5900Context *ctx, int32_t value)
{
    // Signed 32-bit return should be sign-extended when observed as 64-bit.
    ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(value)); // $v0
}

inline void setReturnU64(R5900Context *ctx, uint64_t value)
{
    // Keep both conventions: full 64-bit value in $v0 and high 32-bit in $v1.
    ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    ctx->r[3] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<uint32_t>(value >> 32)));
}

inline constexpr uint32_t PS2_PATH_WATCH_ADDR = 0x01EFFFA0u;
inline constexpr uint32_t PS2_PATH_WATCH_BYTES = 0x200u;

inline uint32_t ps2PathWatchPhysAddr()
{
    return PS2_PATH_WATCH_ADDR & PS2_RAM_MASK;
}

inline uint8_t ps2PathWatchExtractByteFromWrite(uint32_t writeAddr, uint32_t watchAddr, uint64_t valueLo, uint64_t valueHi)
{
    const uint32_t byteIndex = watchAddr - writeAddr;
    if (byteIndex < 8u)
    {
        return static_cast<uint8_t>((valueLo >> (byteIndex * 8u)) & 0xFFu);
    }
    return static_cast<uint8_t>((valueHi >> ((byteIndex - 8u) * 8u)) & 0xFFu);
}

inline void ps2TraceGuestWrite(uint8_t *rdram,
                               uint32_t guestAddr,
                               uint32_t size,
                               uint64_t valueLo,
                               uint64_t valueHi,
                               const char *op,
                               const R5900Context *ctx)
{
    (void)rdram;
    (void)guestAddr;
    (void)size;
    (void)valueLo;
    (void)valueHi;
    (void)op;
    (void)ctx;
    // TODO we dont need this anymore so on next release it will be deleted
}

inline void ps2TraceGuestRangeWrite(uint8_t *rdram,
                                    uint32_t guestAddr,
                                    uint32_t size,
                                    const char *op,
                                    const R5900Context *ctx)
{
    (void)rdram;
    (void)guestAddr;
    (void)size;
    (void)op;
    (void)ctx;
    // TODO we dont need this anymore so on next release it will be deleted
}

class PS2Runtime;
namespace ps2x { class StateArchive; } // DW5XL (issue 027): runtime/state_archive.h
namespace ps2x { class PictureDevice; } // DW5XL (issue 049 v3.7): runtime/ps2_picture_device.h

// Generated module metadata and entries have static lifetime. Registration does
// not activate a module; the game-specific loader validates loaded bytes first.
struct RecompiledModuleEntry
{
    uint32_t address;
    void (*function)(uint8_t *, R5900Context *, PS2Runtime *);
};

struct RecompiledModule
{
    const char *identity;
    uint32_t guestBase;
    uint32_t fileSize;
    const RecompiledModuleEntry *entries;
    size_t entryCount;
};

struct RecompiledCodeWord { uint32_t address, word; };
struct RecompiledCodeImage
{
    RecompiledModule module;
    const RecompiledCodeWord *words;
    size_t wordCount;
};
// Generated metadata has static lifetime; each runtime validates and owns its registration state.
class RecompiledCodeImageRegistration
{
public:
    explicit RecompiledCodeImageRegistration(const RecompiledCodeImage &image);
};

class PS2Runtime
{
public:
    struct IoPaths
    {
        std::filesystem::path elfPath;
        std::filesystem::path elfDirectory;
        std::filesystem::path hostRoot;
        std::filesystem::path cdRoot;
        std::filesystem::path mcRoot;
        std::filesystem::path cdImage;
    };

    PS2Runtime();
    ~PS2Runtime();

    bool initialize(const char *title = "PS2 Game");
    bool syncCoreSubsystems();
    bool loadELF(const std::string &elfPath);
    void run();

    [[nodiscard]] ps2x::iop::ModuleLoadResult loadIopModule(std::string_view path, const void *arguments = nullptr, uint32_t argumentSize = 0);
    [[nodiscard]] ps2x::iop::ModuleLoadResult loadIopModuleBuffer(uint32_t guestAddress, const void *arguments = nullptr, uint32_t argumentSize = 0);
    [[nodiscard]] bool stopIopModule(int32_t moduleId, int32_t *result = nullptr);
    [[nodiscard]] ps2x::iop::DebugSnapshot iopDebugSnapshot() const;
    uint32_t allocateIopMemory(uint32_t size, uint32_t alignment = 16u);
    bool freeIopMemory(uint32_t address);
    bool readIopMemory(uint32_t address, void *destination, size_t size) const;
    bool writeIopMemory(uint32_t address, const void *source, size_t size);
    bool zeroIopMemory(uint32_t address, size_t size);
    bool isIopMemoryRange(uint32_t address, size_t size) const;

    using DebugUiCallback = void (*)(PS2Runtime &runtime, void *userData);
    void setDebugUiCallbacks(DebugUiCallback initCallback,
                             DebugUiCallback drawCallback,
                             DebugUiCallback shutdownCallback,
                             void *userData);

    using RecompiledFunction = void (*)(uint8_t *, R5900Context *, PS2Runtime *);

    enum class GuestBranchKind
    {
        DirectJump,
        DirectCall,
        IndirectJump,
        IndirectCall,
        Return,
    };

    enum class MissingFunctionPolicy : uint32_t
    {
        // Strict mode for tests/CI: log the bad target and request the runtime to stop.
        Stop = 0,

        // Debug mode: log once, leave ctx->pc on the bad target, and let the caller unwind.
        ContinueToTarget = 1,

        // Debug mode: same as ContinueToTarget, but triggers a debugger break once on MSVC.
        BreakOnce = 2,

        // Escape hatch only: skip missing calls by returning to fallthrough (it can hide guest bugs)
        SkipCallDebug = 3,
    };

    // Mutations execute on the EE executor (or before it starts). Descriptors
    // and their entry arrays must remain immutable for the runtime's lifetime.
    bool registerCompiledModule(const RecompiledModule &module);
    bool registerCompiledCodeImage(const RecompiledCodeImage &image);
    bool activateCompiledModule(std::string_view identity);
    void deactivateCompiledModule();
    const RecompiledModule *activeCompiledModule() const { return m_activeCompiledModule; }
    uint64_t compiledModuleGeneration() const { return m_compiledModuleGeneration; }

    bool replaceFunction(uint32_t address, RecompiledFunction func);
    // TODO remove this later need to update all tests
    bool registerFunction(uint32_t address, RecompiledFunction func);
    RecompiledFunction lookupFunction(uint32_t address);
    bool hasFunction(uint32_t address) const;
    bool dispatchGuestBranch(uint8_t *rdram,
                             R5900Context *ctx,
                             uint32_t targetPc,
                             uint32_t sourcePc,
                             uint32_t fallthroughPc,
                             GuestBranchKind kind,
                             const char *debugName);
    void reportMissingFunction(uint8_t *rdram,
                               R5900Context *ctx,
                               uint32_t targetPc,
                               uint32_t sourcePc,
                               GuestBranchKind kind,
                               const char *debugName);
    void setMissingFunctionPolicy(MissingFunctionPolicy policy);
    MissingFunctionPolicy missingFunctionPolicy() const;
    void resetMissingFunctionReportOnce();

    static const IoPaths &getIoPaths();
    static void setIoPaths(const IoPaths &paths);
    static void configureIoPathsFromElf(const std::string &elfPath);

    void SignalException(R5900Context *ctx, PS2Exception exception);

    void executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address);
    void vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address);

public:
    void handleSyscall(uint8_t *rdram, R5900Context *ctx);
    void handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId);
    void handleBreak(uint8_t *rdram, R5900Context *ctx);

    void handleTrap(uint8_t *rdram, R5900Context *ctx);
    void handleTLBR(uint8_t *rdram, R5900Context *ctx);
    void handleTLBWI(uint8_t *rdram, R5900Context *ctx);
    void handleTLBWR(uint8_t *rdram, R5900Context *ctx);
    void handleTLBP(uint8_t *rdram, R5900Context *ctx);
    void clearLLBit(R5900Context *ctx);
    void configureGuestHeap(uint32_t guestBase, uint32_t guestLimit = PS2_RAM_SIZE);
    uint32_t guestMalloc(uint32_t size, uint32_t alignment = 16u);
    uint32_t guestCalloc(uint32_t count, uint32_t size, uint32_t alignment = 16u);
    uint32_t guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment = 16u);
    void guestFree(uint32_t guestAddr);
    uint32_t guestHeapBase() const;
    uint32_t guestHeapEnd() const;
    uint32_t guestHeapLimit() const;
    uint32_t reserveAsyncCallbackStack(uint32_t size, uint32_t alignment = 16u);

    void drainCompletedDmacHandlers(uint8_t *rdram);

    void requestStop();
    bool isStopRequested() const;

    // Build ID (e.g. git describe) shown by the F8 overlay with the game tick (issue 012).
    void setBuildId(std::string id) { m_buildId = std::move(id); }

    // DW5XL (issue 027): save states (src/lib/ps2_save_state.cpp). Carried out by the EE scheduler at a quiet point,
    // on the executor. A state from another build or format is refused before anything changes.
    // retry: the drain at the start made new work (device completions, events); the scheduler keeps the request and
    // tries again at its next quiet point.
    // backup (a load only): the running game is saved there first, once the state has passed its checks.
    bool performStateRequest(bool save, const std::string &path, bool &retry, const std::string &backup = {});
    // Issue 009 v4.8 (executor): the VIF1/VU1/GIF device finishes what it was given and the renderer flushes (the
    // scheduler's stopping point and the state request).
    void drainDeviceWork();
    // Issue 027 v3: a short message about a save or load, shown in the window for a few seconds (any thread).
    void showStateMessage(std::string text);
    std::string stateMessage() const; // empty once it has been shown long enough
    uint64_t stateMessageCount() const;      // messages so far (027 v4: the states menu waits for its request's)
    std::string lastStateMessage() const;    // the latest message, however old
    // States loaded so far: a load jumps the field number, so rate counters (PS2X_STATS, the F2 numbers) restart.
    uint64_t stateLoadCount() const { return m_stateLoads.load(std::memory_order_acquire); }
    // Issue 027 v4: the player's states folder: states/ next to the game's executable (PS2X_STATE_DIR in tests, so
    // they never touch the player's states).
    static std::filesystem::path stateDirectory();
    // Window thread: a save (or a load with a backup) asked from the window, with a small picture (256x224) of the
    // game as it is now; the picture is written next to the state it belongs to (<name>.png) once that is saved.
    void requestStateWithPicture(bool save, const std::string &path, const std::string &backup = {});
    // Window thread, every frame: writes the pictures of the states saved since the last call.
    void writeSavedStatePictures();
    // Components outside the runtime (the app's overlays, IPU decoder, pad bridge, ...) add their state here; they
    // are saved and loaded in registration order, each under its own section tag.
    using StateHook = std::function<void(ps2x::StateArchive &)>;
    void registerStateHook(std::string name, StateHook hook);
    // Issue 027 v6: a component whose state hook can refuse a save registers the same check here (the reason, or
    // nullptr), so a save or load is refused before anything is written. stateBlocker() asks the stubs and these.
    using StateBlocker = std::function<const char *()>;
    void registerStateBlocker(StateBlocker blocker);
    [[nodiscard]] std::string stateBlocker() const;

    EeScheduler &eeScheduler();
    const EeScheduler &eeScheduler() const;
    void postEeEvent(EeEvent event);
    bool eeCheckpointDue(uint32_t cycles = 32u) noexcept;
    [[noreturn]] void eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc);

    struct EeExitHandlerRegistration
    {
        uint32_t function = 0;
        uint32_t argument = 0;
    };
    void addEeExitHandler(int threadId, uint32_t function, uint32_t argument);
    std::vector<EeExitHandlerRegistration> takeEeExitHandlers(int threadId);
    void removeEeExitHandlers(int threadId);
    bool findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const;
    void setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler);
    void initializeEeKernelState(uint8_t *rdram);

    uint8_t Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint16_t Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint32_t Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint64_t Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    __m128i Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);

    void Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value);
    void Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value);
    void Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value);
    void Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value);
    void Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value);
    void kickGifDmaChainFromMMIO(uint8_t *rdram,
                                 R5900Context *ctx,
                                 uint32_t dPcrValue,
                                 uint32_t dStatValue,
                                 uint32_t tadr,
                                 uint32_t chcr);

    static inline bool isSpecialAddress(uint32_t addr)
    {
        return Ps2IsSpecialAddress(addr);
    }

public:
    inline R5900Context &cpu() { return m_cpuContext; }
    inline const R5900Context &cpu() const { return m_cpuContext; }

    inline PS2Memory &memory() { return m_memory; }
    inline const PS2Memory &memory() const { return m_memory; }

    // Issue 023 3S: where the game picture was last drawn in the window (x, y, width, height in window pixels).
    // Issue 023 3S: pauses the whole guest for a host screen (window thread): EE held, IOP clock and audio stopped.
    // Issue 009 v4.7: audio stops at once; the IOP clock when the EE holds (at a quiet point).
    void setHostPaused(bool paused);
    // Issue 023 3S: SPU2 key-ons with their samples while wanted() is true (set once, before the game runs; both are
    // called on the game's thread).
    using Spu2KeyOnObserver = std::function<void(const ps2x::iop::Spu2KeyOn &)>;
    void setSpu2KeyOnObserver(std::function<bool()> wanted, Spu2KeyOnObserver observer)
    {
        m_spu2KeyOnWanted = std::move(wanted);
        m_spu2KeyOnObserver = std::move(observer);
    }
    bool spu2KeyOnWanted() const { return m_spu2KeyOnWanted && m_spu2KeyOnObserver && m_spu2KeyOnWanted(); }
    const Spu2KeyOnObserver &spu2KeyOnObserver() const { return m_spu2KeyOnObserver; }
    // Issue 023 3S: the frame rate overlay (F2, PC SETTINGS "SHOW FPS"); the caller saves the setting.
    bool showFps() const { return m_showFps.load(std::memory_order_relaxed); }
    void setShowFps(bool on) { m_showFps.store(on, std::memory_order_relaxed); }
    uint64_t hostPausedNanoseconds(uint64_t steadyNowNs) const;   // total paused time up to now (IOP clock)
    // DW5XL-DEBUG issue 023 3S (window thread): save the whole window, overlays included, at the end of this frame.
    void requestWindowShot(const std::string &path) { m_windowShotRequest = path; }
    // DW5XL issue 047: the game picture's shape in the window, width / height; 0 = the picture's own display size.
    void setPictureShape(float widthOverHeight);
    // DW5XL issue 047: sharpen the picture as the window draws it, above 1x.
    void setPresentSharpen(bool on);
    bool presentSharpen() const;
    void pictureRect(float &x, float &y, float &w, float &h) const { x = m_pictureRect[0]; y = m_pictureRect[1]; w = m_pictureRect[2]; h = m_pictureRect[3]; }
    inline GS &gs() { return m_gs; }
    inline const GS &gs() const { return m_gs; }
    // Issue 049 (fact-finding 2026-11-11): extra pictures on a GS memory of their own (the same renderer and
    // graphics device as the game's GS; GS::initAsSecondMemory), so that nothing of them is drawn on the game's GS.
    // pictureGs(): that GS once it exists, else the game's (any thread).
    // syncPictureGs() (GS side, in stream order): makes it on first use and copies into it the pages that changed
    // on either side since the last call (`everything`: all pages), with palette and registers. False when the
    // renderer has no second memory. `pages`: how many were copied. `differ` (when not null): the two single-rate
    // memories are compared afterwards, and it gets the number of pages that differ.
    inline GS &pictureGs()
    {
        GS *picture = m_pictureGsPtr.load(std::memory_order_acquire);
        return picture ? *picture : m_gs;
    }
    // Amendment v3.22 (M4): the picture GS of pictures' device `index` (each device has one; the second hands its
    // pictures to the first's hand-over, so the window takes them from one place). The first where there is no other.
    inline GS &pictureGs(size_t index)
    {
        if (index == 1u)
            if (GS *second = m_pictureGs2Ptr.load(std::memory_order_acquire))
                return *second;
        return pictureGs();
    }
    // Whether device `index` may be given pictures: the first always; the second once its picture GS exists.
    inline bool pictureDeviceReady(size_t index) const
    {
        return index == 0u || m_pictureGs2Ptr.load(std::memory_order_acquire) != nullptr;
    }
    // Amendment v3.25 (M4): whether a frame's pictures are drawn on the frame's picture memory, whichever device made
    // them (the default: one device, or two with the pictures' own renderer), rather than on the device's own memory
    // (v3.22's parked path: two devices with PS2X_SMOOTH_OWN_RENDERER=0).
    bool picturesByFrameMemory();
    bool syncPictureGs(bool everything, uint32_t *pages = nullptr, uint32_t *differ = nullptr);
    // Amendment v3.25.1: the second picture memory (GS side, in stream order), made at a frame start (the first at
    // which FRAME RATE is UNLOCKED), not at a battle frame's page copy; the first is made before it if it is not yet.
    // False when it cannot be made.
    bool makeSecondPictureMemory();
    // Issue 049, amendment v3.25 (approved 2026-11-22), M2: at UNLOCKED the pictures of a frame are drawn on a picture
    // memory of the frame's own, two by turns (memory 0: the first picture GS, 1: the second, made on first use and
    // handing its pictures to the first's hand-over). syncPictureGsFor (GS side, in stream order, at the frame's
    // opening) notes the frame's memory and copies into it the pages `choose` picks from the game's pages written
    // since the last copy (taken once a frame, whichever memory it is for) and the memory's own written pages.
    // False when the memory cannot be made (the frame's packets are then dropped). `pages`, `differ`: as above.
    using PictureGsPages = std::bitset<512>;
    using PictureGsChoose = std::function<PictureGsPages(const PictureGsPages &game, const PictureGsPages &own)>;
    bool syncPictureGsFor(uint64_t frame, unsigned memory, const PictureGsChoose &choose, uint32_t *pages = nullptr,
                          uint32_t *differ = nullptr);
    // The picture GS a frame's pictures are drawn on: the memory noted at its opening by syncPictureGsFor, else that
    // of pictures' device `device` (as before v3.25). Null where that memory does not exist. Any thread.
    GS *pictureGsForFrame(uint64_t frame, size_t device = 0u);
    // Amendment v3.25 (M3): the memory a frame's pictures are drawn on, noted at the frame's end before any of its
    // pictures is handed over (0 or 1; by turns at UNLOCKED). The pictures' device's packets go to that memory's
    // reader. Any thread.
    void notePictureFrameMemory(uint64_t frame, unsigned memory);
    unsigned pictureMemoryOfFrame(uint64_t frame) const;
    // Issue 049 (amendment v3.7, changes 2 and 3): the pictures' own VIF1/VU1 device, on a thread of its own
    // (runtime/ps2_picture_device.h). Made on first use, before the game runs; the GS thread reads its packets into
    // the picture GS between the game's own (GifArbiter's side stream).
    // Amendment v3.22 (M3): one or two of them (PictureDevice::devicesFor), all made together; pictureDevice() is the
    // first. Pictures are read whole on the GS side, in the order they were handed to any of them.
    ps2x::PictureDevice &pictureDevice();
    size_t pictureDeviceCount();
    ps2x::PictureDevice &pictureDevice(size_t index);
    // Amendment v3.22 (M4): each device's packets are read on a thread of their own (a side stream with no main
    // stream), into that device's picture GS; the game's GS thread reads only the game's. Their reading together.
    GifArbiter::SideTotals pictureSideTotals();
    // Called after every picture read is started, on either GS (issue 049 v3.5; see GS::setPictureReadSubmitted).
    void setPictureReadSubmitted(std::function<void()> submitted);
    inline void setResolutionScale(uint32_t scale) { m_gs.setResolutionScale(scale); }
    inline uint32_t getResolutionScale() const { return m_gs.getResolutionScale(); }
    inline void SetResolutionScale(uint32_t scale) { m_gs.setResolutionScale(scale); }
    inline uint32_t GetResolutionScale() const { return m_gs.getResolutionScale(); }
    inline GifArbiter &gifArbiter() { return m_gifArbiter; }
    inline const GifArbiter &gifArbiter() const { return m_gifArbiter; }
    inline VU1Interpreter &vu0() { return m_vu0; }
    inline const VU1Interpreter &vu0() const { return m_vu0; }
    inline VU1Interpreter &vu1() { return m_vu1; }
    inline const VU1Interpreter &vu1() const { return m_vu1; }

    inline PS2AudioBackend &audioBackend() { return m_audioBackend; }
    inline const PS2AudioBackend &audioBackend() const { return m_audioBackend; }
    inline PSPadBackend &padBackend() { return m_padBackend; }
    inline const PSPadBackend &padBackend() const { return m_padBackend; }
    inline PS2RomDevice &romDevice() { return m_romDevice; }
    inline const PS2RomDevice &romDevice() const { return m_romDevice; }
    inline PS2Vfs &vfs() { return m_vfs; }
    inline const PS2Vfs &vfs() const { return m_vfs; }

private:
    std::string m_buildId;
    RecompiledFunction resolveFunctionExact(uint32_t address) const;
    std::vector<const RecompiledModule *> m_compiledModules;
    std::vector<const RecompiledCodeImage *> m_compiledCodeImages;
    const RecompiledModule *m_activeCompiledModule = nullptr;
    uint64_t m_compiledModuleGeneration = 0;

    struct GuestHeapBlock
    {
        uint32_t addr = 0;
        uint32_t size = 0;
        bool free = true;
    };

    static uint32_t alignGuestHeapValue(uint32_t value, uint32_t alignment);
    static bool isGuestHeapAlignmentValid(uint32_t alignment);
    static uint32_t normalizeGuestHeapAlignment(uint32_t alignment);
    uint32_t clampGuestHeapBase(uint32_t guestBase) const;
    uint32_t clampGuestHeapLimit(uint32_t guestLimit) const;
    void resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit);
    void ensureGuestHeapInitializedLocked();
    int32_t findGuestHeapBlockIndexLocked(uint32_t guestAddr) const;
    uint32_t allocateGuestBlockLocked(uint32_t size, uint32_t alignment);
    void freeGuestBlockLocked(uint32_t guestAddr);
    void coalesceGuestHeapLocked();
    void HandleIntegerOverflow(R5900Context *ctx);

    [[nodiscard]] ps2x::iop::RpcAbi selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const;
    [[nodiscard]] bool canBindIopRpc(uint32_t sid) const noexcept;
    [[nodiscard]] bool hasEmulatedIopRpcServer(uint32_t sid) const noexcept;
    [[nodiscard]] ps2x::iop::RpcResult handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request);
    // Issue 009 v4.4 (design 1a): the request run by the emulated module's RPC thread in IOP time; 0 = not possible
    // (use handleIopRpc). Its end reaches the EE scheduler as an IopRpcComplete event.
    [[nodiscard]] uint64_t startIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request);
    [[nodiscard]] bool iopRpcInFlight() const noexcept;
    [[nodiscard]] bool iopBusy() const noexcept; // issue 009 v4.5: a request in flight or a runnable IOP thread
    void onHostPauseHeld(); // issue 009 v4.7 (executor): the EE holds a host pause; the IOP clock stops now
    void onHostPauseReleased(); // issue 009 v4.7 (executor): a busy hold runs on for a save/load; the IOP clock goes on
    void syncIopToHostClock() noexcept;
    void onIopRpcCompleted(uint64_t token);
    void notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer);
    void advanceIopEeCycles(uint64_t eeCycles) noexcept;
    void resetIop();

    friend class PS2IopTransport;
    friend class EeScheduler;
    friend class PS2IopHostAdapter; // onIopRpcCompleted (issue 009 v4.4)

private:
    PS2Memory m_memory;
    GifArbiter m_gifArbiter;
    GS m_gs;
    std::vector<uint8_t> m_pictureVram;         // issue 049 (fact-finding): see pictureGs()
    std::unique_ptr<GS> m_pictureGs;            // after m_gs: it goes first
    std::atomic<GS *> m_pictureGsPtr{nullptr};
    std::vector<uint8_t> m_pictureVram2;        // amendment v3.22 (M4): the second device's picture GS
    std::unique_ptr<GS> m_pictureGs2;
    std::atomic<GS *> m_pictureGs2Ptr{nullptr};
    bool m_pictureGs2Tried = false;             // syncPictureGs (GS side) tried to make it
    bool makePictureGs2();                      // v3.25: the second picture GS (GS side); false when it cannot be made
    static bool ownPicturesRenderer();          // v3.25 (M3): the picture memories on the pictures' own device object
    // v3.25: the memory of the frames opened by turns (syncPictureGsFor): frame + 1 (0: none) and the memory, by
    // frame & 7 (pictures of a frame are kept two frames at most).
    std::atomic<uint64_t> m_frameMemoryFrame[8] = {};
    std::atomic<unsigned> m_frameMemory[8] = {};
    std::unique_ptr<GifArbiter> m_pictureReaders[2]; // v3.22 (M4): after the picture GS: they go first
    std::vector<std::unique_ptr<ps2x::PictureDevice>> m_pictureDevices; // after the readers: they go first (v3.22)
    std::mutex m_pictureDevicesMutex;
    std::function<void()> m_pictureReadSubmitted;
    std::mutex m_pictureReadSubmittedMutex;
    std::unique_ptr<PS2IopHostAdapter> m_iopHost;
    std::unique_ptr<ps2x::iop::IopSubsystem> m_iopSubsystem;
    PS2AudioBackend m_audioBackend;
    PSPadBackend m_padBackend;
    PS2RomDevice m_romDevice;
    PS2Vfs m_vfs;
    VU1Interpreter m_vu0{VU1Interpreter::Unit::VU0};
    VU1Interpreter m_vu1{VU1Interpreter::Unit::VU1};
    R5900Context m_cpuContext;
    std::unique_ptr<EeScheduler> m_eeScheduler;
    mutable std::mutex m_eeKernelStateMutex;
    std::unordered_map<int, std::vector<EeExitHandlerRegistration>> m_eeExitHandlers;
    std::unordered_map<uint32_t, uint32_t> m_eeSyscallOverrides;
    std::unordered_set<uint32_t> m_eeSyscallMirrorAddresses;
    mutable std::mutex m_guestHeapMutex;
    mutable std::mutex m_asyncCallbackStackMutex;
    std::vector<GuestHeapBlock> m_guestHeapBlocks;
    uint32_t m_guestHeapBase = 0x00100000u;
    uint32_t m_guestHeapEnd = 0x00100000u;
    uint32_t m_guestHeapLimit = PS2_RAM_SIZE;
    uint32_t m_guestHeapSuggestedBase = 0x00100000u;
    bool m_guestHeapConfigured = false;
    uint32_t m_asyncCallbackStackFloor = 0x01F00000u;
    uint32_t m_asyncCallbackStackTop = PS2_RAM_SIZE;

    std::atomic<uint32_t> m_missingFunctionPolicy{static_cast<uint32_t>(MissingFunctionPolicy::ContinueToTarget)};
    std::atomic<bool> m_missingFunctionReported{false};
    std::atomic<bool> m_stopRequested{false};
    float m_pictureRect[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    std::string m_windowShotRequest;
    std::atomic<bool> m_showFps{false};
    std::atomic<uint64_t> m_stateLoads{0};
    std::mutex m_savedStatesMutex;
    std::vector<std::string> m_savedStates;                                       // saved by the executor
    std::vector<std::pair<std::string, std::vector<uint8_t>>> m_statePictures;    // window thread: path, picture
    mutable std::mutex m_stateMessageMutex;
    std::string m_stateMessage;
    std::chrono::steady_clock::time_point m_stateMessageTime{};
    uint64_t m_stateMessages = 0;                  // guarded by m_stateMessageMutex
    std::function<bool()> m_spu2KeyOnWanted;
    Spu2KeyOnObserver m_spu2KeyOnObserver;
    mutable std::mutex m_hostPauseMutex;
    uint64_t m_hostPauseStartNs = 0, m_hostPausedTotalNs = 0;   // guarded by m_hostPauseMutex
    bool m_hostPauseAsked = false;   // guarded by m_hostPauseMutex; the IOP clock stops only once the EE holds (009 v4.7)
    std::atomic<int64_t> m_lastHostResumeNs{0}; // DW5XL-DEBUG issue 009 v4.7: the last end of a host pause (window frames after it)
    DebugUiCallback m_debugUiInitCallback = nullptr;
    DebugUiCallback m_debugUiDrawCallback = nullptr;
    DebugUiCallback m_debugUiShutdownCallback = nullptr;
    void *m_debugUiUserData = nullptr;
    bool m_debugUiInitialized = false;

public:
    std::atomic<uint32_t> m_debugPc{0};
    std::atomic<uint32_t> m_debugRa{0};
    std::atomic<uint32_t> m_debugSp{0};
    std::atomic<uint32_t> m_debugGp{0};

private:
    struct LoadedModule
    {
        std::string name;
        uint32_t baseAddress;
        size_t size;
        bool active;
    };

    std::vector<LoadedModule> m_loadedModules;
    void serializeState(ps2x::StateArchive &archive); // DW5XL (issue 027)
    std::vector<std::pair<std::string, StateHook>> m_stateHooks;
    std::vector<StateBlocker> m_stateBlockers;
    uint8_t *m_boundRdram = nullptr;
    uint8_t *m_boundGSVram = nullptr;
};

// Generated by ps2xRecomp in ps2xRuntime/src/runner/register_functions.cpp.
extern const uint32_t g_ps2RecompiledFunctionTableBase;
extern const uint32_t g_ps2RecompiledFunctionTableEnd;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];

#endif // PS2_RUNTIME_H
