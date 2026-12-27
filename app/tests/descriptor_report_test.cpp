// Issue 072: the log says which of the renderer library's three ways of handing resources to the graphics card is in
// use, and why. The library itself no longer writes that, and a player's report needs it (071, GitHub #13).
// Made-up cards only: needs neither a graphics card nor the game.
#include "gs/gs_descriptor_report.h"
#include <cstdio>
#include <string>

namespace
{
int s_failures = 0;
void expect(const char *card, const Vulkan::DeviceFeatures &features, const char *wanted)
{
    const std::string got = GSDescriptorReport::describe(features);
    const bool ok = got == wanted;
    std::printf("%s: %s\n  got    %s\n", ok ? "ok  " : "FAIL", card, got.c_str());
    if (!ok)
    {
        std::printf("  wanted %s\n", wanted);
        ++s_failures;
    }
}
}

int main()
{
    Vulkan::DeviceFeatures none{};
    expect("a card with neither extension", none, "plain sets (no descriptor heap or buffer enabled)");

    Vulkan::DeviceFeatures heap{};
    heap.descriptor_heap_features.descriptorHeap = VK_TRUE;
    heap.supports_descriptor_buffer_or_heap = true;
    expect("a card with the heap", heap, "heap (VK_EXT_descriptor_heap)");

    Vulkan::DeviceFeatures buffer{};
    buffer.descriptor_buffer_features.descriptorBuffer = VK_TRUE;
    buffer.descriptor_buffer_properties.combinedImageSamplerDescriptorSingleArray = VK_TRUE;
    buffer.supports_descriptor_buffer = true;
    buffer.supports_descriptor_buffer_or_heap = true;
    expect("a card with a usable buffer", buffer, "buffer (VK_EXT_descriptor_buffer)");

    // Intel Arc on Windows: the extension is there, the library cannot use it.
    Vulkan::DeviceFeatures arc{};
    arc.descriptor_buffer_features.descriptorBuffer = VK_TRUE;
    expect("a card without combinedImageSamplerDescriptorSingleArray", arc,
           "plain sets (VK_EXT_descriptor_buffer not usable: no combinedImageSamplerDescriptorSingleArray)");

    Vulkan::DeviceFeatures small{};
    small.descriptor_buffer_features.descriptorBuffer = VK_TRUE;
    small.descriptor_buffer_properties.combinedImageSamplerDescriptorSingleArray = VK_TRUE;
    expect("a card whose buffer ranges are too small", small,
           "plain sets (VK_EXT_descriptor_buffer not usable: its ranges are too small)");

    std::printf("%s\n", s_failures ? "FAILED" : "PASSED");
    return s_failures ? 1 : 0;
}
