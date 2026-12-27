// Issue 071 (GitHub #13): the renderer library on a graphics card that has VK_EXT_descriptor_buffer but lacks
// combinedImageSamplerDescriptorSingleArray (Intel Arc on Windows). The library then uses plain descriptor sets, and
// everything it prepares has to follow that decision, not the mere presence of the extension.
//
// No game needed. The test uses the PC's own card: first as it is (the reference: a failure there is the card's or the
// test's, not this issue's), then with the extension switched on and marked as not usable, as on the player's card.
// Exit code: 0 passed, 1 failed, 77 skipped (no usable Vulkan card, or one without the extension).
#include "gs/gs_descriptor_fallback.h"
#include "gs_interface.hpp"
#include "context.hpp"
#include "device.hpp"
#include "thread_id.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
constexpr int kSkipped = 77;
constexpr uint32_t kVramBytes = 4u << 20;
constexpr uint32_t kSize = 64;                  // the picture is 64 x 64 pixels of 32 bits: two GS pages
constexpr uint32_t kPictureBytes = kSize * kSize * 4;
constexpr uint32_t kTextureBlock = 0x2000;      // 2 MB, the start of a page
constexpr uint32_t kTextureOffset = kTextureBlock * 256;
using Reg = ParallelGS::RegisterAddr;

enum class Way { AsIs, Fallback };
enum class Outcome { Drawn, Unusable, Failed };

int s_failures = 0;
void say(const char *text)
{
    std::printf("%s\n", text);
    std::fflush(stdout);                        // the last line before a crash says where it happened
}
void check(bool ok, const char *what)
{
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    std::fflush(stdout);
    if (!ok) ++s_failures;
}

void draw(ParallelGS::GSInterface &gs)
{
    // The picture goes into GS memory as a texture ...
    gs.write_register(Reg::BITBLTBUF, (uint64_t(kTextureBlock) << 32) | (uint64_t(kSize / 64) << 48));
    gs.write_register(Reg::TRXPOS, uint64_t(0));
    gs.write_register(Reg::TRXREG, uint64_t(kSize) | (uint64_t(kSize) << 32));
    gs.write_register(Reg::TRXDIR, uint64_t(0));
    std::vector<uint32_t> packet(4 + kSize * kSize);
    const uint64_t tag = (kPictureBytes / 16) | (1ull << 15) | (2ull << 58); // GIF tag: IMAGE, end of packet
    std::memcpy(packet.data(), &tag, sizeof(tag));
    for (uint32_t i = 0; i < kSize * kSize; ++i)
        packet[4 + i] = 0x80000000u | (i * 2654435761u >> 8);
    gs.gif_transfer(2, packet.data(), packet.size() * sizeof(uint32_t));

    // ... and is drawn one to one to the start of GS memory.
    gs.write_register(Reg::PRMODECONT, uint64_t(1));
    gs.write_register(Reg::FRAME_1, uint64_t(kSize / 64) << 16);
    gs.write_register(Reg::ZBUF_1, uint64_t(128) | (1ull << 32)); // depth at 1 MB, never written
    gs.write_register(Reg::SCISSOR_1, (uint64_t(kSize - 1) << 16) | (uint64_t(kSize - 1) << 48));
    gs.write_register(Reg::XYOFFSET_1, uint64_t(0));
    gs.write_register(Reg::TEX0_1, uint64_t(kTextureBlock) | (uint64_t(kSize / 64) << 14) | (6ull << 26) | (6ull << 30) |
                                       (1ull << 34) | (1ull << 35)); // 64 x 64, with alpha, texture colour as it is
    gs.write_register(Reg::TEX1_1, uint64_t(0));
    gs.write_register(Reg::CLAMP_1, uint64_t(0));
    gs.write_register(Reg::TEST_1, (1ull << 16) | (1ull << 17)); // depth test: always
    gs.write_register(Reg::FBA_1, uint64_t(0));
    gs.write_register(Reg::COLCLAMP, uint64_t(1));
    gs.write_register(Reg::PRIM, uint64_t(6) | (1ull << 4) | (1ull << 8)); // sprite, textured, texel coordinates
    gs.write_register(Reg::RGBAQ, uint64_t(0x80808080u) | (0x3f800000ull << 32));
    const uint64_t end = kSize * 16;
    gs.write_register(Reg::UV, uint64_t(8) | (uint64_t(8) << 16));
    gs.write_register(Reg::XYZ2, uint64_t(0));
    gs.write_register(Reg::UV, (end + 8) | ((end + 8) << 16));
    gs.write_register(Reg::XYZ2, end | (end << 16));
}

Outcome run(Way way, std::vector<uint8_t> &vram)
{
    // Declaration order: the interface goes before the device, the device before the context.
    Vulkan::Context context;
    Vulkan::Device device;
    ParallelGS::GSInterface gs;

    context.set_num_thread_indices(1);
    Vulkan::ContextCreationFlags flags = GSDescriptorFallback::creationFlags;
    if (way == Way::AsIs)
        flags |= Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT;
    if (!context.init_instance_and_device(nullptr, 0, nullptr, 0, flags))
        return Outcome::Unusable;
    if (way == Way::Fallback && !GSDescriptorFallback::apply(context))
        return Outcome::Unusable;
    device.set_context(context);
    device.init_frame_contexts(4);

    if (way == Way::Fallback)
    {
        say(" a picture is made (memory_allocator.cpp, create_image_view)");
        auto info = Vulkan::ImageCreateInfo::immutable_2d_image(16, 16, VK_FORMAT_R8G8B8A8_UNORM);
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.initial_layout = VK_IMAGE_LAYOUT_GENERAL;
        auto image = device.create_image(info);
        check(bool(image), "the picture exists");
        if (!image)
            return Outcome::Failed;
        // The pools these come from are only set up when descriptor buffer or heap is used: a pointer here is memory
        // of size zero into which the driver was told to write a descriptor.
        const auto &view = image->get_view().get_view();
        check(!view.sampled && !view.storage, "nothing was written into memory that was never set up");
    }

    say(" the renderer starts");
    if (!gs.init(&device, ParallelGS::GSOptions{}))
        return Outcome::Unusable;
    say(" a textured picture is drawn (shader.cpp, the update templates)");
    draw(gs);
    gs.flush();
    say(" GS memory is read back");
    const void *mapped = gs.map_vram_read(0, kVramBytes);
    if (!mapped)
        return Outcome::Failed;
    const auto *bytes = static_cast<const uint8_t *>(mapped);
    vram.assign(bytes, bytes + kVramBytes);
    device.wait_idle();
    return Outcome::Drawn;
}

bool drawnRight(const std::vector<uint8_t> &vram)
{
    // Same format and width, both at the start of a page: the two copies lie the same way in GS memory.
    bool any = false;
    for (uint32_t i = 0; i < kPictureBytes; ++i)
        any |= (i % 4 != 3) && vram[kTextureOffset + i] != 0;
    return any && std::memcmp(vram.data(), vram.data() + kTextureOffset, kPictureBytes) == 0;
}
}

int main()
{
    // The shaders are compiled when they are first needed: compiling all of them ahead takes minutes on some drivers.
#ifdef _WIN32
    _putenv_s("PGS_SKIP_COMPILATION_TASKS", "1");
#else
    setenv("PGS_SKIP_COMPILATION_TASKS", "1", 1);
#endif
    Util::register_thread_index(0);
    if (!Vulkan::Context::init_loader(nullptr))
    {
        say("SKIPPED: no Vulkan on this PC");
        return kSkipped;
    }

    say("the card as it is:");
    std::vector<uint8_t> reference, fallback;
    const Outcome asIs = run(Way::AsIs, reference);
    if (asIs == Outcome::Unusable)
    {
        say("SKIPPED: no graphics card the renderer can use");
        return kSkipped;
    }
    check(asIs == Outcome::Drawn && drawnRight(reference), "the picture is drawn right (the test itself works)");
    if (s_failures)
        return 1;

    say("the card without a usable descriptor buffer (the player's case):");
    const Outcome outcome = run(Way::Fallback, fallback);
    if (outcome == Outcome::Unusable)
    {
        say("SKIPPED: this card has no VK_EXT_descriptor_buffer");
        return kSkipped;
    }
    check(outcome == Outcome::Drawn && drawnRight(fallback), "the picture is drawn right");
    check(reference == fallback, "all of GS memory is the same as with the card as it is");
    say(s_failures ? "FAILED" : "PASSED");
    return s_failures ? 1 : 0;
}
