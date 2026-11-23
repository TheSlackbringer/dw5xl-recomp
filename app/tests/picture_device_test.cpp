// DW5XL-TEST issue 049, amendment v3.7 with its additions: the pictures' own VIF1/VU1 device (ps2x::PictureDevice)
// and the GS thread's side stream that reads its packets (GifArbiter::submitSide; change 3, "the game first").
// Authored VIF codes, microcode and GIF data only; no game data, no renderer.
// The game's unit (the runtime's memory object and VU1) runs a made-up set-up stream; there the "frame ends" and the
// device takes its start (takeStart). The game's unit then runs a made-up list (MSCAL of a program that XGKICKs a
// packet, a DIRECT, MSCNT, an UNPACK that changes the packet's memory): its PATH1/PATH2 packets are the reference.
//   1. the device makes the reference's packets from the same list, byte for byte, and its hash of them is the
//      hash of the game's packets (the tap criterion 6d uses);
//   2. a second picture of the frame starts from the same copy (the list left VU1 memory changed);
//   3. head, body and tail are read in order, and only the body is hashed;
//   4. a picture's VIF1/VU1 work starts when its frame's start is taken, but none of its packets is read before the
//      frame is opened (the page copy); the next frame's picture starts from the next frame's copy;
//   5. the game first: a call of the GS thread's main stream that comes while a picture's packets are being read
//      runs before the picture's next packet;
//   6. a picture whose packets wait on the GS side when the next frame is opened is dropped there: reported not
//      drawn, nothing of it read; so is a picture of a frame that was passed over;
//   7. a picture still in its VIF1 work when the next frame's start is taken is given up at its next VIF code; the
//      packets of it that were read already are a picture cut off, which the next opening reports;
//   8. VU1's state as a value (RunState) is what a save state holds of it, also in the middle of an XGKICK;
//   9. the side stream without a GS worker: batches are read where they are submitted or allowed.
// Amendment v3.9 (approved 2026-11-12): the game does not wait for the graphics card on a picture's behalf.
//  10. a picture is asked about once, on the GS side, before its first packet would be read; with no place for its
//      read it is cut off there: nothing of it is read, it is answered "not drawn" once, and what the device still
//      hands over of it is refused. The next picture, with a place free, is read whole;
//  11. the read's choice at the ring's oldest place: a field's read waits for the graphics card, a picture's never.
//  12. the question "is the card done with this read?" never waits behind another thread's wait for the same read
//      (ps2x::gs::ReadDone; the card's handle lets one caller in at a time): while a thread waits, or has announced
//      its wait, the answer is "unfinished" at once, without the card; the waiting thread's result is the answer
//      afterwards; with nobody waiting the question goes to the card.
// Amendment v3.10 (approved 2026-11-12): a picture's flush does not wait for the graphics card either.
// Amendment v3.17 (approved 2026-11-17), fix 4: RT64's first test.
//  14. a picture whose place on the time line has passed when its turn to start comes is not started: answered
//      once, not drawn and skipped, nothing of it read, counted as skipped; one whose place is still ahead, or that
//      has none, is drawn whole.
//  13. a flush of the pictures' GS memory moves the device on to its next frame context only when that does not
//      wait for the card (ps2x::gs::holdFrameContext); the game's memory moves on as before, whatever the card is
//      doing; while another memory has work open neither moves on, and the card is not asked.
// Amendment v3.22 (approved 2026-11-19), M3: two pictures' devices.
//  15. two devices take the same frame's start; a picture on each is made from it byte for byte, and the GS side
//      reads the pictures whole and in the order they were handed over, also when the later one's packets come
//      first;
//  16. the pictures' unit numbers rise in the order they are handed over, across both devices, and each is
//      announced to the GS side before its first packet;
//  17. a picture that ends without its last packet (not started, or cut off before its first packet) says so once,
//      and the next one is not held up by it;
//  18. the side stream with announced units: one unit at a time, in the order announced; a unit that ends part way
//      through is followed by the cut call before the next unit's first packet; units of a dropped group do not
//      hold up later ones; without announcements batches are read as they come;
//  19. how many devices a PC gets (rewritten for amendment v3.23, M2: the second device is parked): two only where
//      the setting asks for two; else one, however many processors;
//  20. a picture goes to the device with the least work.
// Amendment v3.22, M4: a picture GS memory and a reading thread for each device.
//  21. a picture's result says which device made it (so its read is made on that device's picture memory);
//  22. a side stream of its own thread (a reader with no main stream) reads a unit's packets while the device makes
//      them; a drop from another thread (the game's GS thread, at a frame's opening) waits until the reader is between
//      two packets, and after it nothing of the dropped group is read; a later group is not read before it is
//      allowed (the page copy comes between the two).
// Amendment v3.25 (approved 2026-11-22), M2: at UNLOCKED a frame's pictures are kept for two frames (setKeepFrames(2)).
//  23. a picture still in its VIF1 work when the next frame's start is taken goes on and is drawn whole;
//  24. a picture of frame f handed over after frame f+1's start is made from frame f's own copy, byte for byte;
//  25. at frame f+2's start a picture of frame f is given up (its memory takes frame f+2's pages);
//  26. frame f+1's opening does not drop frame f's pictures; a frame that was never opened (its memory never got its
//      pages) is dropped at the next opening;
//  27. the GS side names each packet's frame to its reader (currentSideGroup), so a frame's packets go to its memory.
#include "ps2_runtime.h"
#include "runtime/gs/gs_frame_context.h"
#include "runtime/gs/gs_read_ring.h"
#include "runtime/ps2_display_clock.h"
#include "runtime/ps2_picture_device.h"
#include "runtime/state_archive.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x1000;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x1004;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 1;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[] = {nullptr};

namespace
{
constexpr uint32_t kLowerNop = 0x8000033Cu, kUpperNop = 0x000002FFu, kEbit = 1u << 30;
int g_failures = 0;

void check(bool ok, const std::string &what)
{
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    g_failures += ok ? 0 : 1;
}

// Part 12: a stand-in for the graphics card's handle of one read. As a Granite fence it lets one caller in at a
// time, for the whole of that caller's wait.
struct FakeCard
{
    std::mutex one;                       // the handle's own lock
    std::mutex state;
    std::condition_variable changed;
    bool done = false;
    std::atomic<uint32_t> calls{0}, asks{0};
    std::atomic<bool> inWait{false};
    bool wait(uint64_t timeoutNs)
    {
        ++calls;
        if (timeoutNs == 0u)
            ++asks;
        std::lock_guard<std::mutex> only(one);
        std::unique_lock<std::mutex> lock(state);
        if (timeoutNs == 0u)
            return done;
        inWait.store(true);
        const bool finished = changed.wait_for(lock, std::chrono::nanoseconds(timeoutNs), [this] { return done; });
        inWait.store(false);
        return finished;
    }
    void finish()
    {
        {
            std::lock_guard<std::mutex> lock(state);
            done = true;
        }
        changed.notify_all();
    }
};

struct Stream
{
    std::vector<uint32_t> words;
    void code(uint32_t opcode, uint32_t num, uint32_t imm) { words.push_back((opcode << 24) | (num << 16) | imm); }
    void word(uint32_t w) { words.push_back(w); }
    void alignForDirect()
    {
        while (words.size() % 4u != 3u)
            words.push_back(0u);
    }
    void quad(uint64_t lo, uint64_t hi)
    {
        words.push_back(static_cast<uint32_t>(lo));
        words.push_back(static_cast<uint32_t>(lo >> 32));
        words.push_back(static_cast<uint32_t>(hi));
        words.push_back(static_cast<uint32_t>(hi >> 32));
    }
    std::vector<uint8_t> bytes() const
    {
        const auto *p = reinterpret_cast<const uint8_t *>(words.data());
        return std::vector<uint8_t>(p, p + words.size() * 4u);
    }
};

uint64_t gifTag(uint64_t nloop, bool eop, uint64_t flg, uint64_t nreg)
{
    return nloop | (eop ? 1ull << 15 : 0ull) | (flg << 58) | (nreg << 60);
}

// What the game did before the frame end: the program and the packet it kicks.
Stream setUp()
{
    Stream s;
    s.code(0x01, 0, 0x0101);                     // STCYCL cl 1, wl 1
    s.code(0x4A, 6, 0);                          // MPG: 6 pairs at 0
    const uint32_t program[12] = {
        0x800006FCu | (1u << 11), kUpperNop,     // XGKICK vi1
        kLowerNop, kUpperNop | kEbit,            // end of the first run
        kLowerNop, kUpperNop,
        kLowerNop, kUpperNop | kEbit,            // end of the run MSCNT continues
        kLowerNop, kUpperNop,
        kLowerNop, kUpperNop};
    for (uint32_t w : program) s.word(w);
    s.code(0x6C, 4, 16);                         // UNPACK V4-32, 4 vectors at 16: the packet XGKICK sends
    s.quad(gifTag(3, true, 2, 0), 0u);           // IMAGE, 3 quadwords, EOP
    for (uint32_t i = 0; i < 12u; ++i) s.word(0x11110000u + i * 0x0101u);
    return s;
}

// The frame's list. It leaves the kicked packet's memory changed: run again from what it leaves, it kicks other bytes.
Stream list()
{
    Stream s;
    s.code(0x14, 0, 0);                          // MSCAL 0
    s.alignForDirect();
    s.code(0x50, 0, 2);                          // DIRECT, 2 quadwords
    s.quad(gifTag(1, true, 0, 1), 0xEull);       // PACKED, A+D
    s.quad(0x0000000012345678ull, 0x3Full);      // TEXFLUSH
    s.code(0x17, 0, 0);                          // MSCNT
    s.code(0x6C, 3, 17);                         // UNPACK V4-32, 3 vectors at 17: the packet's image data
    for (uint32_t i = 0; i < 12u; ++i) s.word(0x22220000u + i);
    s.code(0x07, 0, 0x55);                       // MARK
    return s;
}

Stream direct(uint64_t value)
{
    Stream s;
    s.alignForDirect();
    s.code(0x50, 0, 2);
    s.quad(gifTag(1, true, 0, 1), 0xEull);
    s.quad(value, 0x3Full);
    return s;
}

// The game's unit, as the runtime wires it; the tap sees its PATH1/PATH2 packets with their paths.
struct Game
{
    PS2Runtime rt;
    GifArbiter arbiter;
    std::vector<uint8_t> gif;
    ps2x::GifStreamHash hash;
    Game()
    {
        if (!rt.memory().initialize())
            throw std::runtime_error("memory initialization");
        PS2Memory &mem = rt.memory();
        arbiter.setProcessPacketFn([this](const uint8_t *bytes, uint32_t size) { gif.insert(gif.end(), bytes, bytes + size); });
        mem.setGifArbiter(&arbiter);
        mem.m_gifTap = [this](GifPathId path, const uint8_t *bytes, uint32_t size) { hash.add(path, bytes, size); };
        mem.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop) {
            PS2Memory &m = rt.memory();
            rt.vu1().execute(m.getVU1Code(), PS2_VU1_CODE_SIZE, m.getVU1Data(), PS2_VU1_DATA_SIZE, rt.gs(), &m, startPC, top, itop, 65536);
        });
        mem.setVu1MscntCallback([this](uint32_t top, uint32_t itop) {
            PS2Memory &m = rt.memory();
            rt.vu1().resume(m.getVU1Code(), PS2_VU1_CODE_SIZE, m.getVU1Data(), PS2_VU1_DATA_SIZE, rt.gs(), &m, top, itop, 65536);
        });
    }
    ~Game() { rt.memory().setGifArbiter(nullptr); }
    void run(const std::vector<uint8_t> &stream) { rt.memory().processVIF1Data(stream.data(), static_cast<uint32_t>(stream.size())); }
};

// What the GS side reads of the device's packets, and what the device reports.
struct Seen
{
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<uint8_t> gif;
    uint32_t packets = 0;
    std::vector<ps2x::PictureDevice::Result> done;
    uint32_t cuts = 0;
    std::function<void(uint32_t)> onPacket; // GS side, after packet number n was read (not under the mutex)

    bool waitDone(size_t count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(20), [&] { return done.size() >= count; });
    }
    bool waitPackets(uint32_t count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(20), [&] { return packets >= count; });
    }
    std::vector<uint8_t> take()
    {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<uint8_t> out;
        out.swap(gif);
        done.clear();
        packets = 0;
        return out;
    }
};

ps2x::PictureDevice::Picture picture(Seen &seen, uint64_t frame, std::vector<uint8_t> body, std::vector<uint8_t> head = {},
                                     std::vector<uint8_t> tail = {})
{
    ps2x::PictureDevice::Picture p;
    p.frame = frame;
    p.head = std::move(head);
    p.body = std::move(body);
    p.tail = std::move(tail);
    p.hashBody = true;
    p.done = [&seen](const ps2x::PictureDevice::Result &result) {
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            seen.done.push_back(result);
        }
        seen.changed.notify_all();
    };
    return p;
}

std::vector<uint8_t> stateOf(VU1Interpreter &vu)
{
    ps2x::StateArchive out = ps2x::StateArchive::writer();
    vu.serializeState(out);
    return out.data();
}

void run()
{
    Game game;
    PS2Memory &mem = game.rt.memory();
    std::memset(mem.getVU1Code(), 0, PS2_VU1_CODE_SIZE);
    std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);
    game.rt.vu1().reset();
    game.rt.vu1().state().vi[1] = 16;
    game.run(setUp().bytes());

    // The GS thread: its main stream gets calls only here; its side stream reads the device's packets.
    Seen seen;
    GifArbiter gsSide;
    gsSide.setProcessPacketFn([](const uint8_t *, uint32_t) {});
    gsSide.setWorkerEnabled(true);
    gsSide.setSideProcessFn([&seen](GifPathId, const uint8_t *bytes, uint32_t size) {
        uint32_t number = 0;
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            seen.gif.insert(seen.gif.end(), bytes, bytes + size);
            number = ++seen.packets;
        }
        seen.changed.notify_all();
        if (seen.onPacket) seen.onPacket(number);
    });
    ps2x::PictureDevice::Hooks hooks;
    hooks.gif = [&gsSide](std::shared_ptr<GifArbiter::SideBatch> batch) { return gsSide.submitSide(std::move(batch)); };
    hooks.dropBefore = [&gsSide, &seen](uint64_t frame) {
        const bool cut = gsSide.dropSideBefore(frame);
        std::lock_guard<std::mutex> lock(seen.mutex);
        seen.cuts += cut ? 1u : 0u;
        return cut;
    };
    hooks.allow = [&gsSide](uint64_t frame) { gsSide.allowSide(frame); };
    ps2x::PictureDevice device(game.rt.gs(), hooks);
    // open() in the GS order, as the game's page copy is: a call of the main stream.
    const auto open = [&](uint64_t frame, std::function<void()> prepare = {}) {
        gsSide.submitCall([&device, frame, prepare] { device.open(frame, prepare); });
        gsSide.waitIdle();
    };

    // The frame ends here: the device's start is the game's state now. Then the game runs its own list.
    device.takeStart(1u, mem.m_vif1, game.rt.vu1());
    const std::vector<uint8_t> body = list().bytes();
    game.gif.clear();
    game.hash = ps2x::GifStreamHash{};
    game.run(body);
    const std::vector<uint8_t> reference = game.gif;
    const ps2x::GifStreamHash referenceHash = game.hash;
    check(reference.size() == 64u + 32u, "the reference: the XGKICK packet (64 bytes) and the DIRECT (32 bytes)");
    check(referenceHash.bytes == reference.size(), "the tap saw every PATH1/PATH2 byte of the game's unit");

    // 1
    bool prepared = false;
    open(1u, [&prepared] { prepared = true; });
    check(prepared, "open: the page copy's place was called");
    device.submit(picture(seen, 1u, body));
    check(seen.waitDone(1u), "1. the picture was run");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(!seen.done.empty() && seen.done[0].drawn, "1. it is reported drawn");
        check(seen.gif == reference, "1. the device's packets are the game's unit's, byte for byte");
        check(!seen.done.empty() && seen.done[0].bodyHash == referenceHash.hash && seen.done[0].bodyBytes == referenceHash.bytes,
              "1. its hash of them is the hash of the game's packets");
    }
    seen.take();

    // 2
    device.submit(picture(seen, 1u, body));
    check(seen.waitDone(1u) && seen.take() == reference, "2. a second picture of the frame starts from the same copy");

    // 3
    const std::vector<uint8_t> head = direct(0xAAAA0001ull).bytes(), tail = direct(0xBBBB0002ull).bytes();
    device.submit(picture(seen, 1u, body, head, tail));
    check(seen.waitDone(1u), "3. a picture with head and tail was run");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        const size_t n = reference.size();
        const bool sized = seen.gif.size() == n + 64u;
        check(sized && std::memcmp(seen.gif.data() + 32u, reference.data(), n) == 0, "3. the body's packets between the head's and the tail's");
        uint64_t first = 0, last = 0;
        if (sized) {
            std::memcpy(&first, seen.gif.data() + 16u, 8);
            std::memcpy(&last, seen.gif.data() + 32u + n + 16u, 8);
        }
        check(first == 0xAAAA0001ull && last == 0xBBBB0002ull, "3. head first, tail last");
        check(!seen.done.empty() && seen.done[0].bodyHash == referenceHash.hash, "3. only the body is hashed");
    }
    seen.take();

    // 4
    device.takeStart(2u, mem.m_vif1, game.rt.vu1());   // the game's state after its own list
    game.gif.clear();
    game.run(body);                                     // the game's own next list, from that state
    const std::vector<uint8_t> second = game.gif;
    check(second != reference, "4. (the next frame's list kicks other bytes: the list changed the packet's memory)");
    device.submit(picture(seen, 2u, body));
    device.waitIdle();                                  // its VIF1/VU1 work is done: the start was taken
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(seen.gif.empty() && seen.done.empty(), "4. before the frame is opened none of its packets is read");
    }
    bool nothingYet = false;
    open(2u, [&] {
        std::lock_guard<std::mutex> lock(seen.mutex);
        nothingYet = seen.gif.empty() && seen.done.empty();
    });
    check(nothingYet, "4. nor at the page copy itself");
    check(seen.waitDone(1u) && seen.take() == second, "4. after it the picture is read: drawn from the next frame's start");

    // 5
    {
        std::mutex gate;
        std::condition_variable turn;
        bool firstRead = false, callIn = false;
        uint32_t packetsAtCall = 0;
        seen.onPacket = [&](uint32_t number) {
            if (number != 1u) return;
            std::unique_lock<std::mutex> lock(gate);
            firstRead = true;
            turn.notify_all();
            turn.wait_for(lock, std::chrono::seconds(20), [&] { return callIn; });
        };
        const uint64_t gaveWayBefore = gsSide.sideTotals().gaveWay;
        device.submit(picture(seen, 2u, body));
        {
            std::unique_lock<std::mutex> lock(gate);
            turn.wait_for(lock, std::chrono::seconds(20), [&] { return firstRead; });
        }
        gsSide.submitCall([&] {
            std::lock_guard<std::mutex> lock(seen.mutex);
            packetsAtCall = seen.packets;
        });
        {
            std::lock_guard<std::mutex> lock(gate);
            callIn = true;
        }
        turn.notify_all();
        check(seen.waitDone(1u), "5. the picture is read to its end");
        gsSide.waitIdle();
        seen.onPacket = nullptr;
        check(firstRead && packetsAtCall == 1u, "5. a call of the main stream ran before the picture's second packet");
        check(gsSide.sideTotals().gaveWay == gaveWayBefore + 1u && seen.take() == second, "5. the picture gave way once and is complete");
    }

    // 6
    device.takeStart(3u, mem.m_vif1, game.rt.vu1());
    device.submit(picture(seen, 3u, body));
    device.waitIdle();
    device.takeStart(4u, mem.m_vif1, game.rt.vu1());
    bool waiting = false;
    open(4u, [&] {
        std::lock_guard<std::mutex> lock(seen.mutex);
        waiting = seen.gif.empty();
    });
    check(seen.waitDone(1u), "6. a picture whose packets waited on the GS side at the next frame's opening is answered");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(waiting && !seen.done.empty() && !seen.done[0].drawn && seen.gif.empty() && seen.cuts == 1u,
              "6. it was dropped there: not drawn, nothing of it read");
    }
    seen.take();
    device.submit(picture(seen, 1u, body));
    check(seen.waitDone(1u), "6. a picture of a frame passed over is answered");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(!seen.done.empty() && !seen.done[0].drawn && seen.gif.empty(), "6. it is not drawn");
    }
    seen.take();

    // 7
    {
        // More packets than one batch holds, then tens of milliseconds of VIF codes: the first batch is read while
        // the picture is still in its VIF1 work.
        const uint32_t many = static_cast<uint32_t>(ps2x::PictureDevice::kBatchPackets) + 8u;
        Stream longWork;
        for (uint32_t i = 0; i < many; ++i) {
            const Stream one = direct(0xCCCC0000ull + i);
            longWork.words.insert(longWork.words.end(), one.words.begin(), one.words.end());
        }
        for (uint32_t i = 0; i < 4u * 1024u * 1024u; ++i) longWork.code(0x00, 0, 0);
        device.takeStart(5u, mem.m_vif1, game.rt.vu1());
        open(5u);
        device.submit(picture(seen, 5u, longWork.bytes()));
        check(seen.waitPackets(static_cast<uint32_t>(ps2x::PictureDevice::kBatchPackets)), "7. a picture's first batch is read while its VIF1 work goes on");
        device.takeStart(6u, mem.m_vif1, game.rt.vu1());
        check(seen.waitDone(1u), "7. a picture in its VIF1 work when the next frame's start is taken is answered");
        uint32_t cutsBefore = 0;
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(!seen.done.empty() && !seen.done[0].drawn, "7. it was given up: not drawn");
            check(seen.packets == ps2x::PictureDevice::kBatchPackets, "7. nothing more of it was read");
            cutsBefore = seen.cuts;
        }
        open(6u);
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(seen.cuts == cutsBefore + 1u, "7. the next opening reports a picture cut off");
        }
        seen.take();
        device.submit(picture(seen, 6u, body));
        check(seen.waitDone(1u), "7. the next frame's picture is run");
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(!seen.done.empty() && seen.done[0].drawn && seen.gif.size() == reference.size(), "7. and drawn whole");
        }
        seen.take();
    }
    device.waitIdle();
    gsSide.waitIdle();
    const ps2x::PictureDevice::Totals totals = device.totals();
    check(totals.pictures == 7u && totals.givenUp == 2u && totals.dropped == 1u,
          "the device counted 7 pictures sent, 2 given up, 1 of the sent dropped on the GS side");

    // 10
    {
        std::atomic<bool> place{false};
        std::atomic<uint32_t> asked{0};
        gsSide.setSideStartFn([&] {
            asked.fetch_add(1u);
            return place.load();
        });
        device.takeStart(7u, mem.m_vif1, game.rt.vu1());
        open(7u);
        seen.take();
        device.submit(picture(seen, 7u, body));
        check(seen.waitDone(1u), "10. a picture without a place for its read is answered");
        device.waitIdle();
        gsSide.waitIdle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(seen.done.size() == 1u && !seen.done[0].drawn && seen.gif.empty() && asked.load() == 1u,
                  "10. it was cut off before its first packet: asked once, not drawn, nothing of it read");
        }
        seen.take();
        // A picture of more than one batch, with VIF1 work after its first batch: what comes later is refused.
        const uint32_t many = static_cast<uint32_t>(ps2x::PictureDevice::kBatchPackets) + 8u;
        Stream longWork;
        for (uint32_t i = 0; i < many; ++i) {
            const Stream one = direct(0xDDDD0000ull + i);
            longWork.words.insert(longWork.words.end(), one.words.begin(), one.words.end());
        }
        for (uint32_t i = 0; i < 1024u * 1024u; ++i) longWork.code(0x00, 0, 0);
        device.submit(picture(seen, 7u, longWork.bytes()));
        check(seen.waitDone(1u), "10. a longer picture without a place is answered");
        device.waitIdle();
        gsSide.waitIdle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(seen.done.size() == 1u && !seen.done[0].drawn && seen.gif.empty() && asked.load() == 2u,
                  "10. it is answered once, not drawn, and nothing of its later batches is read");
        }
        seen.take();
        place.store(true);
        device.submit(picture(seen, 7u, body));
        check(seen.waitDone(1u), "10. the next picture of the frame is run");
        gsSide.waitIdle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(seen.done.size() == 1u && seen.done[0].drawn && seen.gif.size() == reference.size() && asked.load() == 3u,
                  "10. with a place free it is asked about once and read whole");
        }
        seen.take();
        gsSide.setSideStartFn(nullptr);
        device.waitIdle();
        gsSide.waitIdle();
    }

    // 14
    {
        const uint64_t skippedBefore = device.totals().skipped;
        ps2x::PictureDevice::Picture passed = picture(seen, 7u, body);
        passed.notAfterMs = ps2x::display_clock::nowMs() - 5.0;   // its place was 5 ms ago
        device.submit(std::move(passed));
        check(seen.waitDone(1u), "14. a picture whose place has passed is answered");
        device.waitIdle();
        gsSide.waitIdle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(seen.done.size() == 1u && !seen.done[0].drawn && seen.done[0].skipped && seen.gif.empty(),
                  "14. it is not started: not drawn, skipped, nothing of it read");
        }
        check(device.totals().skipped == skippedBefore + 1u, "14. it is counted as skipped");
        seen.take();
        ps2x::PictureDevice::Picture ahead = picture(seen, 7u, body);
        ahead.notAfterMs = ps2x::display_clock::nowMs() + 60000.0; // its place a minute ahead
        device.submit(std::move(ahead));
        device.submit(picture(seen, 7u, body));                    // no place given
        check(seen.waitDone(2u), "14. pictures whose place is ahead, or that have none, are run");
        gsSide.waitIdle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(seen.done.size() == 2u && seen.done[0].drawn && !seen.done[0].skipped && seen.done[1].drawn &&
                      seen.gif.size() == 2u * reference.size(),
                  "14. they are drawn whole");
        }
        seen.take();
        device.waitIdle();
        gsSide.waitIdle();
    }

    // 11
    {
        using ps2x::gs::ReadPlace;
        using ps2x::gs::readPlace;
        check(readPlace(false, false, false) == ReadPlace::Free && readPlace(false, false, true) == ReadPlace::Free,
              "11. a free place is used, by a field's read and by a picture's");
        check(readPlace(true, true, false) == ReadPlace::Finished && readPlace(true, true, true) == ReadPlace::Finished,
              "11. a place whose read is finished on the graphics card is emptied and used");
        check(readPlace(true, false, false) == ReadPlace::Wait,
              "11. a field's read waits for the graphics card when the read three reads before is unfinished");
        check(readPlace(true, false, true) == ReadPlace::Refuse,
              "11. a picture's read never waits: with the three reads before it unfinished it is refused");
    }

    // 12
    {
        using ps2x::gs::ReadDone;
        using ps2x::gs::ReadWait;
        const auto make = [](const std::shared_ptr<FakeCard> &card) {
            return std::make_shared<ReadDone>([card](uint64_t timeoutNs) { return card->wait(timeoutNs); });
        };
        {
            auto card = std::make_shared<FakeCard>();
            auto read = make(card);
            check(!read->finished() && card->asks.load() == 1u, "12. with nobody waiting the question goes to the card: unfinished");
            card->finish();
            check(read->finished() && card->asks.load() == 2u, "12. and finished, once the card is done");
            check(read->finished() && card->calls.load() == 2u, "12. a read known to be finished is not asked about again");
        }
        {
            auto card = std::make_shared<FakeCard>();
            auto read = make(card);
            {
                ReadWait wait(read);
                check(!read->finished() && card->calls.load() == 0u,
                      "12. a wait announced, not begun: the answer is unfinished, without the card");
                const bool got = wait.wait(1'000'000ull);
                check(!got && !read->finished() && card->asks.load() == 0u,
                      "12. a wait that ran out, still announced: unfinished, without a question to the card");
            }
            check(!read->finished() && card->asks.load() == 1u, "12. the wait withdrawn: the question goes to the card again");
        }
        {
            auto card = std::make_shared<FakeCard>();
            auto read = make(card);
            ReadWait wait(read);
            std::atomic<int> result{-1};
            std::thread waiter([&wait, &result] { result.store(wait.wait(2'000'000'000ull) ? 1 : 0); });
            while (!card->inWait.load())
                std::this_thread::yield();
            const auto from = std::chrono::steady_clock::now();
            const bool answer = read->finished();
            const double tookMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
            char what[200];
            std::snprintf(what, sizeof(what), "12. while another thread waits on the card for the read, the question is "
                          "answered without the card: unfinished (it took %.3f ms)", tookMs);
            check(!answer && card->asks.load() == 0u, what);
            card->finish();
            waiter.join();
            check(result.load() == 1 && read->finished() && card->asks.load() == 0u,
                  "12. the waiting thread saw the read finish: finished, without a question to the card");
        }
    }

    // 9 (here: the device is still alive for part 8 below; this part needs no device)
    {
        GifArbiter inl;                                 // no GS worker
        std::vector<uint8_t> read;
        std::vector<bool> thens;
        inl.setSideProcessFn([&read](GifPathId, const uint8_t *bytes, uint32_t size) { read.insert(read.end(), bytes, bytes + size); });
        const auto batch = [&thens](uint64_t group, uint8_t value, bool last) {
            auto b = std::make_shared<GifArbiter::SideBatch>();
            b->group = group;
            b->bytes.assign(16u, value);
            b->packets.push_back({GifPathId::Path2, 0u, 16u});
            if (last) b->then = [&thens](bool dropped) { thens.push_back(dropped); };
            return b;
        };
        const bool taken = inl.submitSide(batch(2u, 0x22, true));
        const bool held = read.empty() && thens.empty();
        inl.allowSide(1u);
        const bool stillHeld = read.empty();
        inl.allowSide(2u);
        check(taken && held && stillHeld && read.size() == 16u && thens.size() == 1u && !thens[0],
              "9. without a GS worker a batch is read where its group is allowed");
        inl.submitSide(batch(2u, 0x23, true));
        check(read.size() == 32u && thens.size() == 2u, "9. or where it is submitted, once allowed");
        inl.submitSide(batch(3u, 0x33, false));         // a picture's first batch; its last has not come
        inl.submitSide(batch(3u, 0x34, true));
        const bool cut = inl.dropSideBefore(4u);
        check(cut && read.size() == 32u && thens.size() == 3u && thens[2], "9. batches waiting when their group is dropped are not read; the unit's last one says so");
        check(!inl.submitSide(batch(3u, 0x35, true)) && thens.size() == 3u, "9. a later batch of a dropped group is refused");
        check(!inl.dropSideBefore(4u), "9. nothing left to cut");
    }

    // 8
    {
        std::vector<uint8_t> code(PS2_VU1_CODE_SIZE), data(PS2_VU1_DATA_SIZE);
        std::memcpy(code.data(), mem.getVU1Code(), PS2_VU1_CODE_SIZE);
        std::memcpy(data.data(), mem.getVU1Data(), PS2_VU1_DATA_SIZE);
        std::atomic<uint64_t> generation{PS2Memory::nextCodeGeneration()};
        VU1Interpreter::Host host;
        host.code = code.data();
        host.generation = &generation;
        host.gif = [](const uint8_t *, uint32_t) {};
        auto a = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1), b = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
        a->setHost(&host);
        a->reset();
        b->reset();
        a->state().vi[1] = 16;
        a->execute(code.data(), PS2_VU1_CODE_SIZE, data.data(), PS2_VU1_DATA_SIZE, game.rt.gs(), nullptr, 0u, 3u, 5u, 3u);
        check(stateOf(*a) != stateOf(*b), "8. (a VU1 stopped in the middle of an XGKICK differs from a fresh one)");
        auto value = std::make_unique<VU1Interpreter::RunState>();
        a->saveRunState(*value);
        b->loadRunState(*value);
        check(stateOf(*a) == stateOf(*b), "8. VU1's state as a value is what a save state holds of it");
    }

    // 13
    {
        using ps2x::gs::Memory;
        int asked = 0;
        const auto wouldWait = [&asked] { ++asked; return true; };
        const auto wouldNot = [&asked] { ++asked; return false; };
        check(!ps2x::gs::holdFrameContext(Memory::Game, false, wouldWait) && asked == 0,
              "13. the game's memory moves on when no other memory has work open, whatever the card is doing; the card is not asked");
        asked = 0;
        check(ps2x::gs::holdFrameContext(Memory::Game, true, wouldNot) && asked == 0,
              "13. the game's memory leaves the frame context alone while another memory has work open");
        asked = 0;
        check(ps2x::gs::holdFrameContext(Memory::Pictures, true, wouldNot) && asked == 0,
              "13. so does the pictures' memory, and the card is not asked then (the question would wait for that work)");
        asked = 0;
        check(ps2x::gs::holdFrameContext(Memory::Pictures, false, wouldWait),
              "13. the pictures' memory leaves the move for a later flush when moving on would wait for the card");
        check(asked == 1, "13. it asked the card once for that");
        asked = 0;
        check(!ps2x::gs::holdFrameContext(Memory::Pictures, false, wouldNot),
              "13. the pictures' memory moves on when that does not wait");
        check(asked == 1, "13. it asked the card once for that too");
    }
}
// Amendment v3.22, M3: parts 15 to 20.
void runTwoDevices()
{
    Game game;
    PS2Memory &mem = game.rt.memory();
    std::memset(mem.getVU1Code(), 0, PS2_VU1_CODE_SIZE);
    std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);
    game.rt.vu1().reset();
    game.rt.vu1().state().vi[1] = 16;
    game.run(setUp().bytes());

    Seen seen;
    GifArbiter gsSide;
    gsSide.setProcessPacketFn([](const uint8_t *, uint32_t) {});
    gsSide.setWorkerEnabled(true);
    gsSide.setSideProcessFn([&seen](GifPathId, const uint8_t *bytes, uint32_t size) {
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            seen.gif.insert(seen.gif.end(), bytes, bytes + size);
            ++seen.packets;
        }
        seen.changed.notify_all();
    });
    std::mutex unitsMutex;
    std::vector<uint64_t> announced, ended, batchUnits;
    ps2x::PictureDevice::Hooks hooks;
    hooks.gif = [&](std::shared_ptr<GifArbiter::SideBatch> batch) {
        {
            std::lock_guard<std::mutex> lock(unitsMutex);
            batchUnits.push_back(batch->unit);
        }
        return gsSide.submitSide(std::move(batch));
    };
    hooks.dropBefore = [&gsSide](uint64_t frame) { return gsSide.dropSideBefore(frame); };
    hooks.allow = [&gsSide](uint64_t frame) { gsSide.allowSide(frame); };
    hooks.announce = [&](uint64_t unit, uint64_t frame) {
        {
            std::lock_guard<std::mutex> lock(unitsMutex);
            announced.push_back(unit);
        }
        gsSide.announceSide(unit, frame);
    };
    hooks.end = [&](uint64_t unit) {
        {
            std::lock_guard<std::mutex> lock(unitsMutex);
            ended.push_back(unit);
        }
        gsSide.endSide(unit);
    };
    ps2x::PictureDevice first(game.rt.gs(), hooks), second(game.rt.gs(), hooks);
    const auto open = [&](uint64_t frame) {
        gsSide.submitCall([&first, frame] { first.open(frame, {}); });
        gsSide.waitIdle();
    };
    const auto idle = [&] {
        first.waitIdle();
        second.waitIdle();
        gsSide.waitIdle();
    };

    // 15
    first.takeStart(1u, mem.m_vif1, game.rt.vu1());
    second.takeStart(1u, mem.m_vif1, game.rt.vu1());
    const std::vector<uint8_t> body = list().bytes();
    game.gif.clear();
    game.run(body);
    const std::vector<uint8_t> reference = game.gif;
    open(1u);
    first.submit(picture(seen, 1u, body));
    check(seen.waitDone(1u), "15. a picture on the first device was run");
    second.submit(picture(seen, 1u, body));
    check(seen.waitDone(2u), "15. a picture on the second device was run");
    idle();
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        std::vector<uint8_t> twice = reference;
        twice.insert(twice.end(), reference.begin(), reference.end());
        check(seen.done.size() == 2u && seen.done[0].drawn && seen.done[1].drawn && seen.gif == twice,
              "15. both devices make the game's unit's packets byte for byte from the same start");
    }
    seen.take();
    // The first picture's packets come late (VIF1 work before them), the second's at once: read in handed-over order.
    Stream slow;
    for (uint32_t i = 0; i < 1024u * 1024u; ++i) slow.code(0x00, 0, 0);
    const Stream slowDirect = direct(0x1111000011110000ull);
    slow.words.insert(slow.words.end(), slowDirect.words.begin(), slowDirect.words.end());
    const std::vector<uint8_t> fast = direct(0x2222000022220000ull).bytes();
    first.submit(picture(seen, 1u, slow.bytes()));
    second.submit(picture(seen, 1u, fast));
    check(seen.waitDone(2u), "15. a slow picture and a fast one were run");
    idle();
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        uint64_t one = 0, two = 0;
        const bool sized = seen.gif.size() == 64u;
        if (sized) {
            std::memcpy(&one, seen.gif.data() + 16, 8);
            std::memcpy(&two, seen.gif.data() + 48, 8);
        }
        check(sized && one == 0x1111000011110000ull && two == 0x2222000022220000ull,
              "15. the GS side reads them in the order they were handed over, the slow one first");
    }
    seen.take();

    // 16
    {
        std::lock_guard<std::mutex> lock(unitsMutex);
        bool rising = announced.size() == 4u;
        for (size_t i = 1; rising && i < announced.size(); ++i)
            rising = announced[i] > announced[i - 1];
        check(rising, "16. four pictures announced, their unit numbers rising in the order they were handed over");
        bool known = !batchUnits.empty();
        for (uint64_t unit : batchUnits)
            known = known && std::find(announced.begin(), announced.end(), unit) != announced.end();
        check(known, "16. every batch says an announced unit");
        check(ended.empty(), "16. a picture drawn whole is not ended apart from its last batch");
    }

    // 17
    {
        ps2x::PictureDevice::Picture passed = picture(seen, 1u, body);
        passed.notAfterMs = ps2x::display_clock::nowMs() - 5.0;
        first.submit(std::move(passed));
        second.submit(picture(seen, 1u, body));
        check(seen.waitDone(2u), "17. a picture not started and one after it are answered");
        idle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            const size_t drawn = static_cast<size_t>(std::count_if(seen.done.begin(), seen.done.end(),
                                                                 [](const auto &r) { return r.drawn; }));
            check(drawn == 1u && seen.gif == reference, "17. the one after the picture not started is read whole");
        }
        {
            std::lock_guard<std::mutex> lock(unitsMutex);
            check(ended.size() == 1u && ended[0] == announced[4], "17. the picture not started said once that it ended");
        }
        seen.take();
        // Cut off before its first packet (no place for its read): the next one is read whole.
        std::atomic<uint32_t> asked{0};
        gsSide.setSideStartFn([&asked] { return asked.fetch_add(1u) != 0u; });
        first.submit(picture(seen, 1u, body));
        second.submit(picture(seen, 1u, body));
        check(seen.waitDone(2u), "17. a picture cut off at its start and one after it are answered");
        idle();
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            const size_t drawn = static_cast<size_t>(std::count_if(seen.done.begin(), seen.done.end(),
                                                                 [](const auto &r) { return r.drawn; }));
            check(drawn == 1u && seen.gif == reference, "17. the one after the picture cut off is read whole");
        }
        gsSide.setSideStartFn(nullptr);
        seen.take();
    }
}

// Amendment v3.22, M3, part 18: the side stream alone, with announced units. Without a GS worker, so each step's
// reading is done when the call returns (the worker's way is part 15's).
void runSideOrder()
{
    std::vector<std::string> events;
    std::mutex mutex;
    GifArbiter gs;
    gs.setProcessPacketFn([](const uint8_t *, uint32_t) {});
    gs.setSideProcessFn([&](GifPathId, const uint8_t *bytes, uint32_t size) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(std::string(reinterpret_cast<const char *>(bytes), size));
    });
    gs.setSideCutFn([&] {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back("cut");
    });
    const auto batch = [](uint64_t group, uint64_t unit, const std::string &text, bool last) {
        auto b = std::make_shared<GifArbiter::SideBatch>();
        b->group = group;
        b->unit = unit;
        b->bytes.assign(text.begin(), text.end());
        b->packets.push_back({GifPathId::Path2, 0u, static_cast<uint32_t>(text.size())});
        if (last)
            b->then = [](bool) {};
        return b;
    };
    const auto take = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::string> out;
        out.swap(events);
        return out;
    };
    gs.allowSide(1u);
    gs.announceSide(101u, 1u);
    gs.announceSide(102u, 1u);
    gs.submitSide(batch(1u, 102u, "B", true));
    gs.submitSide(batch(1u, 101u, "A1", false));
    check(take() == std::vector<std::string>{"A1"}, "18. the first announced unit is read first; the second waits");
    gs.endSide(101u);
    check(take() == std::vector<std::string>{"cut", "B"},
          "18. the first ends part way: the cut call, then the second unit is read");
    gs.announceSide(103u, 2u);
    gs.announceSide(104u, 3u);
    gs.submitSide(batch(3u, 104u, "D", true));
    gs.allowSide(3u);
    check(take().empty(), "18. a later group's unit waits while an earlier one is announced");
    gs.dropSideBefore(3u);
    gs.allowSide(3u); // without a worker the reading is done at a submit or an allow
    check(take() == std::vector<std::string>{"D"}, "18. the earlier group dropped: the later unit is read");
    gs.submitSide(batch(3u, 0u, "E", false));
    gs.submitSide(batch(3u, 0u, "F", true));
    check(take() == std::vector<std::string>{"E", "F"}, "18. without announcements batches are read as they come");
}

// Amendment v3.22, M3, parts 19 and 20.
void runDeviceCount()
{
    using ps2x::PictureDevice;
    // Amendment v3.25 (M4, approved 2026-11-22): the second device is used again where the PC has the processors for
    // it, by v3.22's numbers (kGameBusyThreads + kSecondDeviceThreads: ten logical processors); its pictures go to the
    // frame's memory (M3's readers). From v3.23 (M2) to v3.25 M3 this part said: one device without the setting,
    // however many processors (the second was parked: repeats of a moment, fact 23, and the game held up, fact 21).
    check(PictureDevice::devicesFor(32u, "2") == 2u && PictureDevice::devicesFor(4u, "2") == 2u,
          "19. a setting of 2 gives two devices, whatever the processor count");
    check(PictureDevice::devicesFor(10u, nullptr) == 2u && PictureDevice::devicesFor(32u, nullptr) == 2u &&
              PictureDevice::devicesFor(32u, "") == 2u,
          "19. without the setting two devices from ten logical processors");
    check(PictureDevice::devicesFor(9u, nullptr) == 1u && PictureDevice::devicesFor(4u, nullptr) == 1u &&
              PictureDevice::devicesFor(0u, nullptr) == 1u,
          "19. one below ten, and where the count is not known");
    check(PictureDevice::devicesFor(32u, "1") == 1u, "19. a setting of 1 gives one device");
    check(PictureDevice::devicesFor(32u, "x") == 2u && PictureDevice::devicesFor(32u, "3") == 2u &&
              PictureDevice::devicesFor(4u, "3") == 1u,
          "19. any other setting is not one: the processors decide");

    Game game;
    PictureDevice::Hooks hooks;
    PictureDevice a(game.rt.gs(), hooks), b(game.rt.gs(), hooks);
    std::vector<PictureDevice *> both{&a, &b};
    check(PictureDevice::leastLoaded(both) == 0u, "20. with no work anywhere, the first device");
    PictureDevice::Picture waiting;
    waiting.frame = 99u; // its frame's start is not taken: it waits in the first device's queue
    a.submit(std::move(waiting));
    check(a.load() == 1 && PictureDevice::leastLoaded(both) == 1u, "20. a picture goes to the device with the least work");
}

// Amendment v3.22, M4, part 21: the result names its device.
void runDeviceIndex()
{
    Game game;
    PS2Memory &mem = game.rt.memory();
    std::memset(mem.getVU1Code(), 0, PS2_VU1_CODE_SIZE);
    std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);
    game.rt.vu1().reset();
    game.rt.vu1().state().vi[1] = 16;
    game.run(setUp().bytes());
    Seen seen;
    GifArbiter gsSide;
    gsSide.setProcessPacketFn([](const uint8_t *, uint32_t) {});
    gsSide.setWorkerEnabled(true);
    gsSide.setSideProcessFn([](GifPathId, const uint8_t *, uint32_t) {});
    ps2x::PictureDevice::Hooks hooks;
    hooks.gif = [&gsSide](std::shared_ptr<GifArbiter::SideBatch> batch) { return gsSide.submitSide(std::move(batch)); };
    hooks.allow = [&gsSide](uint64_t frame) { gsSide.allowSide(frame); };
    ps2x::PictureDevice zero(game.rt.gs(), hooks, 0u), one(game.rt.gs(), hooks, 1u);
    zero.takeStart(1u, mem.m_vif1, game.rt.vu1());
    one.takeStart(1u, mem.m_vif1, game.rt.vu1());
    gsSide.allowSide(1u);
    const std::vector<uint8_t> body = list().bytes();
    one.submit(picture(seen, 1u, body));
    check(seen.waitDone(1u), "21. a picture of the second device is answered");
    zero.submit(picture(seen, 1u, body));
    check(seen.waitDone(2u), "21. a picture of the first device is answered");
    zero.waitIdle();
    one.waitIdle();
    gsSide.waitIdle();
    std::lock_guard<std::mutex> lock(seen.mutex);
    check(seen.done.size() == 2u && seen.done[0].drawn && seen.done[0].device == 1u && seen.done[1].drawn &&
              seen.done[1].device == 0u,
          "21. each drawn picture's result names the device that made it");
}

// Amendment v3.22, M4, part 22: a reader of its own.
void runOwnReader()
{
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<uint64_t> read; // the groups of the packets read, in order
    std::atomic<bool> slow{true};
    GifArbiter reader;
    reader.setProcessPacketFn([](const uint8_t *, uint32_t) {}); // no main stream; a worker needs the function
    reader.setWorkerEnabled(true);
    reader.setSideProcessFn([&](GifPathId, const uint8_t *bytes, uint32_t) {
        if (slow.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(2)); // a reader in the middle of a heavy picture
        {
            std::lock_guard<std::mutex> lock(mutex);
            read.push_back(bytes[0]);
        }
        changed.notify_all();
    });
    std::atomic<int> droppedLast{0};
    const auto batch = [&](uint64_t group, uint64_t unit, size_t packets, bool last) {
        auto b = std::make_shared<GifArbiter::SideBatch>();
        b->group = group;
        b->unit = unit;
        for (size_t i = 0; i < packets; ++i) {
            b->packets.push_back({GifPathId::Path2, static_cast<uint32_t>(b->bytes.size()), 1u});
            b->bytes.push_back(static_cast<uint8_t>(group));
        }
        if (last)
            b->then = [&droppedLast](bool dropped) { droppedLast.fetch_add(dropped ? 1 : 0); };
        return b;
    };
    reader.allowSide(1u);
    reader.announceSide(201u, 1u);
    reader.submitSide(batch(1u, 201u, 200u, true));
    {
        std::unique_lock<std::mutex> lock(mutex);
        check(changed.wait_for(lock, std::chrono::seconds(10), [&] { return read.size() >= 3u; }),
              "22. a reader of its own reads a unit's packets as they come, with nothing else to do");
    }
    // The game's GS thread opens the next frame: the drop waits for the reader between two packets.
    std::thread gsThread([&] { reader.dropSideBefore(2u); });
    gsThread.join();
    size_t afterDrop = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        afterDrop = read.size();
    }
    reader.announceSide(202u, 2u);
    reader.submitSide(batch(2u, 202u, 3u, true));      // the next frame's picture, made before the page copy ends
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lock(mutex);
        check(read.size() == afterDrop && afterDrop < 200u && droppedLast.load() == 1,
              "22. after the drop nothing more of the dropped group is read, and its last batch is answered dropped");
        check(read.size() == afterDrop, "22. the next group is not read before it is allowed (the page copy's time)");
    }
    slow.store(false);
    reader.allowSide(2u);
    {
        std::unique_lock<std::mutex> lock(mutex);
        check(changed.wait_for(lock, std::chrono::seconds(10), [&] { return read.size() >= afterDrop + 3u; }) &&
                  read.back() == 2u,
              "22. once allowed, the next group's picture is read");
    }
}
// Amendment v3.25 (approved 2026-11-22), M2: at UNLOCKED a frame's pictures are kept for two frames (setKeepFrames(2)):
// parts 23 to 27.
void runKeepTwo()
{
    Game game;
    PS2Memory &mem = game.rt.memory();
    std::memset(mem.getVU1Code(), 0, PS2_VU1_CODE_SIZE);
    std::memset(mem.getVU1Data(), 0, PS2_VU1_DATA_SIZE);
    game.rt.vu1().reset();
    game.rt.vu1().state().vi[1] = 16;
    game.run(setUp().bytes());
    game.run(setUp().bytes());

    Seen seen;
    std::vector<uint64_t> groups; // the frame the GS side names for each packet read (part 27)
    GifArbiter gsSide;
    gsSide.setProcessPacketFn([](const uint8_t *, uint32_t) {});
    gsSide.setWorkerEnabled(true);
    gsSide.setSideProcessFn([&seen, &groups, &gsSide](GifPathId, const uint8_t *bytes, uint32_t size) {
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            seen.gif.insert(seen.gif.end(), bytes, bytes + size);
            ++seen.packets;
            groups.push_back(gsSide.currentSideGroup());
        }
        seen.changed.notify_all();
    });
    ps2x::PictureDevice::Hooks hooks;
    hooks.gif = [&gsSide](std::shared_ptr<GifArbiter::SideBatch> batch) { return gsSide.submitSide(std::move(batch)); };
    hooks.dropBefore = [&gsSide, &seen](uint64_t frame) {
        const bool cut = gsSide.dropSideBefore(frame);
        std::lock_guard<std::mutex> lock(seen.mutex);
        seen.cuts += cut ? 1u : 0u;
        return cut;
    };
    hooks.allow = [&gsSide](uint64_t frame) { gsSide.allowSide(frame); };
    ps2x::PictureDevice device(game.rt.gs(), hooks);
    device.setKeepFrames(2u);
    const auto open = [&](uint64_t frame) {
        gsSide.submitCall([&device, frame] { device.open(frame, {}); });
        gsSide.waitIdle();
    };

    // Two frames from two different states: the game's own list changes VU1 memory, so frame 8 kicks other bytes.
    const std::vector<uint8_t> body = list().bytes();
    device.takeStart(7u, mem.m_vif1, game.rt.vu1());
    game.gif.clear();
    game.run(body);
    const std::vector<uint8_t> ref7 = game.gif;
    open(7u);
    device.takeStart(8u, mem.m_vif1, game.rt.vu1());
    game.gif.clear();
    game.run(body);
    const std::vector<uint8_t> ref8 = game.gif;
    check(ref7 != ref8, "(v3.25: frames 7 and 8 kick different bytes)");

    // 24
    device.submit(picture(seen, 7u, body));
    check(seen.waitDone(1u), "24. a picture of frame 7 handed over after frame 8's start was taken is run");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(!seen.done.empty() && seen.done[0].drawn && seen.gif == ref7,
              "24. it is drawn from frame 7's own copy, byte for byte the game's packets from frame 7's state");
    }
    seen.take();
    open(8u);
    device.submit(picture(seen, 8u, body));
    check(seen.waitDone(1u) && seen.take() == ref8, "24. a picture of frame 8 is drawn from frame 8's copy");

    // 26
    device.submit(picture(seen, 7u, body));
    check(seen.waitDone(1u), "26. a picture of frame 7 handed over after frame 8's opening is run");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(!seen.done.empty() && seen.done[0].drawn && seen.gif == ref7 && seen.cuts == 0u,
              "26. frame 8's opening did not drop frame 7: it is read and drawn whole");
    }
    seen.take();

    // 27
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        groups.clear();
    }
    device.submit(picture(seen, 7u, body));
    check(seen.waitDone(1u), "27. (a picture of frame 7)");
    seen.take();
    device.submit(picture(seen, 8u, body));
    check(seen.waitDone(1u), "27. (a picture of frame 8)");
    seen.take();
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        const bool split = groups.size() == 4u && groups[0] == 7u && groups[1] == 7u && groups[2] == 8u && groups[3] == 8u;
        check(split, "27. the GS side names each packet's frame (7, 7, 8, 8), so a frame's packets go to its memory");
    }

    // 23
    {
        const uint32_t many = static_cast<uint32_t>(ps2x::PictureDevice::kBatchPackets) + 8u;
        Stream longWork;
        for (uint32_t i = 0; i < many; ++i) {
            const Stream one = direct(0xDDDD0000ull + i);
            longWork.words.insert(longWork.words.end(), one.words.begin(), one.words.end());
        }
        for (uint32_t i = 0; i < 4u * 1024u * 1024u; ++i) longWork.code(0x00, 0, 0);
        device.takeStart(9u, mem.m_vif1, game.rt.vu1());
        open(9u);
        device.submit(picture(seen, 9u, longWork.bytes()));
        check(seen.waitPackets(static_cast<uint32_t>(ps2x::PictureDevice::kBatchPackets)),
              "23. a picture of frame 9: its first batch is read while its VIF1 work goes on");
        device.takeStart(10u, mem.m_vif1, game.rt.vu1());
        check(seen.waitDone(1u), "23. the picture is answered");
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            check(!seen.done.empty() && seen.done[0].drawn && seen.packets == many,
                  "23. frame 10's start did not give it up: drawn whole, every packet read");
        }
        seen.take();
        open(10u);
    }

    // 25
    device.takeStart(11u, mem.m_vif1, game.rt.vu1());
    open(11u);
    device.submit(picture(seen, 9u, body));
    check(seen.waitDone(1u), "25. a picture of frame 9 handed over after frame 11's start is answered");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(!seen.done.empty() && !seen.done[0].drawn && seen.gif.empty(),
              "25. it is given up at frame 11 (its memory takes frame 11's pages): not drawn, nothing read");
    }
    seen.take();

    // 26, a frame whose opening never came: its memory never got its pages
    device.takeStart(12u, mem.m_vif1, game.rt.vu1());
    device.submit(picture(seen, 12u, body));
    device.waitIdle();
    device.takeStart(13u, mem.m_vif1, game.rt.vu1());
    open(13u);
    check(seen.waitDone(1u), "26. a picture of frame 12, which was never opened, is answered at frame 13's opening");
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        check(!seen.done.empty() && !seen.done[0].drawn && seen.gif.empty(),
              "26. it is dropped there: a frame's pictures are read only after its own opening (its page copy)");
    }
    seen.take();
    device.waitIdle();
}
} // namespace

int main()
{
#ifdef _WIN32
    _putenv_s("PS2X_GS_BACKEND", "cpu");
#else
    setenv("PS2X_GS_BACKEND", "cpu", 1);   // no GS work is done here; the VU1 calls only want a GS to name
#endif
    try
    {
        run();
        runTwoDevices();
        runSideOrder();
        runDeviceCount();
        runDeviceIndex();
        runOwnReader();
        runKeepTwo();
    }
    catch (const std::exception &error)
    {
        std::printf("FAIL  exception: %s\n", error.what());
        return 1;
    }
    std::printf("%s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
