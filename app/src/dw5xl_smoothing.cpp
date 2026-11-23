// Issue 049 Part 2: in-between pictures from the game's finished command list.
// DW5XL-DEBUG (no setting yet; MOTION SMOOTHING comes with P2.5): PS2X_SMOOTH_PROTO=<n>:rollback[:read] switches
// them on, at most n per game frame. (":rollback" is the format the tests pass. Nothing is rolled back: the pictures
// are not drawn on the game's GS.) Logs "[smooth] ..." every 250 frames.
//
// What a picture is made of. The display thread sends a new frame's list with sceDmaSend (called from FUN_00142860
// at 0x1428DC). The frame start is not in that list. Before it the display thread's FUN_001429e0 sends, on the GIF
// channel:
//   - with sceDmaSendN, the copy of the finished picture from the drawing buffer (page 64) to the display buffer
//     (page 0): 8 or 16 sprites, with their GS setup (the deflicker packet);
//   - through FUN_00111910 -> FUN_00111590 (which starts the GIF DMA itself), the field's draw environment: FRAME page
//     64, ZBUF, XYOFFSET for the field's parity, ..., and the sprite that clears the drawing buffer and its Z buffer.
// A picture is the draw environment with the clear, a copy of the list with in-between values (the chain walked as
// the DMAC walks it, dw5xl_smooth_list.h) and the game's own deflicker packet into the display buffer.
// FUN_001429e0 alternates two deflicker packets with the field, and the one that copies drawing N is sent at frame
// N+1's start, the same as frame N-1's.
//
// Where it is drawn: on a GS memory of the pictures' own (PS2Runtime::pictureGs: the same renderer and graphics
// device as the game's GS). Before a frame's first picture the pages that changed are copied there; the pictures'
// GIF packets go there and are read from there. Nothing is drawn, kept or put back on the game's GS, so the game's
// own pictures must be IDENTICAL to a run without the switch. PS2X_SMOOTH_GS2_CHECK=<n> (criterion 6c): after every
// n-th copy the two memories are compared page by page ("[smooth:check]").
//
// When it is made (amendment v3.6): when the game has finished the frame (frameEnd: the wait in FUN_001425d0, the
// battle's frame end), one field before it sends the list. The frame's instant (the start of the field in which the
// list will be sent) is known in advance from the field clock, and so are the draw environment of that field and the
// deflicker packet (makePictures). The send then checks what was taken as known ("[smooth] known in advance ...").
// When the frame end's code is not the expected one, no in-between pictures are made.
//
// What runs it: a VIF1/VU1 device of the pictures' own (ps2x::PictureDevice, a thread of its own; amendment v3.7).
// It is the pictures' one path (owner 2026-11-13). At the frame end one job goes into the game's device queue:
// there the display registers for the pictures' reads are taken and the game's VIF1/VU1 state is copied as the
// pictures' start; the pictures' VIF1/VU1 work begins at once. From there a call in the game's GS stream drops what
// the GS side still holds of the frame before's pictures, copies the changed pages into the picture GS and lets
// this frame's packets be read: the GS thread reads them one at a time between the game's own packets, the game's
// first, while the pictures' VU1 goes on. A picture's read follows its last packet there.
// "[smooth:device2] ..." every 250 frames.
// Amendment v3.20: the pictures are drawn in a loop, one at a time, each for the moment it is started (loopMain, below);
// a frame end plans none. One still being drawn when the next frame's turn on the device comes is cut off there
// ("[smooth:cut]" with PS2X_SMOOTH_TIMELINE=1); the window shows the others in the order they come, a number of FRAME
// RATE as a frame limiter (display_clock::loopTurn).
// The game does not wait for the graphics card on a picture's behalf (amendment v3.9). A picture is cut off when
// the three pictures before it are still unfinished on the card: asked on the GS thread before its first packet is
// read (GifArbiter::setSideStartFn) and again at its read (GS::submitPictureRead says false); nothing waits at
// either place. The count of pictures a frame gets sees it only through the measured times (v3.17).
//
// ":read": each picture is also read out as an in-between picture (GS::submitPictureRead, right after its deflicker
// packet), tagged with the field its frame's list was sent in and its number; it belongs to the next field, whose
// own picture is the game's picture of that frame. The window collects the pictures ("[smooth:queue]");
// PS2X_SMOOTH_DUMP=<dir> saves them (inb_<field>_<i>of<n>.png). An unchanged copy must be IDENTICAL to the game's
// picture of the same frame (criterion 8a).
//
// More switches:
//   PS2X_SMOOTH_LIST_HASH=1 (criterion 6b): the list is hashed at the frame end and at the send ("[smooth:end] ...
//   hash=", "[smooth:list] ... hash=" with PS2X_SMOOTH_TIMELINE=1).
//   PS2X_SMOOTH_EVERY=<n>: without timed pictures, pictures only for every n-th frame (proofs at a scale where one
//   before every game frame does not fit).
//   PS2X_SMOOTH_TIMELINE=1 also logs "[smooth:level] frame= level= of= why= cost= head=": the pictures a frame gets from that frame on
//   (0: off).
//   PS2X_HOLD_TRACE=1: "[smooth:hold]", one line per game frame: what the game's send waited for.
//   PS2X_SMOOTH_PROFILE=1 (amendment v3.22 M2): "[smooth:device2:parts]" (every 250 frames, after "[smooth:device2]")
//   splits a drawn picture's VIF1 and VU1 work into the start copy, VU1, the GIF packets and the VIF1 unit's own; the
//   line's first part (the work on pictures given up) is there without the switch.
//   PS2X_SMOOTH_DEVICE2_CHECK=1 (criterion 6d, with unchanged copies, PS2X_SMOOTH_FIXED_T=1): the PATH1/PATH2 bytes
//   the game's device makes from a frame's list (between two marks in device order around the game's own send) and
//   those the pictures' device makes from the copy's list part are hashed: "[smooth:device] frame= field= bytes=
//   game= picture= same=".
//   PS2X_SMOOTH_DEVICE2=0 and PS2X_SMOOTH_AT_SEND=1 asked for ways that no longer exist (the pictures through the
//   game's device; pictures made at the send): a line says so, and the pictures are made as described above.
#include "dw5xl_frame_rate.h"
#include "dw5xl_smooth_list.h"
#include "dw5xl_smooth_time.h"
#include "runtime/ps2_hold_trace.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_device_queue.h"
#include "runtime/ps2_display_clock.h"
#include "runtime/ps2_picture_device.h"
#include "runtime/gs/gs_frontend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr uint32_t kDmaSend = 0x00112FE8u;          // sceDmaSend (runtime HLE stub)
constexpr uint32_t kSendNewFrame = 0x001428E4u;     // its return address in the display thread, new frame
constexpr uint32_t kDmaSendN = 0x00113050u;         // sceDmaSendN (runtime HLE stub)
constexpr uint32_t kStartSendA = 0x00142A9Cu, kStartSendB = 0x00142ABCu; // its return addresses in FUN_001429e0
constexpr uint32_t kSwapEnv = 0x00111910u;          // puts the draw environment of a field's parity
constexpr uint32_t kSwapEnvFromStart = 0x00142B74u; // its return address in FUN_001429e0
constexpr uint32_t kSwapEnvPutOdd = 0x00111944u, kSwapEnvPutEven = 0x00111954u; // its "addiu a0, s1, <packet>"
constexpr uint32_t kEnvOdd = 0x140u, kEnvEven = 0x50u;                           // the two packets in the buffer set
constexpr uint32_t kVif1Chcr = 0x10009000u;
// P2.4: the list builders that write a block with a matrix in it, and where the list being built ends.
constexpr uint32_t kMatrixBlock = 0x0019CED0u;      // (matrix, flags, ...): 8 quadwords at the current builder's end
constexpr uint32_t kLitBlock = 0x0019CDD0u;         // the same for lit objects: 15 quadwords
constexpr uint32_t kCameraBlock = 0x0019C550u;      // (builder, view, mode): 24 quadwords at that builder's end
constexpr uint32_t kBufferIndex = 0x70003F80u;      // which of the two lists the game is writing
constexpr uint32_t kBuilders = 0x0044C600u;         // their builders, 0x20 apart; the first word is the list's end
// Each camera's matrices, 0x40 apart per view (written by FUN_001469d0 before a pass group's camera block).
constexpr uint32_t kWorldToView = 0x004746E0u, kViewToWorld = 0x00474260u, kScreenProjView = 0x00474560u;
constexpr uint32_t kClip = 0x00473F60u, kProjView = 0x004743E0u, kWideClip = 0x00473DE0u;
constexpr uint32_t kViews = 6u;
// The 44 character slots (FUN_0018c130): two pairs of matrix buffers each, written in turn frame by frame.
constexpr uint32_t kSlots = 0x00493570u, kSlotBytes = 0x58u, kSlotCount = 44u;
constexpr uint32_t kSlotActive = 0x30u;             // a signed byte, -1 = free
constexpr uint32_t kSlotBuffers[2] = {0x10u, 0x48u}; // each pair: two pointers
// Amendment v3.6 (P2.8): the battle's frame end, FUN_001425d0. It runs the draw step, closes the list
// (FUN_00113510, FUN_001133c8), calls FlushCache, flags the list as ready for the display thread (which sends it at
// the next field) and then waits for that thread. Our hook is that wait (WaitSema, told by its return address): the
// list is closed and flagged, and the game thread has nothing to do until its field. A wait that was paused goes on
// at kWaitSemaResume: not a new call.
constexpr uint32_t kWaitSema = 0x0011F5A0u, kWaitSemaResume = 0x0011F5A8u;
constexpr uint32_t kFrameEndCall = 0x00142620u, kFrameEndWait = 0x00142628u;
PS2Runtime::RecompiledFunction originalWaitSema = nullptr;
PS2Runtime::RecompiledFunction originalMatrixBlock = nullptr, originalLitBlock = nullptr, originalCameraBlock = nullptr;
PS2Runtime::RecompiledFunction originalSend = nullptr, originalSendN = nullptr, originalSwapEnv = nullptr;
unsigned g_copies = 0;
bool g_read = false;
std::vector<uint8_t> g_envPrevious;                 // the draw environment of the frame start before (the other field's)
std::vector<uint8_t> g_startRaw;                    // the latest frame start as the game sends it (VIF DIRECT)
std::vector<uint8_t> g_startRawPrevious;            // the one before it
uint64_t g_startHash = 0, g_startChanges = 0;
bool g_battleStart = false, g_battleStartPrevious = false; // the last two frame starts were the battle's kind
// DW5XL-DEBUG PS2X_SMOOTH_TRACE=1: every frame start's packet and every frame's in-between pass ("[smooth:trace]"),
// with the GS side's lines for every read (GS::submitFieldScanout / submitPictureRead): which deflicker packet and
// which line-up a picture got.
bool g_trace = false;
std::vector<uint8_t> g_env;                         // the latest draw environment with the clear
bool g_envOk = false;
uint64_t g_frames = 0, g_failed = 0, g_noStart = 0;
double g_copyMs = 0.0, g_valuesMs = 0.0;            // per frame: copying the list, reading its values
uint64_t g_copied = 0;

// The frame start's packet (the copy of the finished picture into the display buffer) as the game sends it, kept as
// a VIF1 stream: three NOPs and DIRECT, so the packet goes to the GIF through PATH2 and starts on a quadword.
void captureStart(const uint8_t *ram, uint32_t addr, uint32_t qwc)
{
    if ((addr & 0x70000000u) == 0x70000000u) return;                         // scratchpad: not copied here
    addr &= 0x01FFFFF0u;
    if (qwc == 0u || qwc > 0xFFFFu || addr + qwc * 16u > PS2_RAM_SIZE) return;
    const std::vector<uint8_t> packet(ram + addr, ram + addr + qwc * 16u);
    uint64_t h = 1469598103934665603ull;                                      // FNV-1a of the packet as sent
    for (const uint8_t b : packet) h = (h ^ b) * 1099511628211ull;
    if (h != g_startHash && g_startChanges++ < 4u)
        std::fprintf(stderr, "[smooth] frame start packet %u qw at 0x%X, checksum %016llx\n", qwc, addr,
                     static_cast<unsigned long long>(h));
    g_startHash = h;
    g_startRawPrevious.swap(g_startRaw);
    g_startRaw.assign(16u, 0u);
    const uint32_t direct = 0x50000000u | qwc;
    std::memcpy(&g_startRaw[12], &direct, 4);
    g_startRaw.insert(g_startRaw.end(), packet.begin(), packet.end());
}

void captureEnv(const uint8_t *ram, uint32_t addr)
{
    g_envOk = false;
    if ((addr & 0x70000000u) == 0x70000000u) return;                         // scratchpad: not copied here
    addr &= 0x01FFFFF0u;
    if (addr + 16u > PS2_RAM_SIZE) return;
    uint64_t tag;
    std::memcpy(&tag, ram + addr, 8);
    const uint32_t qwc = static_cast<uint32_t>(tag & 0x7FFFu) + 1u;          // as FUN_00111590 sets the DMA's QWC
    if (addr + qwc * 16u > PS2_RAM_SIZE) return;
    g_envPrevious.swap(g_env);
    g_env.assign(16u, 0u);
    const uint32_t direct = 0x50000000u | qwc;
    std::memcpy(&g_env[12], &direct, 4);
    g_env.insert(g_env.end(), ram + addr, ram + addr + qwc * 16u);
    g_envOk = true;
}

// P2.4: where the game's builders put a matrix, recorded when each builder is entered, from its arguments and the
// end of the list at that moment (the block starts there). Nothing is read after the original has run: a game thread
// paused inside does not come back through the hook (P2.3b, fault 2).
std::mutex g_tagMutex;
std::vector<dw5xl::smooth::Tag> g_recorded;
struct RecordedCamera { uint64_t serial; dw5xl::smooth::Camera camera; };
std::vector<RecordedCamera> g_recordedCameras;      // the cameras of the recorded camera blocks, by the tag's serial
uint64_t g_tagSerial = 0;
dw5xl::smooth::List g_list;                         // the newest frame's list
dw5xl::smooth::List g_listBefore;                   // the list of the frame before (PS2X_SMOOTH_BLENDED_ONLY, PS2X_SMOOTH_GIF)
// DW5XL-DEBUG PS2X_SMOOTH_GIF=1 (amendment v3.4, P2.7b; a switch until the owner has looked): effects, gauges and HUD
// at the in-between rate. The GIF parts of a frame's list that have a partner by place in the list before are found
// once when the list is copied (dw5xl::smooth::planGif) and blended into each of the frame's pictures.
// PS2X_SMOOTH_GIF_LIMIT=<PS2 pixels>: the furthest a vertex may move in one frame (guard 3). 64 is a stand-in
// until the owner sets the number from measured moves.
bool g_gif = false;
float g_gifLimit = 64.0f;
dw5xl::smooth::GifPlan g_gifPlan;                   // of the newest frame
struct GifTotals {
    uint64_t frames = 0, gifParts = 0, gifBytes = 0, pairs = 0, pairedBytes = 0, alone = 0;
    uint64_t size = 0, shape = 0, state = 0, moved = 0, differing = 0, held = 0;
    float largestMove = 0.0f, largestRefusedMove = 0.0f;
    double ms = 0.0;
} g_gifTotals;
// PS2X_SMOOTH_BLENDED_ONLY=1 (the spec's second test switch): two pictures per frame, both holding only what this
// frame's list and the frame before's share (dw5xl::smooth::sharedOnly): picture 1 the list of the frame before,
// picture 2 this frame's list with the frame before's values (t = 0). Both are drawn with the frame before's draw
// environment, so for the blended content they must be the same picture. Needs ":read"; a frame after a camera cut
// or without a frame before gets no pictures.
bool g_blendedOnly = false;
struct SharedTotals {
    uint64_t frames = 0, cuts = 0, partsNow = 0, partsBefore = 0, shared = 0, bytesNow = 0, sharedBytes = 0;
    uint64_t objectBlocks = 0, cameraBlocks = 0, bonePackets = 0, otherInline = 0, otherReferences = 0;
    uint64_t otherInlineBytes = 0, otherReferenceBytes = 0;
    dw5xl::smooth::SharedStats::Why objects, cameras, bones;
    uint64_t examples = 0;
    double ms = 0.0;
};
SharedTotals g_shared;
dw5xl::smooth::Values g_now, g_before;              // its keyed values, and those of the frame before
uint64_t g_newFrames = 0, g_beforeFrame = ~0ull;    // g_before is of new frame number g_beforeFrame
uint64_t g_tagged = 0, g_tagsMissing = 0;
float g_fixedT = -1.0f;                             // PS2X_SMOOTH_FIXED_T: every picture at this t (test switch)
// With a display published by the window (and in the tests PS2X_SMOOTH_SHOW=1) the pictures are drawn in a loop and
// shown by the window (amendment v3.20; the time line, the count and the head start of v3.5 to v3.19 are gone).
bool g_show = false;
// The pictures of a frame are made when the game has finished it (frameEnd), one field before it sends the list.
// PS2X_SMOOTH_LIST_HASH=1 (criterion 6b): the list is hashed at the frame end and at the send ("hash=" in the
// time-line log); it costs a second copy of the list at each point, so it is not for timing runs.
bool g_hashLists = false;
// The pictures run on a VIF1/VU1 device of their own. PS2X_SMOOTH_DEVICE2_CHECK=1: criterion 6d (see the top of the
// file).
bool g_device2Check = false;
// What a frame's pictures share on the pictures' device.
struct DeviceFrame {
    GSPresentationRequest captured{};
    // Amendment v3.23 (M4): the time the game's own device needed for a frame's VIF1/VU1 work, read when that device
    // passes this frame's end in its own order (the work since the frame end before: the frame before's list). The
    // loop reads `gameMs` once `gameRead` is set; dw5xl::smooth::kNoTime: none known (the first frame after a break).
    double gameMs = dw5xl::smooth::kNoTime;
    std::atomic<bool> gameRead{false};
    // Amendment v3.25 (approved 2026-11-22), M2: for how many frames this frame's pictures are kept (keepFrames: 2 at
    // UNLOCKED, where they are drawn on a picture memory of the frame's own by turns; 1 at every fixed choice).
    unsigned keep = 1u;
};
// Amendment v3.25 (M2): the pictures in the making across pairs (the loop at UNLOCKED), the pages for the memories by
// turns (the GS side only), and the keep of the frame end before (a change: every page with the next copy).
dw5xl::smooth::MakingAcrossPairs &g_making = *new dw5xl::smooth::MakingAcrossPairs;
dw5xl::smooth::PagesByTurns g_pagesByTurns;
unsigned g_lastKeep = 1u;
// UNLOCKED: the memories by turns, for one maker or two (v3.25 M4: both makers' pictures of a frame go to its memory).
// (Two devices with PS2X_SMOOTH_OWN_RENDERER=0 are v3.22's parked path, each with a memory of its own: kept as they are.)
unsigned keepFor(PS2Runtime *runtime)
{
    const bool unlocked = dw5xl::framerate::current().kind == dw5xl::framerate::Kind::Unlocked;
    return dw5xl::smooth::keepFrames(unlocked && runtime->picturesByFrameMemory());
}
// Amendment v3.25 (M4): the pictures' devices the loop can hand a picture to (the second once the second memory exists).
unsigned readyMakers(PS2Runtime *runtime)
{
    unsigned n = 0;
    for (size_t i = 0, count = runtime->pictureDeviceCount(); i < count; ++i)
        if (runtime->pictureDeviceReady(i))
            ++n;
    return n;
}
// The game's device's sum of work at the frame end before (touched in the game's device order only).
dw5xl::smooth::GameDeviceTimes g_gameDevice;
ps2x::GifStreamHash g_tapHash;                      // the game's device's PATH1/PATH2 packets of one list (device order)
bool g_tapOn = false;
struct DeviceCheck { uint64_t frame = 0, field = 0, game = 0, gameBytes = 0, picture = 0, pictureBytes = 0; bool haveGame = false, havePicture = false; };
std::mutex g_checkMutex;
std::deque<DeviceCheck> g_checks;
ps2x::PictureDevice::Totals g_device2Before;        // the totals at the last "[smooth:device2]" line
GifArbiter::SideTotals g_sideBefore;                // and the GS side's
uint64_t g_sideNs = 0;                              // the GS side's time at the last frame (a picture's cost)

// Criterion 6d: one side's hash of a frame's list; the line is printed when both sides are known.
void deviceCheck(uint64_t frame, bool game, uint64_t field, uint64_t hash, uint64_t bytes)
{
    std::lock_guard<std::mutex> lock(g_checkMutex);
    auto it = std::find_if(g_checks.begin(), g_checks.end(), [frame](const DeviceCheck &c) { return c.frame == frame; });
    if (it == g_checks.end()) {
        if (g_checks.size() >= 64u) g_checks.pop_front();   // frames one side never reported
        g_checks.emplace_back();
        it = g_checks.end() - 1;
        it->frame = frame;
    }
    if (game) {
        it->haveGame = true;
        it->field = field;
        it->game = hash;
        it->gameBytes = bytes;
    } else if (!it->havePicture) {
        it->havePicture = true;
        it->picture = hash;
        it->pictureBytes = bytes;
    }
    if (!it->haveGame || !it->havePicture) return;
    std::fprintf(stderr, "[smooth:device] frame=%llu field=%llu bytes=%llu game=%016llx picture=%016llx same=%d\n",
                 static_cast<unsigned long long>(frame), static_cast<unsigned long long>(it->field),
                 static_cast<unsigned long long>(it->gameBytes), static_cast<unsigned long long>(it->game),
                 static_cast<unsigned long long>(it->picture),
                 it->game == it->picture && it->gameBytes == it->pictureBytes ? 1 : 0);
    g_checks.erase(it);
}

// The pictures are drawn on a GS memory of their own (PS2Runtime::pictureGs: the same renderer and graphics device).
// Before a frame's first picture the pages that changed are copied there; the pictures' GIF packets go there and
// are read from there; nothing is drawn, kept or put back on the game's GS. PS2X_SMOOTH_GS2_CHECK=<n> (criterion
// 6c): after every n-th copy the two memories are compared page by page (slow: both are read back) and
// "[smooth:check]" is logged.
unsigned g_gs2Check = 0;
struct Gs2 { uint64_t syncs = 0, pages = 0, refused = 0, checks = 0, differ = 0; double ms = 0.0, longest = 0.0; };
Gs2 g_gs2Stats;
uint64_t g_gs2LastFrame = 0;                        // the frame of the last copy (a break in the frames: all pages)
dw5xl::smooth::FinishedFrames g_finished;
// What a frame end takes as known in advance, checked at the send: the field, the list, the draw environment.
struct Advance { uint64_t frames = 0, wrongField = 0, wrongList = 0, wrongEnv = 0, wrongMode = 0, noEnd = 0, hashed = 0; };
Advance g_advance;
std::vector<uint8_t> g_usedEnv;                     // the draw environment the last frame end took for the coming field
bool g_usedEnvValid = false, g_endTte = false;
double g_endFirstTagMs = 0.0, g_endLastTagMs = 0.0; // the tag times of the frame finished last
struct Built { uint64_t pictures = 0, objects = 0, bones = 0, cameraCopies = 0, unmatched = 0, jumped = 0, cuts = 0; double ms = 0.0; };
Built g_built;
// When the game built the first and the last matrix block of the list it sends next (steady clock, ms): how long a
// finished list waits for the field in which the game sends it. That wait is the game's spare time in that frame.
// "Never slower" (P2.5d) counts the game as held up when it finished a frame with less than a quarter field to
// spare, or missed its field: the reserve that keeps a heavier moment from costing a field.
double g_firstTagMs = 0.0, g_lastTagMs = 0.0;
uint64_t g_lastTimedFrame = 0;                      // the last frame handed to the loop (a break: the frames did not follow)
// Amendment v3.7 (P2.6a): a break in the game's own clock between two frames: the game stood still (the MENU, a save,
// a load) or a state was loaded. Read from the PS2 field clock (dw5xl::smooth::fieldClockBroke) and the runtime's
// count of state loads. After a break the time line starts again (measured 2026-11-11 without this: a quick save
// of 82 ms switched the pictures off for 20 seconds, and the MENU left a head start of 660 ms to be reached), the
// picture GS gets every page, and after a load the frame before is not used for in-between values.
struct ClockWatch {
    bool have = false, pending = false, allPages = false;
    uint64_t field = 0, loads = 0, stops = 0, jumps = 0;
    double instantMs = 0.0;
};
ClockWatch g_clock;
// Amendment v3.18 (P2.5e): FRAME RATE switches the in-between pictures on and off while the game runs. It is taken
// at every frame start (sendN), so all hooks of a frame agree; at 50 every hook only calls the game's own function.
// The tests' PS2X_SMOOTH_PROTO=<n>:rollback[:read] forces them on with its count (g_forced), as before.
bool g_forced = false;
std::atomic<bool> g_on{false};
dw5xl::framerate::Value g_rate;                     // the value in use, taken with g_on
void takeFrameRate()
{
    if (g_forced) {
        g_on.store(true, std::memory_order_relaxed);
        return;
    }
    const dw5xl::framerate::Value v = dw5xl::framerate::inUseNow();
    const bool on = !(v.kind == dw5xl::framerate::Kind::Number && v.hz <= dw5xl::framerate::kOriginal);
    const bool was = g_on.load(std::memory_order_relaxed);
    if (on != was || !(v == g_rate)) {
        std::fprintf(stderr, "[smooth] FRAME RATE %s (screen %d Hz): in-between pictures %s\n",
                     dw5xl::framerate::label(v).c_str(), dw5xl::framerate::screenHz(), on ? "on" : "off");
        if (on && !was) {                           // the frames before were not watched: the line starts again
            g_clock.pending = true;
            g_clock.allPages = true;
            g_clock.have = false;
            g_beforeFrame = ~0ull;
        }
        if (!on && was) ps2x::display_clock::voidFrom(0.0);
    }
    g_rate = v;
    g_on.store(on, std::memory_order_relaxed);
    ps2x::display_clock::setPicturesOn(on);
    // Amendment v3.20: a number is a frame limiter in the window (no picture sooner than one step after the one
    // before); the screen's rate and UNLOCKED have none.
    ps2x::display_clock::setLoopStep(on && v.kind == dw5xl::framerate::Kind::Number && v.hz > dw5xl::framerate::kOriginal
                                         ? 1000.0 / static_cast<double>(v.hz) : 0.0);
    ps2x::display_clock::setLoopUnlocked(on && v.kind == dw5xl::framerate::Kind::Unlocked);
}
bool active() { return g_on.load(std::memory_order_relaxed); }   // v3.18: the pictures are on in this frame

// ---- Amendment v3.20 (approved 2026-11-18): the in-between pictures drawn in a loop, as games draw them ----
// A frame's end plans no pictures. It opens the frame's turn on the pictures' device and hands the loop the pair of
// frames (LoopPair), unchanged until the next frame's end. The loop (loopMain, a thread of its own) draws one picture
// at a time while there is room (fewer than two on their way, display_clock::loopOnTheirWay; at a number of FRAME RATE
// also none waiting to be handed to the screen, dw5xl::smooth::loopRoom), each for the moment it
// is started (dw5xl::smooth::loopT: the time since the newer frame was finished, as a share of a game frame), and the
// window shows each when it is read, a number of FRAME RATE as a frame limiter (display_clock::loopDue).
struct LoopPair {
    uint64_t frame = 0;                             // the newer frame's number
    uint64_t frameField = 0;                        // the field its list is sent in
    uint64_t beforeField = 0;                       // the older frame's (v3.24: the own picture this pair decides)
    double endMs = 0.0;                             // when the game finished it: the moment's origin
    double instantMs = 0.0, beforeInstantMs = 0.0;  // the two frames' instants (t = 1 and t = 0)
    double listMs = 0.0, fieldMs = 20.0;
    dw5xl::smooth::List list;
    dw5xl::smooth::Values now, before;
    bool useGif = false;
    dw5xl::smooth::GifPlan gif;
    std::vector<uint8_t> envThis, envBefore, deflicker;
    bool sameLayout = false;
    std::shared_ptr<DeviceFrame> deviceFrame;       // the frame's turn on the pictures' device
};
struct Loop {
    std::mutex mutex;
    std::condition_variable wake;
    std::shared_ptr<const LoopPair> pair;           // the newest pair; none: nothing to draw
    bool started = false;
};
// Never destroyed: the loop's thread may still wait on it while the program ends (a test run ends with _Exit).
Loop &g_loop = *new Loop;
// Amendment v3.21 (approved 2026-11-18): the pictures' times, from the loop's start of each to its done on the GS side
// (written there, read by the loop).
std::mutex &g_timesMutex = *new std::mutex;
dw5xl::smooth::PictureTimes &g_times = *new dw5xl::smooth::PictureTimes;
void setLoopPair(std::shared_ptr<const LoopPair> pair);
void startLoop(PS2Runtime *runtime);

uint64_t record(dw5xl::smooth::TagKind kind, uint32_t block, uint32_t key, uint32_t model, uint32_t aux,
                const dw5xl::smooth::Camera *camera = nullptr)
{
    g_lastTagMs = ps2x::display_clock::nowMs();
    if (g_firstTagMs == 0.0) g_firstTagMs = g_lastTagMs;
    std::lock_guard<std::mutex> lock(g_tagMutex);
    if (g_recorded.size() >= 8192u) {               // lists that were never sent as a new frame
        g_recorded.erase(g_recorded.begin(), g_recorded.begin() + 4096);
        const uint64_t oldest = g_recorded.front().serial;
        g_recordedCameras.erase(std::remove_if(g_recordedCameras.begin(), g_recordedCameras.end(),
                                               [oldest](const RecordedCamera &c) { return c.serial < oldest; }),
                                g_recordedCameras.end());
    }
    dw5xl::smooth::Tag tag;
    tag.kind = kind;
    tag.block = block & 0x01FFFFF0u;
    tag.key = key;
    tag.model = model;
    tag.aux = aux;
    tag.serial = ++g_tagSerial;
    g_recorded.push_back(tag);
    if (camera) g_recordedCameras.push_back(RecordedCamera{tag.serial, *camera});
    return tag.serial;
}

void objectMatrix(dw5xl::smooth::TagKind kind, const uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t matrix = getRegU32(ctx, 4) & 0x01FFFFFFu;
    if (matrix == 0u || matrix + 0x70u > PS2_RAM_SIZE) return;                 // 0: the builder writes a unit matrix
    const uint32_t builder = kBuilders + (runtime->memory().read32(kBufferIndex) & 1u) * 0x20u;
    uint32_t model;
    std::memcpy(&model, ram + matrix + 0x64u, 4);                              // the model index beside the matrix
    record(kind, runtime->memory().read32(builder), matrix, model, getRegU32(ctx, 5));
}

void matrixBlock(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (active()) objectMatrix(dw5xl::smooth::TagKind::Matrix, ram, ctx, runtime);
    originalMatrixBlock(ram, ctx, runtime);
}

void litBlock(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (active()) objectMatrix(dw5xl::smooth::TagKind::LitMatrix, ram, ctx, runtime);
    originalLitBlock(ram, ctx, runtime);
}

void cameraBlock(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t builder = getRegU32(ctx, 4) & 0x01FFFFFCu, view = getRegU32(ctx, 5);
    if (active() && builder + 4u <= PS2_RAM_SIZE && view < kViews) {
        // The view's matrices as they are now: the block gets copies of them, and other packets of this pass too.
        dw5xl::smooth::Camera camera;
        camera.view = view;
        const auto read = [ram, view](uint32_t address, dw5xl::smooth::Matrix &m) {
            std::memcpy(m.data(), ram + address + view * 0x40u, 64);
        };
        read(kWorldToView, camera.worldToView);
        read(kViewToWorld, camera.viewToWorld);
        read(kScreenProjView, camera.screenProjView);
        read(kClip, camera.clip);
        read(kProjView, camera.projView);
        read(kWideClip, camera.wideClip);
        record(dw5xl::smooth::TagKind::Camera, runtime->memory().read32(builder), view, 0u, getRegU32(ctx, 6), &camera);
    }
    originalCameraBlock(ram, ctx, runtime);
}

// The newest frame's list as our own data: stream, map and the tags that lie in it.
bool captureList(const uint8_t *ram, uint32_t list, bool tte)
{
    if (!dw5xl::smooth::flatten(ram, list, tte, g_list)) return false;
    std::lock_guard<std::mutex> lock(g_tagMutex);
    g_tagsMissing += dw5xl::smooth::resolve(g_recorded, g_list);
    g_tagged += g_list.tags.size();
    // The cameras of this list's camera blocks, each different one once.
    for (const dw5xl::smooth::Tag &tag : g_list.tags) {
        if (tag.kind != dw5xl::smooth::TagKind::Camera) continue;
        for (const RecordedCamera &recorded : g_recordedCameras) {
            if (recorded.serial != tag.serial) continue;
            const bool known = std::any_of(g_list.cameras.begin(), g_list.cameras.end(),
                                           [&](const dw5xl::smooth::Camera &c) {
                                               return c.view == recorded.camera.view &&
                                                      c.screenProjView == recorded.camera.screenProjView &&
                                                      c.projView == recorded.camera.projView &&
                                                      c.worldToView == recorded.camera.worldToView;
                                           });
            if (!known) g_list.cameras.push_back(recorded.camera);
            break;
        }
    }
    // Recordings up to the newest one found belong to this list or to older ones.
    uint64_t newest = 0;
    for (const dw5xl::smooth::Tag &tag : g_list.tags) newest = std::max(newest, tag.serial);
    g_recorded.erase(std::remove_if(g_recorded.begin(), g_recorded.end(),
                                    [newest](const dw5xl::smooth::Tag &tag) { return tag.serial <= newest; }),
                     g_recorded.end());
    g_recordedCameras.erase(std::remove_if(g_recordedCameras.begin(), g_recordedCameras.end(),
                                           [newest](const RecordedCamera &c) { return c.serial <= newest; }),
                            g_recordedCameras.end());
    return true;
}

// The matrix buffers of the characters in use: what a reference to a bone packet points to.
std::vector<dw5xl::smooth::BoneBuffer> boneBuffers(const uint8_t *ram)
{
    std::vector<dw5xl::smooth::BoneBuffer> buffers;
    for (uint32_t slot = 0; slot < kSlotCount; ++slot) {
        const uint32_t at = kSlots + slot * kSlotBytes;
        if (static_cast<int8_t>(ram[at + kSlotActive]) == -1) continue;
        for (uint32_t pair = 0; pair < 2u; ++pair) {
            for (uint32_t turn = 0; turn < 2u; ++turn) {
                uint32_t base;
                std::memcpy(&base, ram + at + kSlotBuffers[pair] + turn * 4u, 4);
                base &= 0x01FFFFFFu;
                if (base == 0u) continue;
                dw5xl::smooth::BoneBuffer buffer;
                buffer.base = base;
                buffer.slot = static_cast<uint16_t>(slot);
                buffer.pair = static_cast<uint8_t>(pair);
                buffers.push_back(buffer);
            }
        }
    }
    return buffers;
}

// DW5XL-DEBUG PS2X_SMOOTH_LISTDUMP=<dir> with PS2X_SMOOTH_LISTDUMP_AT=<field>[:<frames>]: for the first new frames sent
// from that field on (2 unless given), writes list_<field>.bin (the stream), list_<field>.txt (its map and tags) and
// ram_<field>.bin (the 32 MB of game memory at that moment). Game data: for local analysis only.
void dumpList(const uint8_t *ram, uint64_t field)
{
    static const char *dir = std::getenv("PS2X_SMOOTH_LISTDUMP");
    static uint64_t from = ~0ull, left = 0;
    static bool parsed = false;
    if (!dir || !*dir) return;
    if (!parsed) {
        parsed = true;
        if (const char *at = std::getenv("PS2X_SMOOTH_LISTDUMP_AT")) {
            char *rest = nullptr;
            from = std::strtoull(at, &rest, 10);
            left = (rest && *rest == ':') ? std::strtoull(rest + 1, nullptr, 10) : 2u;
        }
    }
    if (field < from || left == 0u) return;
    --left;
    const std::string base = std::string(dir) + "/list_" + std::to_string(field);
    if (FILE *f = std::fopen((base + ".bin").c_str(), "wb")) {
        std::fwrite(g_list.stream.data(), 1, g_list.stream.size(), f);
        std::fclose(f);
    }
    if (FILE *f = std::fopen((base + ".txt").c_str(), "w")) {
        std::fprintf(f, "start %x bytes %zu\n", g_list.start, g_list.stream.size());
        for (const dw5xl::smooth::Span &s : g_list.spans)
            std::fprintf(f, "span %x %x %x %x %u\n", s.source, s.offset, s.bytes, s.tag, unsigned(s.id));
        for (const dw5xl::smooth::Tag &t : g_list.tags)
            std::fprintf(f, "tag %u %x %x %x %x %x %llu\n", unsigned(t.kind), t.block, t.key, t.model, t.aux, t.offset,
                         static_cast<unsigned long long>(t.serial));
        std::fclose(f);
    }
    if (FILE *f = std::fopen((std::string(dir) + "/ram_" + std::to_string(field) + ".bin").c_str(), "wb")) {
        std::fwrite(ram, 1, PS2_RAM_SIZE, f);
        std::fclose(f);
    }
    // The frame start's draw environment packet and the one of the frame start before (as VIF1 streams).
    const std::vector<uint8_t> *const packets[2] = {&g_env, &g_envPrevious};
    const char *const names[2] = {"/env_", "/envprev_"};
    for (int i = 0; i < 2; ++i) {
        if (FILE *f = std::fopen((std::string(dir) + names[i] + std::to_string(field) + ".bin").c_str(), "wb")) {
            std::fwrite(packets[i]->data(), 1, packets[i]->size(), f);
            std::fclose(f);
        }
    }
    std::fprintf(stderr, "[smooth] list of the frame sent in field %llu saved: %zu bytes, %zu map entries, %zu tags\n",
                 static_cast<unsigned long long>(field), g_list.stream.size(), g_list.spans.size(), g_list.tags.size());
}

// A frame whose pictures are to be made: taken at the game's frame end, before its list is sent (v3.6).
struct FrameAt {
    uint64_t number = 0;                            // the frame's number (FinishedFrames)
    bool haveInstant = false;
    double instantMs = 0.0;                         // its instant: the start of the field in which its list is sent
    double fieldMs = 20.0;                          // the length of a PS2 field
    uint64_t sendField = 0;                         // that field
    double takenMs = 0.0;                           // when the list was taken (the game's frame end)
    double spareMs = 0.0;                           // the game's spare time in this frame
};

// DW5XL-DEBUG PS2X_SMOOTH_MEASURE_ONLY=1: the hooks and the log lines, but no pictures at all (the base line of what
// the game does by itself).
bool measureOnly()
{
    static const bool on = [] { const char *v = std::getenv("PS2X_SMOOTH_MEASURE_ONLY"); return v && *v && *v != '0'; }();
    return on;
}

// The list as the DMAC would send it, hashed (criterion 6b). 0: it could not be copied.
uint64_t listHash(const uint8_t *ram, uint32_t list, bool tte)
{
    static dw5xl::smooth::List copy;
    if (!dw5xl::smooth::flatten(ram, list, tte, copy)) return 0u;
    uint64_t h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8u <= copy.stream.size(); i += 8u) {
        uint64_t word;
        std::memcpy(&word, &copy.stream[i], 8);
        h = (h ^ word) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < copy.stream.size(); ++i) h = (h ^ copy.stream[i]) * 1099511628211ull;
    h ^= copy.stream.size();
    return h ? h : 1u;
}

// A frame's pictures, drawn on the picture GS. They are made when the game has finished the frame: one field before
// the game sends the frame's list.
// Amendment v3.20: one picture of the loop at t between the pair's frames, built from the pair's copies (on the loop's
// thread) and handed to the pictures' device. Its end (shown, left out, given up) is heard of by display_clock.
// Amendment v3.23 (M3): `making` counts the pair's pictures in the making; a picture's end (drawn: every packet of it in
// the GS; or given up) takes it out and wakes the loop, which then starts the next one.
void submitLoopPicture(PS2Runtime *runtime, const LoopPair &pair, float t, std::vector<uint8_t> &&body, uint32_t index,
                       double startMs, std::shared_ptr<std::atomic<int>> making)
{
    namespace dc = ps2x::display_clock;
    const uint64_t tag = gsPictureTag(pair.frameField, index, 255u);   // count 255: a picture of the loop
    dc::Timed timed;
    timed.loop = true;
    timed.frame = static_cast<uint32_t>(pair.frame);
    timed.t = t;
    timed.own = t >= 1.0f;
    timed.instantMs = pair.instantMs;
    timed.listMs = pair.listMs;
    timed.queuedMs = dc::nowMs();
    timed.momentMs = pair.beforeInstantMs + static_cast<double>(t) * (pair.instantMs - pair.beforeInstantMs);
    dc::announce(tag, timed);                       // before the picture can be read
    ps2x::PictureDevice::Picture picture;
    picture.frame = pair.frame;
    picture.head = (t < 0.5f && pair.sameLayout) ? pair.envBefore : pair.envThis;
    picture.body = std::move(body);
    picture.tail = pair.deflicker;
    making->fetch_add(1, std::memory_order_acq_rel);
    g_making.started(pair.frame);                   // v3.25 (M2): across pairs
    picture.done = [runtime, shared = pair.deviceFrame, tag, frame = pair.frame, startMs, making](const ps2x::PictureDevice::Result &result) {
        // Amendment v3.23 (M3): the picture is done; the loop may start the next one (woken as setLoopWake wakes it).
        making->fetch_sub(1, std::memory_order_acq_rel);
        g_making.ended(frame);
        { std::lock_guard<std::mutex> lock(g_loop.mutex); }
        g_loop.wake.notify_one();
        if (result.drawn) {
            // Amendment v3.21: every packet is in the GS: the picture's time from the loop's start of it.
            std::lock_guard<std::mutex> guard(g_timesMutex);
            g_times.add(frame, dc::nowMs() - startMs);
        }
        // Amendment v3.25 (M2): read on the memory the frame was opened on (by turns at UNLOCKED).
        GS *memory = runtime->pictureGsForFrame(frame, result.device);
        if (result.drawn && memory && memory->submitPictureRead(shared->captured, tag))
            return;
        // Given up or dropped (the next frame's turn came first), or cut off at its read: it ends here.
        dc::Timed timed;
        if (!dc::take(tag, timed)) return;
        if (dc::logTimeline())
            std::fprintf(stderr, "[smooth:cut] frame=%u t=%.5f\n", timed.frame, timed.t);
        dc::Outcome outcome;
        outcome.timed = timed;
        outcome.startedMs = outcome.readyMs = dc::nowMs();
        outcome.givenUp = true;
        dc::report(outcome);
    };
    // Amendment v3.22 (M3): to the device with the least work (with two on their way, the free one).
    // Amendment v3.25 (M4): at UNLOCKED (the frame's keep 2) to either maker; at a fixed choice to the first only, as
    // with one device (v3.24's rules).
    const bool byTurns = pair.deviceFrame && pair.deviceFrame->keep >= 2u;
    std::vector<ps2x::PictureDevice *> devices;
    for (size_t i = 0, n = byTurns ? runtime->pictureDeviceCount() : 1u; i < n; ++i)
        if (runtime->pictureDeviceReady(i)) // M4: the second once its picture GS exists
            devices.push_back(&runtime->pictureDevice(i));
    devices[ps2x::PictureDevice::leastLoaded(devices)]->submit(std::move(picture));
}

// Amendment v3.20: the loop. While FRAME RATE is above 50 and a pair is there, it starts a picture whenever fewer than
// two are on their way, for the moment it starts; a moment that is not newer than the last one drawn (the newer frame
// reached, t = 1, and the next pair not there yet) waits for the next pair. Nothing is kept from one picture to the
// next but that moment. It stops when the runtime is asked to stop (detached: a test run ends with _Exit).
void loopMain(PS2Runtime *runtime)
{
    namespace dc = ps2x::display_clock;
    using Clock = std::chrono::steady_clock;
    uint32_t index = 0;
    double lastMoment = -1e300;
    double lastStartMs = -1.0;                      // v3.25 (M4): when the loop started the picture before (below 0: none)
    struct Stats {
        uint64_t pictures = 0, pairs = 0, full = 0, reached = 0, notFit = 0, told = 0, making = 0;
        // v3.23 (M4): frames whose first picture was not started (two did not fit), of those decided by the game's
        // device's time (no picture's time known); frames started by the device's time; waits for its reading.
        uint64_t firstNotFit = 0, byDevice = 0, startedByDevice = 0, waitedDevice = 0;
        uint64_t spaced = 0;                        // v3.25 (M4): waits for the spacing of two makers' starts
        double buildMs = 0.0, tSum = 0.0;
        uint64_t lastFrame = ~0ull;
    } stats;
    dw5xl::smooth::InTheMaking inTheMaking;         // v3.23 (M3): the current pair's pictures started and not yet done
    uint64_t lostSeen = 0;
    // Amendment v3.21: a frame for which no picture is started shows its own picture (told to the window once).
    dw5xl::smooth::FramesWithout without;
    uint64_t pairFrame = ~0ull;
    const auto tellOwn = [&stats](uint64_t field) {
        if (field == 0u) return;
        ps2x::display_clock::announceOwnPlace(field, 0.0, true);   // no longer hidden (v3.20's rule without a pair)
        ++stats.told;
    };
    // DW5XL-DEBUG issue 049 (2026-11-18 evening, the owner's comparison of the two ways, "lets compare them prepare
    // both"): PS2X_SMOOTH_QUEUED=1: a number of FRAME RATE keeps up to two pictures on their way, as the screen's rate
    // and UNLOCKED do (v3.20 as committed in 92153c9), instead of starting the next only when the one before has been
    // handed to the screen. In the one program, so both ways run from the same place (the driver's shader cache).
    static const bool queued = [] {
        const char *v = std::getenv("PS2X_SMOOTH_QUEUED");
        return v && *v == '1';
    }();
    std::fprintf(stderr, "[smooth:loop] a number of FRAME RATE: %s\n",
                 queued ? "up to two pictures on their way (PS2X_SMOOTH_QUEUED=1)"
                        : "the next picture when the one before has been handed to the screen");
    std::unique_lock<std::mutex> lock(g_loop.mutex);
    while (!runtime->isStopRequested()) {
        const std::shared_ptr<const LoopPair> pair = g_loop.pair;
        if (!pair || !active()) {
            g_loop.wake.wait_for(lock, std::chrono::milliseconds(20));
            continue;
        }
        if (pair->frame != pairFrame) {
            pairFrame = pair->frame;
            // v3.24: the pair decides its older frame's own picture; the pair before had no picture: its older frame's own
            tellOwn(without.newPair(pair->frame, pair->frameField, pair->beforeField));
        }
        const double now = dc::nowMs();
        uint64_t lost = 0;
        int notHanded = 0;
        const int onTheirWay = dc::loopOnTheirWay(now, &lost, &notHanded);
        // Amendment v3.23 (M3): one picture after another: none is started while one of this pair is in the making.
        const std::shared_ptr<std::atomic<int>> making = inTheMaking.of(pair->frame);
        // Amendment v3.25 (M2): at UNLOCKED (the pair's keep 2) a picture may run past the next frame end: one picture
        // after another across pairs, room for one more than the makers.
        const bool byTurns = pair->deviceFrame && pair->deviceFrame->keep >= 2u;
        if (byTurns) {
            // Amendment v3.25 (M4): every ready maker at UNLOCKED (devicesFor: two where the PC has the processors),
            // a start at least half the expected making time after the start before (one measured time, fact 6).
            const int makers = dw5xl::smooth::loopMakers(true, readyMakers(runtime));
            const int across = static_cast<int>(g_making.count(pair->frame, pair->deviceFrame->keep));
            double expected = 0.0;
            if (makers > 1) {
                std::lock_guard<std::mutex> guard(g_timesMutex);
                expected = g_times.expected(pair->frame);
            }
            const double since = lastStartMs < 0.0 ? -1.0 : now - lastStartMs;
            if (!dw5xl::smooth::loopStartUnlocked(makers, across, onTheirWay, since, expected)) {
                const double spacedFrom = dw5xl::smooth::loopSpacedFromMs(makers, lastStartMs, expected);
                if (onTheirWay >= dw5xl::smooth::loopOnTheirWayUnlocked(makers)) {
                    ++stats.full;
                } else if (across < makers && spacedFrom >= 0.0) {
                    // Only the spacing holds it: woken when it allows the start (or earlier, when one ends or is done).
                    ++stats.spaced;
                    const double waitMs = std::clamp(spacedFrom - now, 0.05, 5.0);
                    g_loop.wake.wait_for(lock, std::chrono::microseconds(static_cast<int64_t>(waitMs * 1000.0)));
                    continue;
                } else {
                    ++stats.making;
                }
                g_loop.wake.wait_for(lock, std::chrono::milliseconds(5));   // woken when one ends or is done
                continue;
            }
        } else {
            const int stillMaking = making->load(std::memory_order_acquire);
            const bool number = !queued && dc::loopStep() > 0.0;
            if (!dw5xl::smooth::loopRoom(onTheirWay, notHanded, number, stillMaking)) {
                if (dw5xl::smooth::loopRoom(onTheirWay, notHanded, number, 0)) ++stats.making;   // only the making held it
                else ++stats.full;
                g_loop.wake.wait_for(lock, std::chrono::milliseconds(5));   // woken when one ends or is done
                continue;
            }
        }
        const double t = dw5xl::smooth::loopT(now, pair->endMs, pair->fieldMs);
        const double moment = pair->beforeInstantMs + t * (pair->instantMs - pair->beforeInstantMs);
        if (moment <= lastMoment + 0.01) {
            ++stats.reached;
            g_loop.wake.wait_for(lock, std::chrono::milliseconds(1));   // woken by the next pair
            continue;
        }
        // Amendment v3.23 (M4): a frame that was told to show its own picture gets no in-between picture afterwards.
        // (v3.25: at UNLOCKED nothing is told within a pair: a pair without a picture is told at the next one.)
        if (!byTurns && without.told()) {
            g_loop.wake.wait_for(lock, std::chrono::milliseconds(2));   // woken by the next pair
            continue;
        }
        // Amendment v3.21: only a picture the device can finish before the next frame's end (which gives up what is
        // not through): now plus the mean time of this frame's and the last frame's pictures.
        // Amendment v3.23 (M4): a frame's first picture only where two fit, one after the other; and where neither
        // frame had a picture, the time the game's own device needed for a frame's work stands in for the mean (read
        // when that device passes this frame's end; until then the loop waits). Nothing known: no picture.
        double pictures = 0.0;
        {
            std::lock_guard<std::mutex> guard(g_timesMutex);
            pictures = g_times.expected(pair->frame);
        }
        const bool deviceRead = pair->deviceFrame && pair->deviceFrame->gameRead.load(std::memory_order_acquire);
        const double device = deviceRead ? pair->deviceFrame->gameMs : dw5xl::smooth::kNoTime;
        const bool first = !without.anyStarted();
        // Amendment v3.25 (M2): at UNLOCKED no picture has to end before the frame's turn: started.
        const dw5xl::smooth::Start start = byTurns ? dw5xl::smooth::Start::Yes
            : dw5xl::smooth::loopStart(now, pair->endMs + pair->fieldMs, pictures, deviceRead, device, first);
        if (start == dw5xl::smooth::Start::Wait) {
            ++stats.waitedDevice;
            g_loop.wake.wait_for(lock, std::chrono::milliseconds(1));   // woken when the game's device is read
            continue;
        }
        if (first && dc::logTimeline())
            // One line a frame, at the decision on its first picture (the probes read the frames' kinds from it).
            std::fprintf(stderr, "[smooth:first] frame=%llu after=%.3f pictures=%.3f device=%.3f start=%d\n",
                         static_cast<unsigned long long>(pair->frame), now - pair->endMs, pictures, device,
                         start == dw5xl::smooth::Start::Yes ? 1 : 0);
        if (start == dw5xl::smooth::Start::No) {
            ++stats.notFit;
            if (first) {
                ++stats.firstNotFit;
                if (!(pictures > 0.0)) ++stats.byDevice;
            }
            tellOwn(without.noRoom());                                  // none started for this frame: its own
            g_loop.wake.wait_for(lock, std::chrono::milliseconds(2));   // woken by the next pair
            continue;
        }
        if (first && !(pictures > 0.0)) ++stats.startedByDevice;
        // Amendment v3.24: the pair's first picture hides the older frame's own picture (it is on screen in the same
        // stretch of time as this pair's pictures); told before the picture can reach the window.
        if (const uint64_t hide = without.started())
            dc::announceOwnPlace(hide, 0.0, false);
        lastMoment = moment;
        lastStartMs = now;
        lock.unlock();
        const auto t0 = Clock::now();
        std::vector<uint8_t> body;
        dw5xl::smooth::build(pair->list, pair->now, pair->before, static_cast<float>(t), body, nullptr,
                             pair->useGif ? &pair->gif : nullptr);
        stats.buildMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (!runtime->isStopRequested())
            submitLoopPicture(runtime, *pair, static_cast<float>(t), std::move(body), index % 255u + 1u, now, making);
        ++index;
        ++stats.pictures;
        stats.tSum += t;
        if (pair->frame != stats.lastFrame) {
            stats.lastFrame = pair->frame;
            ++stats.pairs;
        }
        if (stats.pictures % 500u == 0u) {
            const double n = static_cast<double>(stats.pictures);
            std::fprintf(stderr, "[smooth:loop] %llu pictures for %llu pairs of frames (%.2f a pair), t %.3f on average, "
                         "build %.3f ms each; waited for room %llu times, for the next pair %llu times; %llu pictures lost "
                         "without an end heard of; not started for want of time %llu times (v3.21), frames shown with "
                         "their own picture %llu; waited for the picture before %llu times (v3.23); frames without a "
                         "first picture because two did not fit %llu, %llu of them by the game's device's time; frames "
                         "started by the game's device's time %llu; waited for its reading %llu times (v3.23 M4); "
                         "waited for the spacing of two makers %llu times (v3.25 M4)\n",
                         static_cast<unsigned long long>(stats.pictures), static_cast<unsigned long long>(stats.pairs),
                         n / static_cast<double>(std::max<uint64_t>(stats.pairs, 1u)), stats.tSum / n, stats.buildMs / n,
                         static_cast<unsigned long long>(stats.full), static_cast<unsigned long long>(stats.reached),
                         static_cast<unsigned long long>(lost - lostSeen), static_cast<unsigned long long>(stats.notFit),
                         static_cast<unsigned long long>(stats.told), static_cast<unsigned long long>(stats.making),
                         static_cast<unsigned long long>(stats.firstNotFit), static_cast<unsigned long long>(stats.byDevice),
                         static_cast<unsigned long long>(stats.startedByDevice),
                         static_cast<unsigned long long>(stats.waitedDevice),
                         static_cast<unsigned long long>(stats.spaced));
            lostSeen = lost;
            const uint64_t last = stats.lastFrame;
            stats = Stats{};
            stats.lastFrame = last;
        }
        lock.lock();
    }
}

void startLoop(PS2Runtime *runtime)
{
    {
        std::lock_guard<std::mutex> lock(g_loop.mutex);
        if (g_loop.started) return;
        g_loop.started = true;
    }
    ps2x::display_clock::setLoopWake([] {
        { std::lock_guard<std::mutex> lock(g_loop.mutex); }   // so a wake between the loop's check and its wait is not lost
        g_loop.wake.notify_one();
    });
    std::thread(loopMain, runtime).detach();
    std::fprintf(stderr, "[smooth:loop] the in-between pictures are drawn in a loop (amendment v3.20)\n");
}

void setLoopPair(std::shared_ptr<const LoopPair> pair)
{
    {
        std::lock_guard<std::mutex> lock(g_loop.mutex);
        g_loop.pair = std::move(pair);
    }
    g_loop.wake.notify_one();
}

void makePictures(uint8_t *ram, PS2Runtime *runtime, uint32_t list, bool tte, const FrameAt &at)
{
    // Amendment v3.20: the loop draws only from a pair this frame end hands it; until then, nothing (a frame that
    // returns early below, another scene, a break: the game's own pictures are shown).
    setLoopPair(nullptr);
    using Clock = std::chrono::steady_clock;
    namespace dc = ps2x::display_clock;
    g_newFrames = at.number;
    const bool haveInstant = at.haveInstant;
    const double instantMs = at.instantMs, listMs = at.takenMs, spareMs = at.spareMs;
    // The instant of the frame before (amendment v3.14: a picture's game moment lies between the two).
    const double beforeInstantMs = g_clock.have && haveInstant && instantMs > g_clock.instantMs ? g_clock.instantMs
                                                                                                : instantMs - at.fieldMs;
    // Amendment v3.24: the field the frame before's list was sent in (its own picture is decided by this frame's pair).
    const uint64_t beforeSendField = g_clock.have ? g_clock.field : 0u;
    {
        // A break in the game's own clock since the frame before (g_clock, above).
        const uint64_t loads = runtime->stateLoadCount();
        const bool loaded = loads != g_clock.loads;
        const bool stood = haveInstant && g_clock.have &&
                           dw5xl::smooth::fieldClockBroke(g_clock.field, g_clock.instantMs, at.sendField, instantMs, at.fieldMs);
        if (loaded || stood) {
            const double apart = g_clock.have ? instantMs - g_clock.instantMs : 0.0;
            std::fprintf(stderr, "[smooth:break] frame=%llu field=%llu before=%llu apart=%.1f kind=%s\n",
                         static_cast<unsigned long long>(at.number), static_cast<unsigned long long>(at.sendField),
                         static_cast<unsigned long long>(g_clock.field), apart, loaded ? "load" : "stood");
            g_clock.pending = true;                 // the time line starts again with this frame
            g_clock.allPages = true;                // the picture GS gets every page with its next copy
            ++(loaded ? g_clock.jumps : g_clock.stops);
            if (loaded) g_beforeFrame = ~0ull;      // the frame before is not this frame's in game time
        }
        g_clock.loads = loads;
        if (haveInstant) {
            g_clock.have = true;
            g_clock.field = at.sendField;
            g_clock.instantMs = instantMs;
        }
    }
    // The latest frame start's deflicker packet stands in for the one that will copy this frame's drawing (two frame
    // starts on). That holds only while the scene kind is steady: the first frame after a change (menu to battle, a
    // state load) has a frame start of another kind before it (another packet size) and gets no pictures.
    if (!g_envOk || g_startRawPrevious.empty() || g_startRawPrevious.size() != g_startRaw.size()) {
        ++g_noStart;
        return;
    }
    // In-between values are for battles (the spec): menus and other scenes get no pictures. PS2X_SMOOTH_ALL_SCENES=1
    // (DW5XL-DEBUG) lifts that, as the prototype was before P2.5.
    static const bool allScenes = [] { const char *v = std::getenv("PS2X_SMOOTH_ALL_SCENES"); return v && *v && *v != '0'; }();
    if (!allScenes && !(g_battleStart && g_battleStartPrevious)) {
        ++g_noStart;
        return;
    }
    // The frame start before may be another scene's (menu to battle, a state load): its packet then sets another
    // buffer layout, and a picture drawn with it would clear and draw where this scene keeps other things (found
    // 2026-11-10: the battle's textures were cleared). It is used only when it differs from the latest one in
    // nothing but the offset (the packet's quadword 4, XYOFFSET_1).
    const auto sameLayout = [] {
        if (g_envPrevious.size() != g_env.size() || g_env.size() < 0x60u) return false;
        return std::memcmp(g_envPrevious.data(), g_env.data(), 0x40u) == 0 &&
               std::memcmp(g_envPrevious.data() + 0x50u, g_env.data() + 0x50u, g_env.size() - 0x50u) == 0;
    };
    // Which packets are this frame's. At the frame end (v3.6) this frame's start has not come yet: the game puts one
    // of two draw environments by the field's parity (FUN_001429e0 reads the field bit at every VBlank), so the
    // coming field's is the one of two frame starts ago, the latest is the frame before's, and the deflicker packet
    // is the latest one. That needs both starts to be the battle's (checked here); the send checks afterwards that
    // the game did put that environment ("known in advance").
    if (!sameLayout()) {
        ++g_noStart;
        return;
    }
    const std::vector<uint8_t> &envThis = g_envPrevious, &envBefore = g_env;
    const std::vector<uint8_t> &deflicker = g_startRaw;
    // Every picture: the draw environment with the clear, the list (with in-between values), the deflicker packet.
    // The game draws each frame for one field, half a line apart from the frame before (the draw environment's
    // offset). An in-between picture is drawn as the nearer of its two game frames is: up to half way with the frame
    // before's draw environment, then with this frame's. So at t = 0 it is the frame before's picture and at t = 1
    // this frame's, as the game drew them.
    const auto headFor = [&](float t) -> std::vector<uint8_t> {
        return (t < 0.5f && sameLayout()) ? envBefore : envThis;
    };
    {
        const auto t0 = Clock::now();
        if (!captureList(ram, list, tte)) {
            ++g_failed;
            return;
        }
        const auto t1 = Clock::now();
        dumpList(ram, runtime->eeScheduler().currentVSyncTick());
        dw5xl::smooth::extract(g_list, boneBuffers(ram), g_now);
        if (g_beforeFrame + 1u != g_newFrames) g_before = dw5xl::smooth::Values{};   // not the frame before this one
        g_gifPlan = dw5xl::smooth::GifPlan{};
        if (g_gif && g_beforeFrame + 1u == g_newFrames && !g_listBefore.stream.empty()) {
            const auto planStart = Clock::now();
            dw5xl::smooth::planGif(g_listBefore, g_list, g_gifLimit, g_gifPlan);
            g_gifTotals.ms += std::chrono::duration<double, std::milli>(Clock::now() - planStart).count();
            ++g_gifTotals.frames;
            g_gifTotals.gifParts += g_gifPlan.gifParts;
            g_gifTotals.gifBytes += g_gifPlan.gifBytes;
            g_gifTotals.pairs += g_gifPlan.pairs.size();
            g_gifTotals.pairedBytes += g_gifPlan.pairedBytes;
            g_gifTotals.alone += g_gifPlan.alone;
            g_gifTotals.size += g_gifPlan.refusedSize;
            g_gifTotals.shape += g_gifPlan.refusedShape;
            g_gifTotals.state += g_gifPlan.refusedState;
            g_gifTotals.moved += g_gifPlan.refusedMoved;
            g_gifTotals.differing += g_gifPlan.differing;
            g_gifTotals.held += g_gifPlan.held;
            g_gifTotals.largestMove = std::max(g_gifTotals.largestMove, g_gifPlan.largestMove);
            g_gifTotals.largestRefusedMove = std::max(g_gifTotals.largestRefusedMove, g_gifPlan.largestRefusedMove);
            // DW5XL-DEBUG PS2X_SMOOTH_TRACE=1: every frame's plan, for the measurement of the limit.
            if (g_trace)
                std::fprintf(stderr, "[smooth:gif:frame] field=%llu parts=%u pairs=%zu alone=%u size=%u shape=%u state=%u moved=%u "
                             "writes=%u held=%u move=%.1f refusedMove=%.1f\n",
                             static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), g_gifPlan.gifParts,
                             g_gifPlan.pairs.size(), g_gifPlan.alone, g_gifPlan.refusedSize, g_gifPlan.refusedShape,
                             g_gifPlan.refusedState, g_gifPlan.refusedMoved, g_gifPlan.differing, g_gifPlan.held,
                             g_gifPlan.largestMove, g_gifPlan.largestRefusedMove);
        }
        g_copyMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
        g_valuesMs += std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
        ++g_copied;
    }
    PS2Memory &mem = runtime->memory();
    // The frame's pictures: streams of our own, built here (the game thread is waiting for its field) and handed to
    // their device one by one as each is built: the first is on its way while the next is being built (v3.6: nothing
    // finished waits). Before the first one the changed pages are copied into the picture GS.
    // The frame's list is sent in this field; its pictures belong to the next one (shown before the game's own).
    const uint64_t frameField = at.sendField;
    unsigned count = 0, queued = 0;                 // the pictures this frame gets (set before the first), and those handed over
    std::shared_ptr<DeviceFrame> deviceFrame;       // what this frame's pictures share on their device
    // The frame's turn on the pictures' device, opened before its first picture (v3.20: at the frame end, for the loop).
    const auto openTurn = [&]() -> std::shared_ptr<DeviceFrame> {
        {
            g_usedEnv = envThis;                    // checked at the send against the environment the game puts
            g_usedEnvValid = true;
            // All pages when the frames did not follow one another (another scene in between) or the game's
            // clock broke (a state load, the MENU with a change of settings; g_clock). The GS says "all pages"
            // itself after a load or a change of scale (GS::takeWrittenPages); this does not rely on it.
            // Amendment v3.25 (M2): at UNLOCKED the frame's pictures are kept for two frames, on the memory of the
            // frame's parity; a change of keep gives every page with the next copy.
            const unsigned keep = keepFor(runtime);
            const bool everything = g_gs2LastFrame + 1u != g_newFrames || g_clock.allPages || keep != g_lastKeep;
            g_clock.allPages = false;
            g_gs2LastFrame = g_newFrames;
            g_lastKeep = keep;
            const uint64_t copyFrame = g_newFrames;
            std::function<void()> copyPages = [runtime, everything, frameField, keep, copyFrame] {
                const auto t0 = Clock::now();
                uint32_t pages = 0, differ = 0;
                const bool check = g_gs2Check != 0u && (g_gs2Stats.syncs + 1u) % g_gs2Check == 0u;
                bool ok = false;
                if (keep >= 2u) {
                    if (everything) g_pagesByTurns.reset();
                    ok = runtime->syncPictureGsFor(copyFrame, dw5xl::smooth::pictureMemoryFor(copyFrame),
                        [copyFrame](const PS2Runtime::PictureGsPages &game, const PS2Runtime::PictureGsPages &own) {
                            return g_pagesByTurns.atFrameEnd(copyFrame, game, own);
                        }, &pages, check ? &differ : nullptr);
                } else {
                    if (everything) g_pagesByTurns.reset();
                    ok = runtime->syncPictureGs(everything, &pages, check ? &differ : nullptr);
                }
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                Gs2 &s = g_gs2Stats;
                if (!ok) ++s.refused;
                ++s.syncs;
                s.pages += pages;
                if (!check) {                   // a check reads both memories back: not the copy's own time
                    s.ms += ms;
                    s.longest = std::max(s.longest, ms);
                } else {
                    ++s.checks;
                    s.differ += differ;
                    // Criterion 6c (amendment v3.7) reads this line: one per comparison.
                    std::fprintf(stderr, "[smooth:check] copy=%llu field=%llu pages=%u differ=%u\n",
                                 static_cast<unsigned long long>(s.syncs),
                                 static_cast<unsigned long long>(frameField), pages, ok ? differ : 512u);
                }
                if (s.syncs % 250u == 0u)
                    std::fprintf(stderr, "[smooth:gs2] %llu copies into the picture GS: %.1f pages each, %.3f ms average "
                                 "(%.3f longest); %llu refused; compared %llu times, %llu pages different\n",
                                 static_cast<unsigned long long>(s.syncs), static_cast<double>(s.pages) / 250.0,
                                 s.ms / 250.0, s.longest, static_cast<unsigned long long>(s.refused),
                                 static_cast<unsigned long long>(s.checks), static_cast<unsigned long long>(s.differ)),
                    s.pages = 0, s.ms = 0.0, s.longest = 0.0;
            };
            // One job in the game's device queue (addition 2): the display registers are read in the order of the
            // game's writes, and the game's VIF1/VU1 state as it is there is the pictures' start (their VIF1/VU1
            // work begins). From there, in the game's GS stream: the page copy, after which the GS side reads this
            // frame's packets.
            deviceFrame = std::make_shared<DeviceFrame>();
            deviceFrame->keep = keep;
            // Amendment v3.25 (M3): the frame's memory, noted before any of its pictures is handed over (their
            // packets go to that memory's reader).
            runtime->notePictureFrameMemory(g_newFrames, keep >= 2u ? dw5xl::smooth::pictureMemoryFor(g_newFrames) : 0u);
            const uint64_t frame = g_newFrames;
            auto job = [runtime, frame, frameField, shared = deviceFrame, copyPages] {
                // Amendment v3.23 (M4): the game's device has done everything sent before this frame's end: its work
                // since the frame end before is a frame's VIF1/VU1 work (the frame before's list). The loop waits for
                // this where no picture's time is known.
                shared->gameMs = g_gameDevice.atFrameEnd(frame, ps2x::device::stats(runtime->memory()).workerBusyNs);
                shared->gameRead.store(true, std::memory_order_release);
                { std::lock_guard<std::mutex> lock(g_loop.mutex); }
                g_loop.wake.notify_one();
                shared->captured = runtime->gs().captureFieldScanoutRequest(frameField + 1u);
                // Amendment v3.22 (M3): every pictures' device starts this frame's pictures from the same copy.
                // Amendment v3.25 (M2): and keeps them for the frame's keep (set before its start is taken).
                for (size_t i = 0, n = runtime->pictureDeviceCount(); i < n; ++i) {
                    runtime->pictureDevice(i).setKeepFrames(shared->keep);
                    runtime->pictureDevice(i).takeStart(frame, runtime->memory().m_vif1, runtime->vu1());
                }
                runtime->gifArbiter().submitCall([runtime, frame, copyPages] {
                    runtime->pictureDevice().open(frame, copyPages);
                });
            };
            if (!ps2x::device::submitGsCall(mem, job)) job();
            if (g_trace)
                std::fprintf(stderr, "[smooth:trace] pictures field %llu deflicker packet %016llx\n",
                             static_cast<unsigned long long>(frameField),
                             static_cast<unsigned long long>(g_startHash));
        }
        return deviceFrame;
    };
    const auto finished = [&](float t, const std::vector<uint8_t> &body, const dc::Timed *info = nullptr) {
        if (queued == 0u) openTurn();
        const unsigned index = queued++;
        const uint64_t tag = g_read ? gsPictureTag(frameField, index + 1u, count) : 0u;
        if (g_read && info) {
            dc::Timed timed = *info;
            timed.queuedMs = dc::nowMs();
            dc::announce(tag, timed);               // before the picture can be read
        }
        ps2x::PictureDevice::Picture picture;
        picture.frame = g_newFrames;
        picture.head = headFor(t);
        picture.body = body;
        picture.tail = deflicker;
        picture.hashBody = g_device2Check && index == 0u;
        // Amendment v3.17, fix 4: a picture whose place on the time line has passed when its turn to start comes
        // is not started.
        if (g_read && info && info->atMs > 0.0) picture.notAfterMs = info->atMs;
        picture.done =[runtime, shared = deviceFrame, tag, frame = g_newFrames, read = g_read,
                        check = picture.hashBody](const ps2x::PictureDevice::Result &result) {
            if (check && result.drawn) deviceCheck(frame, false, 0u, result.bodyHash, result.bodyBytes);
            if (!read) return;
            // Amendment v3.9: the read is refused when the three reads before it are unfinished on the graphics
            // card (nothing waits for the card on a picture's behalf): the picture is cut off, as below.
            GS *memory = runtime->pictureGsForFrame(frame, result.device);   // v3.25 (M2)
            if (result.drawn && memory && memory->submitPictureRead(shared->captured, tag))
                return;
            // Given up or dropped (the next frame's end or its page copy came first), cut off before its
            // drawing or at its read (no place for its read), or not started because its place had passed
            // (v3.17, fix 4): it is reported as not shown, so its frame's account closes.
            dc::Timed timed;
            if (!dc::take(tag, timed)) return;
            if (dc::logTimeline())
                std::fprintf(stderr, "[smooth:%s] refresh=%lld at=%.3f frame=%u t=%.5f\n", result.skipped ? "skip" : "cut",
                             static_cast<long long>(timed.refresh), timed.atMs, timed.frame, timed.t);
            dc::Outcome outcome;
            outcome.timed = timed;
            outcome.startedMs = outcome.readyMs = dc::nowMs();
            outcome.givenUp = true;
            outcome.skipped = result.skipped;
            dc::report(outcome);
        };
        // Amendment v3.22 (M4): frames take turns on the devices (even frames the first), so criterion 6d's check
        // (PS2X_SMOOTH_DEVICE2_CHECK) covers each device.
        const size_t device = runtime->pictureDeviceCount() > 1u && runtime->pictureDeviceReady(1u) ? g_newFrames % 2u : 0u;
        runtime->pictureDevice(device).submit(std::move(picture));
    };
    if (g_blendedOnly) {
        const bool haveBefore = g_beforeFrame + 1u == g_newFrames && !g_listBefore.stream.empty();
        dw5xl::smooth::BuildStats stats;
        std::vector<uint8_t> atZero, beforeOnly;
        if (haveBefore) dw5xl::smooth::build(g_list, g_now, g_before, 0.0f, atZero, &stats, g_gif ? &g_gifPlan : nullptr);
        if (haveBefore && !stats.cut) {
            dw5xl::smooth::SharedStats shared;
            const auto t0 = Clock::now();
            dw5xl::smooth::sharedOnly(g_listBefore, g_list, atZero, beforeOnly, &shared, &g_now, &g_before);
            const auto add = [](dw5xl::smooth::SharedStats::Why &to, const dw5xl::smooth::SharedStats::Why &from) {
                to.fresh += from.fresh;
                to.jumped += from.jumped;
                to.outOfPlace += from.outOfPlace;
                to.program += from.program;
                to.different += from.different;
            };
            add(g_shared.objects, shared.objects);
            add(g_shared.cameras, shared.cameras);
            add(g_shared.bones, shared.bones);
            if (shared.hasExample && g_shared.examples++ < 6u) {
                static const char *const kinds[3] = {"object block", "camera block", "bone packet"};
                std::fprintf(stderr, "[smooth] blended content only: a %s of the frame sent in field %llu is not the frame "
                             "before's at t = 0: %u words differ, the first is word %u (%08x, in the list before %08x)\n",
                             kinds[shared.exampleKind % 3u],
                             static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), shared.exampleWords,
                             shared.exampleWord, shared.exampleNow, shared.exampleBefore);
            }
            g_shared.ms += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            count = 2u;
            finished(0.0f, beforeOnly);
            finished(0.0f, atZero);
            ++g_shared.frames;
            g_shared.objectBlocks += shared.objectBlocks;
            g_shared.cameraBlocks += shared.cameraBlocks;
            g_shared.bonePackets += shared.bonePackets;
            g_shared.otherInline += shared.otherInline;
            g_shared.otherReferences += shared.otherReferences;
            g_shared.otherInlineBytes += shared.otherInlineBytes;
            g_shared.otherReferenceBytes += shared.otherReferenceBytes;
            g_shared.partsNow += shared.partsNow;
            g_shared.partsBefore += shared.partsBefore;
            g_shared.shared += shared.shared;
            g_shared.bytesNow += shared.bytesNow;
            g_shared.sharedBytes += shared.sharedBytes;
        } else if (haveBefore) {
            ++g_shared.cuts;
        }
    } else {
        const auto make = [&](float t, const dc::Timed *info = nullptr) {
            std::vector<uint8_t> built;
            const auto t0 = Clock::now();
            dw5xl::smooth::BuildStats stats;
            dw5xl::smooth::build(g_list, g_now, g_before, t, built, &stats, g_gif ? &g_gifPlan : nullptr);
            g_built.ms += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            ++g_built.pictures;
            g_built.objects += stats.objects;
            g_built.bones += stats.bones;
            g_built.cameraCopies += stats.cameraCopies;
            g_built.unmatched += stats.unmatched;
            g_built.jumped += stats.jumped;
            g_built.cuts += stats.cut ? 1u : 0u;
            finished(t, built, info);
        };
        dc::Grid grid;
        if (g_show && g_fixedT < 0.0f && g_read && haveInstant && dc::published(grid)) {
            // Amendment v3.20 (approved 2026-11-18): the pictures are drawn in a loop, one at a time, each for the
            // moment it is started (loopMain). This frame end plans none: it opens the frame's turn on the pictures'
            // device and hands the loop the pair of frames, unchanged until the next frame end. Amendment v3.24: the
            // pair's first picture hides the frame before's own picture (the window: display_clock::ownShownInLoop).
            const bool restart = g_lastTimedFrame + 1u != g_newFrames || g_clock.pending;
            g_clock.pending = false;
            g_lastTimedFrame = g_newFrames;
            if (restart)
                dc::voidFrom(0.0);                  // pictures of the frames before a break are not shown
            {
                std::vector<dc::Outcome> outcomes;  // nothing chooses from them any more (v3.20)
                dc::takeOutcomes(outcomes);
            }
            // A frame without the frame before (the first after a break, another scene before it) has nothing to
            // blend with: no pair, and its own picture is shown.
            if (g_beforeFrame + 1u == g_newFrames) {
                auto pair = std::make_shared<LoopPair>();
                pair->frame = g_newFrames;
                pair->frameField = frameField;
                pair->beforeField = beforeSendField;
                pair->endMs = listMs;               // the frame end (FrameAt::takenMs)
                pair->instantMs = instantMs;
                pair->beforeInstantMs = beforeInstantMs;
                pair->listMs = listMs;
                pair->fieldMs = at.fieldMs;
                pair->list = g_list;
                pair->now = g_now;
                pair->before = g_before;
                pair->useGif = g_gif;
                if (g_gif) pair->gif = g_gifPlan;
                pair->envThis = envThis;
                pair->envBefore = envBefore;
                pair->sameLayout = sameLayout();
                pair->deflicker = deflicker;
                pair->deviceFrame = openTurn();
                queued = 1u;                        // the frame's turn is open: the frame's logs below are written
                // Amendment v3.24: nothing is hidden here. The pair's first picture, when the loop starts it, hides the
                // frame before's own picture (loopMain; v3.20 hid this frame's own picture here).
                startLoop(runtime);
                setLoopPair(std::move(pair));
            }
        } else {
            // DW5XL-DEBUG PS2X_SMOOTH_EVERY=<n>: pictures only for every n-th frame (for the proofs at a scale where
            // a picture before every game frame does not fit and the game would miss fields).
            static const unsigned every = [] {
                const char *v = std::getenv("PS2X_SMOOTH_EVERY");
                return v && *v ? static_cast<unsigned>(std::max(1, std::atoi(v))) : 1u;
            }();
            const unsigned made = g_newFrames % every == 0u ? g_copies : 0u;
            count = made;
            for (unsigned i = 0; i < made; ++i) {
                // Picture i of n between the frame before (t = 0) and this frame (t = 1).
                make(g_fixedT >= 0.0f ? g_fixedT : static_cast<float>(i + 1u) / static_cast<float>(g_copies + 1u));
            }
        }
    }
    const auto keepForNextFrame = [] {
        g_before = std::move(g_now);
        g_beforeFrame = g_newFrames;
        if (g_blendedOnly || g_gif) g_listBefore = std::move(g_list);
    };
    if (queued == 0u) {                             // nothing was drawn
        keepForNextFrame();
        return;
    }
    if ((g_frames + 1u) % 250u == 0u) {
        // Amendment v3.22: the devices' totals together.
        ps2x::PictureDevice::Totals now;
        for (size_t i = 0, count = runtime->pictureDeviceCount(); i < count; ++i) {
            const ps2x::PictureDevice::Totals one = runtime->pictureDevice(i).totals();
            now.pictures += one.pictures;
            now.givenUp += one.givenUp;
            now.skipped += one.skipped;
            now.dropped += one.dropped;
            now.workNs += one.workNs;
            now.bytes += one.bytes;
            now.givenUpNs += one.givenUpNs;
            now.setupNs += one.setupNs;
            now.vu1Ns += one.vu1Ns;
            now.gifNs += one.gifNs;
        }
        const ps2x::PictureDevice::Totals &was = g_device2Before;
        const GifArbiter::SideTotals side = runtime->pictureSideTotals(); // v3.22 (M4): the readers'
        const double n = static_cast<double>(std::max<uint64_t>(now.pictures - was.pictures, 1u));
        std::fprintf(stderr, "[smooth:device2] %llu pictures on their own device, %llu given up, %llu dropped on the GS "
                     "side; per picture: VIF1 and VU1 %.3f ms, the GS's reading of its packets %.3f ms (%.0f packets; the "
                     "game went first %.2f times), %.2f MB of packets\n",
                     static_cast<unsigned long long>(now.pictures - was.pictures),
                     static_cast<unsigned long long>(now.givenUp - was.givenUp),
                     static_cast<unsigned long long>(now.dropped - was.dropped),
                     static_cast<double>(now.workNs - was.workNs) / 1e6 / n,
                     static_cast<double>(side.ns - g_sideBefore.ns) / 1e6 / n,
                     static_cast<double>(side.packets - g_sideBefore.packets) / n,
                     static_cast<double>(side.gaveWay - g_sideBefore.gaveWay) / n,
                     static_cast<double>(now.bytes - was.bytes) / 1048576.0 / n);
        // Amendment v3.22 M2: the work spent on pictures given up; DW5XL-DEBUG PS2X_SMOOTH_PROFILE=1: a drawn
        // picture's VIF1/VU1 work in parts (the VIF1 unit's own is what the other parts leave).
        const uint64_t givenUp = now.givenUp - was.givenUp, work = now.workNs - was.workNs;
        const uint64_t setup = now.setupNs - was.setupNs, vu1 = now.vu1Ns - was.vu1Ns, gif = now.gifNs - was.gifNs;
        std::fprintf(stderr, "[smooth:device2:parts] given up: %llu pictures, %.3f ms of VIF1 and VU1 in all (%.3f each); "
                     "per picture drawn: start copy %.3f ms, VU1 %.3f ms, GIF packets %.3f ms, the VIF1 unit's own %.3f ms "
                     "(parts %s)\n",
                     static_cast<unsigned long long>(givenUp), static_cast<double>(now.givenUpNs - was.givenUpNs) / 1e6,
                     static_cast<double>(now.givenUpNs - was.givenUpNs) / 1e6 / static_cast<double>(std::max<uint64_t>(givenUp, 1u)),
                     static_cast<double>(setup) / 1e6 / n, static_cast<double>(vu1) / 1e6 / n, static_cast<double>(gif) / 1e6 / n,
                     static_cast<double>(work > setup + vu1 + gif ? work - setup - vu1 - gif : 0u) / 1e6 / n,
                     setup + vu1 + gif != 0u ? "measured" : "not measured: PS2X_SMOOTH_PROFILE is off");
        g_device2Before = now;
        g_sideBefore = side;
    }
    if (++g_frames % 250u == 0u) {
        std::fprintf(stderr, "[smooth] %llu frames with %u pictures in place (the list), %llu not copied, %llu without "
                     "a frame start, field %llu; matrix tags per frame %.1f, recordings outside the list %.1f\n",
                     static_cast<unsigned long long>(g_frames), g_copies, static_cast<unsigned long long>(g_failed),
                     static_cast<unsigned long long>(g_noStart),
                     static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), g_tagged / 250.0,
                     g_tagsMissing / 250.0);
        g_tagged = g_tagsMissing = 0;
        if (g_built.pictures != 0u) {
            const double n = static_cast<double>(g_built.pictures);
            std::fprintf(stderr, "[smooth] in-between values per picture: %.1f object matrices, %.1f bone matrices, %.1f "
                         "camera copies; left at the newest value: %.1f without a partner, %.1f that jumped; camera cuts "
                         "%llu of %llu pictures; build %.3f ms per picture\n", g_built.objects / n, g_built.bones / n,
                         g_built.cameraCopies / n, g_built.unmatched / n, g_built.jumped / n,
                         static_cast<unsigned long long>(g_built.cuts), static_cast<unsigned long long>(g_built.pictures),
                         g_built.ms / n);
            g_built = Built{};
            if (g_copied != 0u)
                std::fprintf(stderr, "[smooth] per frame: copying the list %.3f ms, reading its values %.3f ms\n",
                             g_copyMs / static_cast<double>(g_copied), g_valuesMs / static_cast<double>(g_copied));
            g_copyMs = g_valuesMs = 0.0;
            g_copied = 0;
        }
        if (g_gifTotals.frames != 0u) {
            const double n = static_cast<double>(g_gifTotals.frames);
            std::fprintf(stderr, "[smooth:gif] %llu frames: GIF parts the two lists do not share %.1f a frame (%.0f bytes); "
                         "paired %.1f (%.0f bytes), alone %.1f, refused: size %.2f, shape %.2f, state %.2f, moved %.2f; in "
                         "the pairs %.1f vertex writes differ, %.1f of them held; largest move %.1f pixels, of a refused "
                         "pair %.1f; limit %.0f; the plan %.3f ms a frame\n",
                         static_cast<unsigned long long>(g_gifTotals.frames), g_gifTotals.gifParts / n, g_gifTotals.gifBytes / n,
                         g_gifTotals.pairs / n, g_gifTotals.pairedBytes / n, g_gifTotals.alone / n, g_gifTotals.size / n,
                         g_gifTotals.shape / n, g_gifTotals.state / n, g_gifTotals.moved / n, g_gifTotals.differing / n,
                         g_gifTotals.held / n, g_gifTotals.largestMove, g_gifTotals.largestRefusedMove, g_gifLimit,
                         g_gifTotals.ms / n);
            g_gifTotals = GifTotals{};
        }
        if (g_shared.frames != 0u || g_shared.cuts != 0u) {
            const double n = static_cast<double>(std::max<uint64_t>(g_shared.frames, 1u));
            std::fprintf(stderr, "[smooth] blended content only: %llu frames; per frame %.1f parts in the list, %.1f in the "
                         "list before, %.1f shared (%.1f %% of the list's bytes); %llu frames left out after a camera "
                         "cut\n", static_cast<unsigned long long>(g_shared.frames), g_shared.partsNow / n,
                         g_shared.partsBefore / n, g_shared.shared / n,
                         g_shared.bytesNow ? 100.0 * static_cast<double>(g_shared.sharedBytes) / static_cast<double>(g_shared.bytesNow) : 0.0,
                         static_cast<unsigned long long>(g_shared.cuts));
            std::fprintf(stderr, "[smooth] blended content only, not shared in %llu frames: %llu object blocks, %llu camera "
                         "blocks, %llu bone packets; per frame %.1f other inline blocks (%.0f bytes), %.1f other references "
                         "(%.0f bytes); %.2f ms per frame to find them\n",
                         static_cast<unsigned long long>(g_shared.frames), static_cast<unsigned long long>(g_shared.objectBlocks),
                         static_cast<unsigned long long>(g_shared.cameraBlocks),
                         static_cast<unsigned long long>(g_shared.bonePackets), g_shared.otherInline / n,
                         g_shared.otherInlineBytes / n, g_shared.otherReferences / n, g_shared.otherReferenceBytes / n,
                         g_shared.ms / n);
            const auto why = [](const char *name, const dw5xl::smooth::SharedStats::Why &w) {
                std::fprintf(stderr, "[smooth] blended content only, %s not shared: %u new, %u jumped, %u out of place, %u "
                             "with another draw program, %u different\n", name, w.fresh, w.jumped, w.outOfPlace, w.program,
                             w.different);
            };
            why("object blocks", g_shared.objects);
            why("camera blocks", g_shared.cameras);
            why("bone packets", g_shared.bones);
            const uint64_t examples = g_shared.examples;
            g_shared = SharedTotals{};
            g_shared.examples = examples;
        }
    }
    keepForNextFrame();
}

// Amendment v3.6: the game has finished a frame (the wait in FUN_001425d0). The list is closed and flagged for the
// display thread, which sends it at the next field boundary: that field's start is the frame's instant, known now.
void frameEnd(uint8_t *ram, PS2Runtime *runtime)
{
    namespace dc = ps2x::display_clock;
    const double doneMs = dc::nowMs();
    PS2Memory &mem = runtime->memory();
    // As the display thread takes it (FUN_00142860): the builder being written, its list's start, nothing for an
    // empty list.
    const uint32_t builder = kBuilders + (mem.read32(kBufferIndex) & 1u) * 0x20u;
    const uint32_t list = mem.read32(builder + 4u) & 0x0FFFFFFFu;
    if ((list & 0x01FFFFFFu) + 2u > PS2_RAM_SIZE) return;
    uint16_t first;
    std::memcpy(&first, ram + (list & 0x01FFFFFFu), 2);
    if (first == 0u) return;
    std::chrono::steady_clock::time_point fieldStart{};
    uint64_t fieldNumber = 0;
    std::chrono::nanoseconds fieldLength{};
    if (!runtime->eeScheduler().lastFieldStart(fieldStart, fieldNumber, fieldLength)) return;
    const double fieldMs = std::chrono::duration<double, std::milli>(fieldLength).count();
    const bool tte = (mem.readIORegister(kVif1Chcr) & 0x40u) != 0u;   // as the last send; checked at this list's send
    const uint64_t hash = g_hashLists ? listHash(ram, list, tte) : 0u;
    const dw5xl::smooth::FinishedFrames::Coming coming = g_finished.finished(list, hash, fieldNumber, dc::toMs(fieldStart), fieldMs);
    if (coming.again) return;
    if (dc::logTimeline())
        std::fprintf(stderr, "[smooth:end] frame=%u field=%llu at=%.3f done=%.3f hash=%016llx\n", coming.number,
                     static_cast<unsigned long long>(coming.field), coming.instant, doneMs,
                     static_cast<unsigned long long>(hash));
    g_endTte = tte;
    g_endFirstTagMs = g_firstTagMs;
    g_endLastTagMs = g_lastTagMs;
    g_firstTagMs = 0.0;
    g_usedEnvValid = false;
    if (measureOnly()) return;
    FrameAt at;
    at.number = coming.number;
    at.haveInstant = true;
    at.instantMs = coming.instant;
    at.fieldMs = fieldMs;
    at.sendField = coming.field;
    at.takenMs = doneMs;
    at.spareMs = std::max(0.0, coming.instant - doneMs);   // the game's spare time: from here to its field
    makePictures(ram, runtime, list, tte, at);
}

// The game sends a new frame's list (the display thread, at a field's start).
// DW5XL-DEBUG PS2X_HOLD_TRACE=1 (fact-finding 2026-11-12: what holds the game up at 4x): one line per game frame at
// the game's send, "[smooth:hold]". Times in ms; a/b/c is total / how many / the longest single one, all since the
// line before.
//   late       the send, after its field began            start      the frame start (its first packet), after the same
//   pre_dev, pre_gs   this thread's waits in drains (for its device's worker, for the GS thread) from the send
//                     before to the frame start;   dev, gs: from the frame start to the send
//   game, call, pic   the GS thread: the game's packets, calls in the game's GS order, the pictures' packets
//   lw_*, lh_*        the GS backend's device lock: waited for it / held it, by what the thread was doing (other: the
//                     game's threads; game, pic, call: the GS thread at such a packet or call; present: the window)
//   copy, scanout, read   the page copy into the picture GS, a field's scanout, a picture's read (start to end)
//   rflush, rvsync        inside a picture's read: the flush before it, paraLLEl-GS's vsync,
//   rslots, rbuffer, rsubmit, rwait   the ring's slots, the read's buffer, the submit, the wait at its end
//   ask_*                 questions "is the card done with this read?" (a read's fence, no timeout), by who asked:
//                         as lw_* (pic: the GS thread at a picture's packet or its start; call: at a call, as a read)
double g_holdStartMs = 0.0;
uint64_t g_holdStartDevice = 0, g_holdStartGs = 0, g_holdSentDevice = 0, g_holdSentGs = 0;
void holdLine(uint32_t frame, uint64_t field, double instantMs, double sentMs)
{
    namespace hold = ps2x::hold;
    constexpr size_t kCount = 4u * hold::Roles + 11u;
    static std::array<hold::Value, kCount> before{};
    hold::Counters &c = hold::counters();
    std::array<hold::Value, kCount> now{};
    size_t n = 0;
    for (auto *group : {&c.packets, &c.lockWait, &c.lockHeld})
        for (hold::Counter &counter : *group) now[n++] = hold::take(counter);
    now[n++] = hold::take(c.copyPages);
    now[n++] = hold::take(c.fieldScanout);
    now[n++] = hold::take(c.pictureRead);
    now[n++] = hold::take(c.readFlush);
    now[n++] = hold::take(c.readVsync);
    now[n++] = hold::take(c.readSlots);
    now[n++] = hold::take(c.readBuffer);
    now[n++] = hold::take(c.readSubmit);
    now[n++] = hold::take(c.readWait);
    for (hold::Counter &counter : c.fenceAsk) now[n++] = hold::take(counter);
    now[n++] = hold::take(c.contextMoved);
    now[n++] = hold::take(c.contextLeft);
    const auto ms = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    char parts[kCount][40];
    for (size_t i = 0; i < kCount; ++i)
        std::snprintf(parts[i], sizeof(parts[i]), "%.2f/%llu/%.2f", ms(now[i].ns - before[i].ns),
                      static_cast<unsigned long long>(now[i].count - before[i].count), ms(now[i].maxNs));
    before = now;
    const size_t P = 0u, W = hold::Roles, H = 2u * hold::Roles, F = 3u * hold::Roles, A = F + 9u;
    std::fprintf(stderr, "[smooth:hold] frame=%u field=%llu late=%.2f start=%.2f pre_dev=%.2f pre_gs=%.2f dev=%.2f gs=%.2f "
                 "game=%s call=%s pic=%s lw_other=%s lw_game=%s lw_pic=%s lw_present=%s lw_call=%s lh_other=%s lh_game=%s "
                 "lh_pic=%s lh_present=%s lh_call=%s copy=%s scanout=%s read=%s rflush=%s rvsync=%s rslots=%s rbuffer=%s "
                 "rsubmit=%s rwait=%s ask_other=%s ask_game=%s ask_pic=%s ask_present=%s ask_call=%s ctx_moved=%s ctx_left=%s\n",
                 frame, static_cast<unsigned long long>(field), sentMs - instantMs, g_holdStartMs - instantMs,
                 ms(g_holdStartDevice - g_holdSentDevice), ms(g_holdStartGs - g_holdSentGs),
                 ms(hold::t_deviceWaitNs - g_holdStartDevice), ms(hold::t_gsWaitNs - g_holdStartGs),
                 parts[P + hold::GameGs], parts[P + hold::GsCall], parts[P + hold::PictureGs],
                 parts[W + hold::Other], parts[W + hold::GameGs], parts[W + hold::PictureGs], parts[W + hold::Present],
                 parts[W + hold::GsCall], parts[H + hold::Other], parts[H + hold::GameGs], parts[H + hold::PictureGs],
                 parts[H + hold::Present], parts[H + hold::GsCall], parts[F], parts[F + 1u], parts[F + 2u], parts[F + 3u],
                 parts[F + 4u], parts[F + 5u], parts[F + 6u], parts[F + 7u], parts[F + 8u],
                 parts[A + hold::Other], parts[A + hold::GameGs], parts[A + hold::PictureGs], parts[A + hold::Present],
                 parts[A + hold::GsCall], parts[A + hold::Roles], parts[A + hold::Roles + 1u]);
    g_holdSentDevice = hold::t_deviceWaitNs;
    g_holdSentGs = hold::t_gsWaitNs;
}

void atSend(uint8_t *ram, PS2Runtime *runtime, uint32_t list)
{
    namespace dc = ps2x::display_clock;
    const bool tte = (runtime->memory().readIORegister(kVif1Chcr) & 0x40u) != 0u;
    // Amendment v3.5: this frame's instant on the game's time line is the start of the field its list is sent in
    // (the PS2 field clock). PS2X_SMOOTH_TIMELINE=1 logs it for the 049 test.
    std::chrono::steady_clock::time_point fieldStart{};
    uint64_t fieldNumber = 0;
    std::chrono::nanoseconds fieldLength{};
    const bool haveInstant = runtime->eeScheduler().lastFieldStart(fieldStart, fieldNumber, fieldLength);
    const double instantMs = haveInstant ? dc::toMs(fieldStart) : 0.0, listMs = dc::nowMs();
    const uint64_t hash = g_hashLists ? listHash(ram, list, tte) : 0u;
    const dw5xl::smooth::FinishedFrames::Sent sent = g_finished.sent(list & 0x0FFFFFFFu, hash, fieldNumber);
    const bool ended = sent.finished;                   // the frame came through the frame end
    if (g_device2Check) {
        // Criterion 6d: the game's own list ends here in device order; its PATH1/PATH2 packets are hashed up to here.
        auto mark = [frame = static_cast<uint64_t>(sent.number), fieldNumber, ended] {
            g_tapOn = false;
            if (ended) deviceCheck(frame, true, fieldNumber, g_tapHash.hash, g_tapHash.bytes);
        };
        if (!ps2x::device::submitGsCall(runtime->memory(), mark)) mark();
    }
    const double firstTag = ended ? g_endFirstTagMs : g_firstTagMs, lastTag = ended ? g_endLastTagMs : g_lastTagMs;
    if (haveInstant && dc::logTimeline())
        std::fprintf(stderr, "[smooth:list] frame=%u field=%llu at=%.3f sent=%.3f first=%.3f last=%.3f hash=%016llx\n",
                     sent.number, static_cast<unsigned long long>(fieldNumber), instantMs, listMs, firstTag, lastTag,
                     static_cast<unsigned long long>(hash));
    if (haveInstant && ps2x::hold::enabled())
        holdLine(sent.number, fieldNumber, instantMs, listMs);
    // What the frame end took as known in advance: the field, the list, the transfer mode, the draw environment.
    ++g_advance.frames;
    g_advance.noEnd += sent.finished ? 0u : 1u;
    g_advance.wrongField += sent.finished && !sent.sameField ? 1u : 0u;
    g_advance.wrongList += sent.finished && !sent.sameList ? 1u : 0u;
    g_advance.hashed += sent.finished && hash != 0u ? 1u : 0u;
    g_advance.wrongMode += sent.finished && tte != g_endTte ? 1u : 0u;
    if (sent.finished && g_usedEnvValid) g_advance.wrongEnv += g_env != g_usedEnv ? 1u : 0u;
    g_usedEnvValid = false;
    if (!sent.finished) g_firstTagMs = 0.0;
    if (g_advance.frames % 250u == 0u) {
        std::fprintf(stderr, "[smooth] known in advance, %llu frames: %llu sent in another field, %llu with another draw "
                     "environment, %llu with another transfer mode, %llu lists changed after the frame end (of %llu "
                     "compared), %llu sent without a frame end\n",
                     static_cast<unsigned long long>(g_advance.frames), static_cast<unsigned long long>(g_advance.wrongField),
                     static_cast<unsigned long long>(g_advance.wrongEnv), static_cast<unsigned long long>(g_advance.wrongMode),
                     static_cast<unsigned long long>(g_advance.wrongList), static_cast<unsigned long long>(g_advance.hashed),
                     static_cast<unsigned long long>(g_advance.noEnd));
        g_advance = Advance{};
    }
}

void waitSema(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    // Before the original: the game thread is paused inside it and does not come back through this hook.
    if (active() && ctx->pc != kWaitSemaResume && getRegU32(ctx, 31) == kFrameEndWait) frameEnd(ram, runtime);
    originalWaitSema(ram, ctx, runtime);
}

void send(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t ra = getRegU32(ctx, 31), list = getRegU32(ctx, 5);
    const bool newFrame = ra == kSendNewFrame && active();
    if (newFrame && g_device2Check) {
        // Criterion 6d: the game's own list starts here in device order (its end: atSend).
        auto mark = [] {
            g_tapHash = ps2x::GifStreamHash{};
            g_tapOn = true;
        };
        if (!ps2x::device::submitGsCall(runtime->memory(), mark)) mark();
    }
    originalSend(ram, ctx, runtime);
    if (newFrame) atSend(ram, runtime, list);
}

void sendN(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t ra = getRegU32(ctx, 31);
    if (ra == kStartSendA || ra == kStartSendB)
        takeFrameRate();                            // v3.18: on or off for this frame, from FRAME RATE
    if ((ra == kStartSendA || ra == kStartSendB) && active()) {
        if (ps2x::hold::enabled()) {                // DW5XL-DEBUG PS2X_HOLD_TRACE: the frame start begins here
            g_holdStartMs = ps2x::display_clock::nowMs();
            g_holdStartDevice = ps2x::hold::t_deviceWaitNs;
            g_holdStartGs = ps2x::hold::t_gsWaitNs;
        }
        // The battle's frame start (FUN_001429e0 with the half-line offset set per frame) sends from kStartSendB.
        g_battleStartPrevious = g_battleStart;
        g_battleStart = ra == kStartSendB;
        captureStart(ram, getRegU32(ctx, 5), getRegU32(ctx, 6));
        if (g_trace)
            std::fprintf(stderr, "[smooth:trace] start field %llu packet %016llx at 0x%X\n",
                         static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()),
                         static_cast<unsigned long long>(g_startHash), getRegU32(ctx, 5) & 0x01FFFFF0u);
        // The picture GS is made at the first frame start of the run (its set-up takes about 0.3 s once), not at the
        // first frame that gets pictures.
        static bool gs2Made = false;
        if (!gs2Made) {
            gs2Made = true;
            ps2x::device::submitGsSideCall(runtime->memory(), [runtime] { runtime->syncPictureGs(true); });
        }
        // Amendment v3.25.1: so is the second picture memory (UNLOCKED keeps two frames' pictures, v3.25 M2), at the
        // first frame start at which FRAME RATE is UNLOCKED (the run's start, or the first after a change to it in PC
        // SETTINGS), after the first; not at a battle frame's page copy, where its making held the game about half a
        // second. Where the frame's memory does not decide (v3.22's parked path) it is made as before.
        static bool secondMade = false;
        if (!secondMade && keepFor(runtime) >= 2u) {
            secondMade = true;
            ps2x::device::submitGsSideCall(runtime->memory(), [runtime] { runtime->makeSecondPictureMemory(); });
        }
    }
    originalSendN(ram, ctx, runtime);
}

void swapEnv(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    // The field's draw environment packet: FUN_00111910(db, index) puts db + 0x50 (even index) or db + 0x140 (odd), and
    // FUN_001429e0 has finished writing it (the half-line offset included) before this call. It is read here, in this
    // one hook. The game thread can be paused inside the original function (FUN_00111590 waits for the GIF channel)
    // and continues there without coming back through this hook, so nothing may depend on state kept across the call:
    // a flag set here and read in a hook on FUN_00111590 was lost in about 1 frame in 1,600 (more when the GS was
    // behind), and that frame's pictures were drawn with the previous frame's environment, half a line off.
    if (active() && getRegU32(ctx, 31) == kSwapEnvFromStart)
        captureEnv(ram, getRegU32(ctx, 4) + ((getRegU32(ctx, 5) & 1u) ? kEnvOdd : kEnvEven));
    originalSwapEnv(ram, ctx, runtime);
}

void install(PS2Runtime &runtime)
{
    // Amendment v3.18: the pictures follow FRAME RATE (PC SETTINGS), shown at their instants and read as in-between
    // pictures; the hooks are installed whatever its value and only call the game's own functions at 50
    // (takeFrameRate). The tests' PS2X_SMOOTH_PROTO=<n>:rollback[:read] forces them on with its count, as before.
    const char *proto = std::getenv("PS2X_SMOOTH_PROTO");
    const bool test = proto && *proto;
    std::string mode;
    const auto takeSuffix = [&mode](const char *suffix) {
        const size_t n = std::strlen(suffix);
        if (mode.size() < n || mode.compare(mode.size() - n, n, suffix) != 0) return false;
        mode.resize(mode.size() - n);
        return true;
    };
    if (test) {
        char *rest = nullptr;
        g_copies = static_cast<unsigned>(std::strtoul(proto, &rest, 10));
        mode = rest ? rest : "";
        g_read = takeSuffix(":read");
        g_forced = g_copies > 0u;
    } else {
        g_read = true;
        g_show = true;
        g_copies = 0u;                              // per frame, from the value in use (frameRateGrid)
    }
    if (const char *t = std::getenv("PS2X_SMOOTH_TRACE")) g_trace = *t && *t != '0';
    // PS2X_SMOOTH_FIXED_T=<t> (the spec's test switch): every in-between picture at this t; 1 = an unchanged copy of
    // the frame, 0 = the frame with the frame before's values. Without it picture i of n is at t = i / (n + 1).
    if (const char *b = std::getenv("PS2X_SMOOTH_BLENDED_ONLY")) g_blendedOnly = *b && *b != '0';
    if (const char *g = std::getenv("PS2X_SMOOTH_GIF")) g_gif = *g && *g != '0';
    if (const char *l = std::getenv("PS2X_SMOOTH_GIF_LIMIT"); l && *l) g_gifLimit = static_cast<float>(std::strtod(l, nullptr));
    if (g_gif)
        std::fprintf(stderr, "[smooth] effects, gauges and HUD at the in-between rate (PS2X_SMOOTH_GIF): GIF parts paired by "
                     "place, a vertex may move %.0f pixels a frame\n", g_gifLimit);
    // The tests' switch only: with FRAME RATE the pictures are always shown at their instants (v3.18).
    if (const char *v = std::getenv("PS2X_SMOOTH_SHOW"); test && v) g_show = *v && *v != '0';
    if (const char *v = std::getenv("PS2X_SMOOTH_LIST_HASH")) g_hashLists = *v && *v != '0';
    if (const char *v = std::getenv("PS2X_SMOOTH_GS2_CHECK"); v && *v) g_gs2Check = static_cast<unsigned>(std::max(0, std::atoi(v)));
    if (const char *t = std::getenv("PS2X_SMOOTH_FIXED_T")) {
        if (*t) g_fixedT = std::min(1.0f, std::max(0.0f, std::strtof(t, nullptr)));
    }
    if (test && g_copies == 0u) return;
    // The switch's format is "<n>:rollback[:read]" (what the tests pass). The name is an old one: nothing is rolled
    // back. The other modes it had no longer exist: "<n>" alone and ":after" (plain copies of the list, drawn on
    // the game's GS), ":rollback:empty" and ":fullclear".
    if (test && mode != ":rollback") {
        std::fprintf(stderr, "[smooth] PS2X_SMOOTH_PROTO=%s: this mode no longer exists (the format is "
                     "<n>:rollback[:read]); no in-between pictures\n", proto);
        return;
    }
    if (const char *v = std::getenv("PS2X_SMOOTH_GS2"); v && (!*v || *v == '0'))
        std::fprintf(stderr, "[smooth] PS2X_SMOOTH_GS2=0: the rollback on the game's GS no longer exists; the pictures "
                     "are drawn on their own GS memory\n");
    if (runtime.memory().read32(kDmaSend) != 0x27BDFFD0u || runtime.memory().read32(kDmaSendN) != 0x27BDFFC0u ||
        runtime.memory().read32(kSwapEnv) != 0x27BDFFD0u ||
        runtime.memory().read32(kSwapEnvPutOdd) != (0x26240000u | kEnvOdd) ||
        runtime.memory().read32(kSwapEnvPutEven) != (0x26240000u | kEnvEven)) {
        std::fprintf(stderr, "[smooth] declined: unexpected code at a replaced function\n");
        return;
    }
    // The game's frame end, where the pictures are made: "addiu v1, zero, 0x44" (WaitSema's syscall number) and
    // "jal WaitSema" in FUN_001425d0. Checked before any function is replaced: without the frame end there are no
    // pictures, and then nothing of this file is installed.
    if (runtime.memory().read32(kWaitSema) != 0x24030044u || runtime.memory().read32(kFrameEndCall) != 0x0C047D68u) {
        std::fprintf(stderr, "[smooth] the frame end declined: its code is not the expected one; no in-between "
                     "pictures are made\n");
        return;
    }
    originalSend = runtime.lookupFunction(kDmaSend);
    runtime.replaceFunction(kDmaSend, &send);
    originalSendN = runtime.lookupFunction(kDmaSendN);
    runtime.replaceFunction(kDmaSendN, &sendN);
    originalSwapEnv = runtime.lookupFunction(kSwapEnv);
    runtime.replaceFunction(kSwapEnv, &swapEnv);
    originalWaitSema = runtime.lookupFunction(kWaitSema);
    runtime.replaceFunction(kWaitSema, &waitSema);
    if (runtime.memory().read32(kMatrixBlock) != 0x27BDFFB0u || runtime.memory().read32(kLitBlock) != 0x27BDFF70u ||
        runtime.memory().read32(kCameraBlock) != 0x27BDFFB0u) {
        std::fprintf(stderr, "[smooth] matrix tags declined: unexpected code at a list builder\n");
    } else {
        originalMatrixBlock = runtime.lookupFunction(kMatrixBlock);
        runtime.replaceFunction(kMatrixBlock, &matrixBlock);
        originalLitBlock = runtime.lookupFunction(kLitBlock);
        runtime.replaceFunction(kLitBlock, &litBlock);
        originalCameraBlock = runtime.lookupFunction(kCameraBlock);
        runtime.replaceFunction(kCameraBlock, &cameraBlock);
    }
    // PS2X_SMOOTH_AT_SEND=1 asked for pictures made at the send, right after the game's list: that order no longer
    // exists.
    if (const char *v = std::getenv("PS2X_SMOOTH_AT_SEND"); v && *v && *v != '0')
        std::fprintf(stderr, "[smooth] PS2X_SMOOTH_AT_SEND=1: pictures made at the send no longer exist; the pictures "
                     "are made at the game's frame end\n");
    if (test)
        std::fprintf(stderr, "[smooth] prototype: %u copies of each new frame's list, on the picture GS%s, made at the "
                     "game's frame end\n", g_copies, g_read ? ", each read out as an in-between picture" : "");
    else
        std::fprintf(stderr, "[smooth] in-between pictures follow FRAME RATE (PC SETTINGS): off at 50; made at the game's "
                     "frame end, on the picture GS, each read out as an in-between picture\n");
    std::fprintf(stderr, "[smooth] the pictures are drawn on a GS memory of their own (no rollback on the game's GS)\n");
    {
        // The pictures run on a VIF1/VU1 device of their own: their one path. PS2X_SMOOTH_DEVICE2=0 (or empty) asked
        // for the path through the game's device, which no longer exists; any other value changes nothing.
        if (const char *v = std::getenv("PS2X_SMOOTH_DEVICE2"); v && (!*v || *v == '0'))
            std::fprintf(stderr, "[smooth] PS2X_SMOOTH_DEVICE2=0: the pictures' path through the game's device no "
                         "longer exists; the pictures run on their own device\n");
        runtime.pictureDevice();                    // made here, before the game runs (v3.18: also at 50, idle)
        const char *c = std::getenv("PS2X_SMOOTH_DEVICE2_CHECK");
        g_device2Check = c && *c && *c != '0';
        if (g_device2Check)
            runtime.memory().m_gifTap = [](GifPathId path, const uint8_t *data, uint32_t size) {
                if (g_tapOn) g_tapHash.add(path, data, size);
            };
        std::fprintf(stderr, "[smooth] the pictures run on a VIF1/VU1 device of their own%s\n",
                     g_device2Check ? "; the GIF packets of every frame's list are compared with the game's device's" : "");
    }
    if (g_blendedOnly) {
        std::fprintf(stderr, "[smooth] blended content only: two pictures per frame, the list before and this list at t = 0, "
                     "each with only what the two lists share\n");
    } else if (g_fixedT >= 0.0f) {
        std::fprintf(stderr, "[smooth] every picture at t = %.3f between the frame before and the frame\n", g_fixedT);
    } else if (test) {
        std::fprintf(stderr, "[smooth] picture i of %u at t = i / %u between the frame before and the frame\n", g_copies,
                     g_copies + 1u);
    }
}
} // namespace

PS2_REGISTER_GAME_OVERRIDE("DW5XL in-between pictures (issue 049, P2.3 prototype)", "SLES_538.60", 0u, 0u, &install)
