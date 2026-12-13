// Installed-player convenience: keep the game's translated reader/setter and manual overlay flow.
// PAL: the installer's extracted DW5 (SLES_533.39). US: a US DW5 disc image next to the game (SLUS_211.53).
#include "dw5xl_load_original.h"
#include "load_original.h"
#include "dw5xl_region.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"

#include <cstdio>
#include <future>

namespace {
using namespace dw5xl::setup;
using dw5xl::region::Addr;
// PAL addresses; dw5xl_region.h gives the running release's.
constexpr Addr kSetter{0x001AC6C0u}, kReader{0x001AC6D0u};
constexpr Addr kMenuReturn{0x00260688u};    // the main menu's call of the reader returns here
std::filesystem::path dataDir;
std::future<OriginalReadiness> check;
OriginalReadiness readiness;
PS2Runtime::RecompiledFunction originalReader = nullptr, originalSetter = nullptr;
bool firstMenu = true;

void reader(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const bool menu = getRegU32(ctx, 31) == kMenuReturn;
    // Every menu read: loading a save state can put the flag back to 0.
    if (menu && readiness.allowed()) {
        // The original setter is immediate (JR RA; SW A0,-0x7974(GP)).
        // Run it with a private register context; the real caller sees only its ordinary reader result.
        auto setterContext = *ctx;
        SET_GPR_U64(&setterContext, 4, 1);
        setterContext.pc = uint32_t(kSetter);
        originalSetter(ram, &setterContext, runtime);
    }
    if (firstMenu && menu) {
        firstMenu = false;
        const char *installed = readiness.installed == InstallState::Installed ? "installed" :
                                readiness.installed == InstallState::Incomplete ? "incomplete" : "missing";
        const char *checked = readiness.check == OriginalCheck::valid ? "valid" :
                              readiness.check == OriginalCheck::unsupported ? "unsupported" : "skipped";
        std::fprintf(stderr, "[dw5xl:disc] load original on loading: dw5=%s check=%s unlock=%d check_ms=%.3f\n",
                     installed, checked, readiness.allowed(), readiness.milliseconds);
    }
    originalReader(ram, ctx, runtime);
}
void install(PS2Runtime &runtime)
{
    if (dataDir.empty() && dw5xl::region::isUs()) {
        // US release: the US Dynasty Warriors 5 disc as a disc image next to the game (the PAL installer's
        // extracted DW5 does not apply). Only its directory, SYSTEM.CNF and executable are read: fast enough here.
        const UsOriginal us = checkUsOriginal(PS2Runtime::getIoPaths().elfDirectory);
        readiness = us.readiness;
        if (readiness.allowed())
            std::fprintf(stderr, "[dw5xl:disc] Dynasty Warriors 5 (US) found: %s (SLUS_211.53 sha256 %s)\n",
                         us.image.string().c_str(), us.executableSha256.c_str());
        else
            std::fprintf(stderr, "[dw5xl:disc] no US Dynasty Warriors 5 disc image%s%s%s\n",
                         us.image.empty() ? "" : " accepted: ", us.image.string().c_str(),
                         us.note.empty() ? "" : (" (" + us.note + ")").c_str());
        if (!readiness.allowed()) return;
    }
    else if (dataDir.empty()) return;
    // Complete the background disk check before runtime.run starts any game fields.
    // The menu reader never waits for host I/O, even on a slow disk.
    try { if (check.valid()) readiness = check.get(); }
    catch (const std::exception &) { if (!dw5xl::region::isUs()) readiness = {}; }
    if (!dw5xl::region::expect(runtime, kSetter.pal, 0x03E00008u) ||
        !dw5xl::region::expect(runtime, kSetter.pal + 4, 0xAF84868Cu) ||
        !dw5xl::region::expect(runtime, kReader.pal, 0x03E00008u) ||
        !dw5xl::region::expect(runtime, kReader.pal + 4, 0x8F82868Cu) ||
        !dw5xl::region::expect(runtime, kMenuReturn.pal - 8, 0x0C06B1B4u) ||   // jal kReader
        !runtime.hasFunction(kSetter) || !runtime.hasFunction(kReader)) {
        std::fprintf(stderr, "[dw5xl:disc] automatic Load Original declined: unexpected reader/setter\n");
        return;
    }
    const auto currentReader = runtime.lookupFunction(kReader);
    if (currentReader != &reader) originalReader = currentReader;
    originalSetter = runtime.lookupFunction(kSetter);
    runtime.replaceFunction(kReader, &reader);
}
} // namespace

void dw5xlStartOriginalCheck(const std::filesystem::path &data)
{
    dataDir = data;
    firstMenu = true;
    try { check = std::async(std::launch::async, [data] { return checkOriginal(data); }); }
    catch (const std::exception &) {
        std::fprintf(stderr, "[dw5xl:disc] could not start the DW5 check; manual Load Original remains available\n");
    }
}

PS2_REGISTER_GAME_OVERRIDE("DW5XL automatic Load Original", "SLES_538.60", 0u, 0u, &install)
PS2_REGISTER_GAME_OVERRIDE("DW5XL automatic Load Original", "SLUS_212.99", 0u, 0u, &install)
