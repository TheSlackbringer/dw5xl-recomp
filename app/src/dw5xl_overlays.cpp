// Native dispatch for separately compiled SLES_538.60 / SLUS_212.99 overlays (addresses below are PAL ones;
// dw5xl_region.h gives the running release's).
// Original loader/finalizer code owns RAM copying, BSS and constructors.
#include "runtime/state_archive.h"
#include "game_overrides.h"
#include "dw5xl_disc_validation.h"
#include "dw5xl_region.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"
#include <string>
#include <cstring>
#include <cstdio>

extern const RecompiledModule g_ps2Module_dw5xl_ovl00;
bool dw5xlDiscNotReady(uint32_t which); // dw5xl_install.cpp
void dw5xlDiscChecked(uint32_t which);  // dw5xl_install.cpp
extern const RecompiledModule g_ps2Module_dw5xl_ovl01;
extern const RecompiledModule g_ps2Module_dw5xl_ovl02;

namespace {
using dw5xl::region::Addr;
constexpr Addr kFinalizer{0x00100260u};
constexpr Addr kQueueLoad{0x00145A50u};
constexpr Addr kOverlayBase{0x0061A800u};
std::array<dw5xl::overlays::SupportedImage,3> supportedOverlays={{
    {&g_ps2Module_dw5xl_ovl00,1u,{
        0x1c,0xb3,0x03,0xe3,0x89,0xc2,0x15,0x41,0x2c,0x3a,0x10,0x4e,0x26,0xb8,0xe4,0x3d,
        0x91,0x05,0xf2,0x30,0xb3,0xb8,0xa7,0x65,0x64,0xed,0x1a,0x0e,0xb9,0x2d,0xa5,0x0f}},
    {&g_ps2Module_dw5xl_ovl01,2u,{
        0x16,0x08,0xd3,0xed,0x86,0x80,0x59,0x01,0x60,0x16,0x5d,0x51,0x83,0x00,0xd7,0x79,
        0xbb,0xb8,0x56,0x29,0x7d,0x6c,0x78,0xaa,0xe9,0x8b,0xfe,0xa3,0x4f,0x69,0x4e,0x18}},
    {&g_ps2Module_dw5xl_ovl02,3u,{
        0xdc,0x4a,0x89,0xaa,0xfa,0x44,0x2e,0x40,0xcd,0xcc,0x9c,0x25,0xd6,0x02,0x86,0xcc,
        0x05,0x9e,0x9e,0x05,0x68,0xf6,0xe2,0x70,0xf6,0x84,0x70,0x50,0x88,0xdc,0x17,0x27}}
}};
// The US release's overlays (SLUS_212.99 disc): same modules, other bytes, loaded at 0x619000.
std::array<dw5xl::overlays::SupportedImage,3> supportedOverlaysUs={{
    {&g_ps2Module_dw5xl_ovl00,1u,{
        0x0e,0x60,0xab,0xb2,0x9f,0x5f,0x1c,0x7a,0xda,0x39,0x01,0x73,0x47,0xe4,0x63,0x6c,
        0x1a,0xae,0xa9,0x5e,0x88,0x90,0x5a,0x2a,0xf3,0x47,0x95,0x4a,0x9f,0xc5,0x71,0x0d}},
    {&g_ps2Module_dw5xl_ovl01,2u,{
        0xc9,0x7f,0x3a,0xd1,0x34,0x4e,0x4c,0xbf,0xaa,0xa5,0x00,0xe3,0x72,0x48,0xb8,0x38,
        0x24,0x5e,0x8a,0x34,0x4b,0x32,0xfc,0x85,0x95,0xcc,0x39,0xcb,0x4d,0x7d,0x02,0x46}},
    {&g_ps2Module_dw5xl_ovl02,3u,{
        0xea,0xb6,0x0c,0x9b,0x92,0xb7,0xd0,0x26,0x84,0x12,0x42,0xd7,0x69,0x45,0x94,0x25,
        0x0e,0x18,0xf3,0xe0,0xc8,0x8b,0x9c,0xbb,0x96,0x6a,0x01,0xe7,0x7b,0xfd,0xa9,0x0b}}
}};
std::array<dw5xl::overlays::SupportedImage,3>& overlaysForRelease() {
    return dw5xl::region::isUs()?supportedOverlaysUs:supportedOverlays;
}
PS2Runtime::RecompiledFunction originalFinalizer=nullptr;
PS2Runtime::RecompiledFunction originalQueueLoad=nullptr;

// One verification session survives EE yielding. Other threads and modules
// continue through the ordinary disc implementation.
constexpr uint32_t kDiscCheck=0x00637E90u;
constexpr uint32_t kDiscCheckEnd=0x006381A4u;
dw5xl::discs::ModuleWithOverride adaptedOvl02;
struct DiscCheckSession {
    PS2Runtime* runtime=nullptr;
    int threadId=0;
    uint32_t returnPc=0,stack=0,which=0;
    dw5xl::discs::Validation validation=dw5xl::discs::Validation::missing;
    void clear(){*this={};}
} discCheckSession;
std::array<PS2Runtime::RecompiledFunction,4> originalDiscCalls{};
constexpr std::array<uint32_t,4> discCallAddresses={0x0012D2E0u,0x0012CB80u,0x0012D220u,0x0012C158u};

bool scopedDiscCall(PS2Runtime* runtime,R5900Context* ctx,uint32_t first,uint32_t second=0) {
    const auto ra=getRegU32(ctx,31);
    return discCheckSession.runtime==runtime &&
        runtime->activeCompiledModule()==&adaptedOvl02.descriptor &&
        runtime->eeScheduler().currentThreadId()==discCheckSession.threadId &&
        (ra==first || (second && ra==second));
}
void finishDiscCall(R5900Context* ctx,int32_t value) {
    setReturnS32(ctx,value);ctx->pc=getRegU32(ctx,31);
}
void discStatus(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    if(!scopedDiscCall(runtime,ctx,0x637F24u,0x637F40u)) {originalDiscCalls[0](ram,ctx,runtime);return;}
    // This address is sceCdStatus in this PAL executable, not sceCdTrayReq.
    finishDiscCall(ctx,getRegU32(ctx,31)==0x637F24u?1:0);
}
void discReady(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    if(!scopedDiscCall(runtime,ctx,0x637F68u,0x637F84u)) {originalDiscCalls[1](ram,ctx,runtime);return;}
    // Installed mode (issue 011 M10): while the player adds the requested disc in the insert-disc window, the drive
    // reports "not ready" (6), like a PS2 drive spinning up; the game keeps polling here instead of reporting no disc.
    finishDiscCall(ctx,dw5xlDiscNotReady(discCheckSession.which)?6:2);
}
void discType(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    if(!scopedDiscCall(runtime,ctx,0x637FA0u)) {originalDiscCalls[2](ram,ctx,runtime);return;}
    dw5xlDiscChecked(discCheckSession.which); // the ready polls of this check are over (a cancel ends here)
    discCheckSession.validation=dw5xl::discs::validateImportedDisc(PS2Runtime::getIoPaths(),discCheckSession.which);
    const auto status=discCheckSession.validation;
    std::fprintf(stderr,"[dw5xl:disc] menu verification disc=%u result=%u\n",discCheckSession.which,static_cast<unsigned>(status));
    // Wrong bytes behave like a wrong inserted disc; absent/unreadable files
    // use the game's missing-disc prompt. The original routine owns Retry/Cancel.
    finishDiscCall(ctx,status==dw5xl::discs::Validation::valid || status==dw5xl::discs::Validation::unsupported?0x14:0);
}
void discSearch(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    if(!scopedDiscCall(runtime,ctx,0x637FD8u,0x637FF4u)) {originalDiscCalls[3](ram,ctx,runtime);return;}
    const uint32_t pointer=getRegU32(ctx,5),output=getRegU32(ctx,4);
    std::string path;
    if(pointer<PS2_RAM_SIZE) for(uint32_t i=0;i<64 && uint64_t(pointer)+i<PS2_RAM_SIZE;++i) {
        const char c=static_cast<char>(ram[pointer+i]);if(!c)break;path+=c;
    }
    if(!path.empty() && (path.front()=='\\' || path.front()=='/')) path.erase(0,1);
    if(path.ends_with(";1"))path.resize(path.size()-2);
    const char* expected=discCheckSession.which==0?"SLES_533.39":"SLES_538.60";
    const bool success=discCheckSession.validation==dw5xl::discs::Validation::valid && path==expected && output<=PS2_RAM_SIZE-32;
    // The original caller uses only the success result, not this file record.
    if(success)std::memset(ram+output,0,32);
    finishDiscCall(ctx,success?1:0);
}
void checkImportedDisc(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    const uint32_t entry=ctx->pc;
    if(entry==kDiscCheck && discCheckSession.runtime) {
        // Do not let a concurrent or nested check steal a yielded session.
        // Re-dispatch before the prologue may enter the same PC again safely.
        if(discCheckSession.runtime!=runtime ||
           discCheckSession.threadId!=runtime->eeScheduler().currentThreadId() ||
           discCheckSession.stack!=getRegU32(ctx,29) || discCheckSession.returnPc!=getRegU32(ctx,31)) {
            std::fprintf(stderr,"[dw5xl:disc] refused overlapping verification session\n");
            runtime->requestStop();return;
        }
    }
    if(entry==kDiscCheck && !discCheckSession.runtime) {
        discCheckSession.clear();
        discCheckSession.runtime=runtime;
        discCheckSession.threadId=runtime->eeScheduler().currentThreadId();
        discCheckSession.returnPc=getRegU32(ctx,31);
        discCheckSession.stack=getRegU32(ctx,29);
        discCheckSession.which=getRegU32(ctx,4);
    }
    const auto* end=g_ps2Module_dw5xl_ovl02.entries+g_ps2Module_dw5xl_ovl02.entryCount;
    const auto* original=std::lower_bound(g_ps2Module_dw5xl_ovl02.entries,end,entry,
        [](const auto& row,uint32_t address){return row.address<address;});
    if(original==end || original->address!=entry) {runtime->requestStop();return;}
    original->function(ram,ctx,runtime);
    // Do not clear on a dispatcher yield: continuation entries are wrapped too.
    if(ctx->pc==discCheckSession.returnPc && getRegU32(ctx,29)==discCheckSession.stack)
        discCheckSession.clear();
}

bool prepareDiscHooks(PS2Runtime& runtime) {
    if(!adaptedOvl02.initialize(g_ps2Module_dw5xl_ovl02,kDiscCheck,&checkImportedDisc))return false;
    // Every internal resume address of the original blocking routine must
    // return through the wrapper so session lifetime includes yield/resume.
    for(auto& entry:adaptedOvl02.entries)
        if(entry.address>=kDiscCheck && entry.address<kDiscCheckEnd)entry.function=&checkImportedDisc;
    for(size_t i=0;i<discCallAddresses.size();++i) {
        if(!runtime.hasFunction(discCallAddresses[i]))return false;
        constexpr std::array<PS2Runtime::RecompiledFunction,4> replacements={&discStatus,&discReady,&discType,&discSearch};
        const auto current=runtime.lookupFunction(discCallAddresses[i]);
        if(current!=replacements[i])originalDiscCalls[i]=current;
        if(!originalDiscCalls[i])return false;
    }
    return true;
}
void installDiscHooks(PS2Runtime& runtime) {
    constexpr std::array<PS2Runtime::RecompiledFunction,4> replacements={&discStatus,&discReady,&discType,&discSearch};
    for(size_t i=0;i<replacements.size();++i)runtime.replaceFunction(discCallAddresses[i],replacements[i]);
}

void queueLoad(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    // Original145A50(blocking,resource,destination) can yield. Only its entry
    // is wrapped; original continuation aliases do not rerun invalidation.
    if(dw5xl::overlays::invalidateForLoadDestination(*runtime,getRegU32(ctx,6),kOverlayBase)) {
        discCheckSession.clear();
        std::fprintf(stderr,"[dw5xl:overlay] invalidated before queued load; resource=0x%x generation=%llu\n",
                     getRegU32(ctx,5),static_cast<unsigned long long>(runtime->compiledModuleGeneration()));
    }
    originalQueueLoad(ram,ctx,runtime);
}

void finalizeOverlay(uint8_t* ram,R5900Context* ctx,PS2Runtime* runtime) {
    const uint32_t base=getRegU32(ctx,4);
    const uint32_t size=getRegU32(ctx,5);
    if(base!=kOverlayBase) {
        originalFinalizer(ram,ctx,runtime);
        return;
    }
    dw5xl::overlays::PreparedImage image;
    const char* error=nullptr;
    if(!dw5xl::overlays::prepareLoadedImage(*runtime,ram,PS2_RAM_SIZE,base,size,overlaysForRelease(),image,error)) {
        std::fprintf(stderr,"[dw5xl:overlay] refused activation: %s (loaded size=0x%x)\n",error,size);
        runtime->requestStop();
        return;
    }
    std::fprintf(stderr,"[dw5xl:overlay] activated %s before %u constructors; generation=%llu\n",
                 image.identity->module->identity,(image.ctorEnd-image.ctorBegin)/4,
                 static_cast<unsigned long long>(runtime->compiledModuleGeneration()));
    // Existing original resume aliases remain intact if finalization yields.
    originalFinalizer(ram,ctx,runtime);
}

// SLES_538.60 has three contiguous 32-byte predicate functions at 0x1c24f0, 0x1c2510, 0x1c2530
// that Ghidra grouped into a single entry_001c24f0. The battle scene dispatches to 0x1c2510 via
// function pointer ($s2), so 0x1c2510 and 0x1c2530 need their own entries in the function table.
void entry_001c2510(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    (void)runtime;
    const uint32_t a0 = GPR_U32(ctx, 4);
    uint32_t v1 = 0;
    std::memcpy(&v1, getMemPtr(rdram, a0 + 136), sizeof(v1));
    SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
    const uint32_t srl = (v1 & 0x60000u) >> 17;
    const uint64_t sltiu = (srl < 2u) ? 1u : 0u;
    SET_GPR_U64(ctx, 2, sltiu ^ 1u);
    ctx->pc = GPR_U32(ctx, 31);
}

void entry_001c2530(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    (void)runtime;
    const uint32_t a0 = GPR_U32(ctx, 4);
    uint32_t v1 = 0;
    std::memcpy(&v1, getMemPtr(rdram, a0 + 136), sizeof(v1));
    SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
    const uint32_t srl = (v1 & 0x60000u) >> 17;
    const uint64_t xori = srl ^ 2u;
    SET_GPR_U64(ctx, 2, (xori < 1u) ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

void installOverlays(PS2Runtime& runtime) {
    if(!dw5xl::region::expect(runtime,kFinalizer.pal,0x27BDFFB0u) || !runtime.hasFunction(kFinalizer) ||
       !dw5xl::region::expect(runtime,kQueueLoad.pal,0x27BDFFA0u) || !runtime.hasFunction(kQueueLoad)) {
        std::fprintf(stderr,"[dw5xl:overlay] declined: unexpected loader or finalizer\n");
        return;
    }
    // Load Original checks the DW5 disc against the PAL release (SLES_533.39): its hooks are PAL only. On the US
    // release the game's own disc check runs unchanged.
    const bool discHooks=!dw5xl::region::isUs();
    if(discHooks && !prepareDiscHooks(runtime)) {
        std::fprintf(stderr,"[dw5xl:disc] declined: disc-check entries unavailable\n");return;
    }
    // DW5XL (issue 027): no state in the middle of a Load Original disc check (its session spans EE yields).
    // Issue 027 v6: the same check is asked before a save or load starts, so nothing is written first.
    static const auto discCheckBlocker=[]()->const char*{
        return discCheckSession.runtime ? "a Load Original disc check is running" : nullptr;
    };
    runtime.registerStateBlocker(discCheckBlocker);
    runtime.registerStateHook("DISC",[](ps2x::StateArchive& a){
        if(a.saving()) if(const char* why=discCheckBlocker()) throw ps2x::StateError(why);
        if(a.loading()) discCheckSession.clear();
    });
    if(discHooks) supportedOverlays[2].module=&adaptedOvl02.descriptor;
    for(const auto& image:overlaysForRelease())
        if(!runtime.registerCompiledModule(*image.module)) {
            std::fprintf(stderr,"[dw5xl:overlay] declined: invalid compiled module descriptor\n");
            return;
        }
    const auto finalizer=runtime.lookupFunction(kFinalizer);
    const auto loader=runtime.lookupFunction(kQueueLoad);
    if(finalizer!=&finalizeOverlay) originalFinalizer=finalizer;
    if(loader!=&queueLoad) originalQueueLoad=loader;
    if(!originalFinalizer || !originalQueueLoad) return;
    if(!runtime.replaceFunction(kQueueLoad,&queueLoad)) return;
    if(!runtime.replaceFunction(kFinalizer,&finalizeOverlay)) {
        runtime.replaceFunction(kQueueLoad,originalQueueLoad);
        return;
    }
    if(discHooks) installDiscHooks(runtime);
    if (dw5xl::region::expect(runtime, 0x001C2510u, 0x8C830088u)) {
        runtime.replaceFunction(dw5xl::region::at(0x001C2510u), &entry_001c2510);
    }
    if (dw5xl::region::expect(runtime, 0x001C2530u, 0x8C830088u)) {
        runtime.replaceFunction(dw5xl::region::at(0x001C2530u), &entry_001c2530);
    }
    std::fprintf(stderr,"[dw5xl:overlay] installed verified OVL00/OVL01/OVL02 loader and finalizer hooks\n");
}
}
PS2_REGISTER_GAME_OVERRIDE("DW5XL native overlays","SLES_538.60",0u,0u,&installOverlays)
PS2_REGISTER_GAME_OVERRIDE("DW5XL native overlays","SLUS_212.99",0u,0u,&installOverlays)
