// DW5XL-TEST issue 049, amendment v3.25 (approved 2026-11-22), M3: the pictures' GS memories on a device object of
// their own on the same graphics card (GSRasterBackend::MakePicturesMemory), so that drawing and reading pictures
// never waits for the game's renderer lock nor the game's for theirs (fact 21). No game data. At render scale 1 and 4:
//   1. two picture memories are made (the memories by turns); they share a device object with each other, not with
//      the game's memory;
//   2. every page of the game's memory is copied into the first, on the graphics card across the two device
//      objects: its memory and its picture equal the game's;
//   3. drawn over on the picture memory, the game's memory and its picture stay as they were, byte for byte;
//   4. the game's memory goes on; only the changed pages are copied into the second picture memory: it equals the
//      game's again;
//   5. the game's memory and a picture memory are drawn on and read from two threads at the same time, many times:
//      nothing hangs, and a copy afterwards gives the game's memory exactly.
// Exit code 77: no Vulkan device (skipped).
#include "runtime/gs/gs_vulkan_backend.h"
#include "test_one_program.h"

#include <atomic>
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
int g_failures = 0;

void check(bool ok, const char *what, uint32_t scale)
{
    std::printf("%s  scale %ux: %s\n", ok ? "ok  " : "FAIL", scale, what);
    if (!ok)
        ++g_failures;
}

GSContext buffer(uint32_t fbp, uint16_t lastRow)
{
    GSContext c{};
    c.frame.fbp = fbp;
    c.frame.fbw = 8u;
    c.frame.psm = GS_PSM_CT32;
    c.scissor.x0 = 0u;
    c.scissor.x1 = 511u;
    c.scissor.y0 = 0u;
    c.scissor.y1 = lastRow;
    c.zbuf.zbp = 120u;
    c.zbuf.zmask = true;
    return c;
}

void draw(GSRasterBackend &backend, const GSContext &c, uint32_t rgba, float x, float y)
{
    backend.ClearFramebuffer(c, rgba);
    GSPrimitiveBatch b{};
    b.state.context = c;
    b.state.context.test = 0;
    b.state.context.zbuf.zmask = true;
    b.state.prim.type = GS_PRIM_TRIANGLE;
    b.state.colclamp = 1;
    b.vertexCount = 3;
    const float corners[3][2] = {{10.3f, 5.7f}, {300.2f, 40.1f}, {120.6f, 190.9f}};
    for (int i = 0; i < 3; ++i)
    {
        b.vertices[i].x = x + corners[i][0];
        b.vertices[i].y = y + corners[i][1];
        b.vertices[i].r = uint8_t(~rgba);
        b.vertices[i].g = uint8_t(~(rgba >> 8));
        b.vertices[i].b = uint8_t(~(rgba >> 16));
        b.vertices[i].a = 0x80u;
    }
    backend.Submit(b);
}

GSPresentationRequest request()
{
    GSPresentationRequest r{};
    r.pmode = 0x8001u;
    r.smode2 = 0u;
    r.dispfb1 = 0u | (8ull << 9);
    r.display1 = (4ull << 23) | (2559ull << 32) | (255ull << 44);
    return r;
}

std::vector<uint8_t> picture(GSRasterBackend &backend, uint64_t tick)
{
    GSPresentationRequest r = request();
    r.vsyncTick = tick;
    if (!backend.SubmitFieldScanout(r))
        return {};
    PresentationFrame frame;
    for (int attempt = 0; attempt < 100 && !backend.CollectFieldScanouts(frame, tick, tick); ++attempt)
    {
    }
    return frame ? frame.pixels : std::vector<uint8_t>{};
}

std::vector<uint8_t> memory(GSRasterBackend &backend)
{
    std::vector<uint8_t> out;
    backend.Flush();
    backend.SnapshotVram(out);
    return out;
}

void addBuffer(std::bitset<512> &pages, uint32_t fbp, uint32_t rows)
{
    for (uint32_t page = fbp; page < fbp + (rows + 3u) / 4u && page < 512u; ++page)
        pages.set(page);
}

void run(uint32_t scale)
{
    GSVulkanBackend game;
    std::vector<uint8_t> vram(4u << 20);
    uint32_t seed = 0x9E3779B9u;
    for (uint8_t &b : vram)
    {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(seed >> 24);
    }
    game.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
    game.SetResolutionScale(scale);
    const GSContext display = buffer(0u, 255u), second = buffer(64u, 223u);
    draw(game, display, 0x80204060u, 0.0f, 0.0f);
    draw(game, second, 0x80806040u, 3.0f, 2.0f);
    const std::vector<uint8_t> pictureGame = picture(game, 1u);
    const std::vector<uint8_t> memoryGame = memory(game);
    check(!pictureGame.empty(), "the game's memory's picture is read", scale);

    // 1
    std::vector<uint8_t> blank0(4u << 20, 0u), blank1(4u << 20, 0u);
    std::unique_ptr<GSRasterBackend> even = game.MakePicturesMemory();
    std::unique_ptr<GSRasterBackend> odd = game.MakePicturesMemory();
    check(even && odd, "two picture memories are made on a device object of the pictures' own", scale);
    if (!even || !odd)
        return;
    even->Initialize(blank0.data(), static_cast<uint32_t>(blank0.size()));
    odd->Initialize(blank1.data(), static_cast<uint32_t>(blank1.size()));
    check(!even->SharesDeviceWith(game) && even->SharesDeviceWith(*odd) && odd->SharesDeviceWith(*even),
          "they share a device object with each other, not with the game's memory", scale);

    // 2
    std::bitset<512> all;
    all.set();
    check(even->CopyPagesFrom(game, all), "every page is copied across the two device objects", scale);
    check(memory(*even) == memoryGame, "the picture memory equals the game's", scale);
    check(picture(*even, 1u) == pictureGame, "and so does its picture", scale);

    // 3
    draw(*even, display, 0x80C01020u, 40.0f, 20.0f);
    draw(*even, second, 0x8010C0A0u, 60.0f, 10.0f);
    const std::vector<uint8_t> pictureEven = picture(*even, 2u);
    check(!pictureEven.empty() && pictureEven != pictureGame, "drawn over, the picture memory's picture changes", scale);
    check(memory(game) == memoryGame, "the game's memory is as it was", scale);
    check(picture(game, 2u) == pictureGame, "the game's picture is as it was", scale);

    // 4
    check(odd->CopyPagesFrom(game, all), "the second picture memory gets every page", scale);
    draw(game, second, 0x80405060u, 9.0f, 7.0f);
    draw(game, display, 0x80302010u, 5.0f, 1.0f);
    const std::vector<uint8_t> pictureNew = picture(game, 3u);
    const std::vector<uint8_t> memoryNew = memory(game);
    std::bitset<512> changed;
    addBuffer(changed, 0u, 256u);
    addBuffer(changed, 64u, 224u);
    check(odd->CopyPagesFrom(game, changed), "the pages that changed are copied into the second", scale);
    check(memory(*odd) == memoryNew, "the second picture memory equals the game's again", scale);
    check(picture(*odd, 3u) == pictureNew, "and so does its picture", scale);

    // 5
    std::atomic<bool> gameAlive{true}, picturesAlive{true};
    std::thread gameThread([&] {
        for (uint32_t i = 0; i < 60u && gameAlive.load(); ++i)
        {
            draw(game, second, 0x80000000u | (i * 0x030507u), float(i), 1.0f);
            if (i % 3u == 0u)
                game.Flush();
            if (i % 10u == 0u && picture(game, 100u + i).empty())
                gameAlive.store(false);
        }
        game.Flush();
    });
    std::thread picturesThread([&] {
        for (uint32_t i = 0; i < 60u && picturesAlive.load(); ++i)
        {
            draw(*even, second, 0x80FFFFFFu ^ (i * 0x070503u), 2.0f, float(i));
            if (i % 4u == 0u)
                even->Flush();
            if (i % 10u == 0u && picture(*even, 200u + i).empty())
                picturesAlive.store(false);
        }
        even->Flush();
    });
    gameThread.join();
    picturesThread.join();
    check(gameAlive.load() && picturesAlive.load(), "the game's and a picture memory used on two threads at once", scale);
    check(even->CopyPagesFrom(game, all) && memory(*even) == memory(game),
          "a copy afterwards gives the game's memory exactly", scale);
    odd.reset();
    even.reset(); // the picture memories go before the game's
}
} // namespace

int DW5XL_TEST_MAIN(gs_pictures_device)()
{
    try
    {
        GSVulkanBackend probe;
    }
    catch (const std::exception &error)
    {
        std::printf("SKIPPED: no Vulkan GS renderer here (%s)\n", error.what());
        return 77;
    }
    try
    {
        run(1u);
        run(4u);
    }
    catch (const std::exception &error)
    {
        std::printf("FAIL  exception: %s\n", error.what());
        return 1;
    }
    std::printf("%s\n", g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
