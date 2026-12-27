// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// DW5XL (issue 072): which of the renderer library's ways of handing resources to the graphics card is in use, in words
// for the log. The library decides it in Granite's context.cpp (supports_descriptor_buffer) and does not say so.
#include "context.hpp"

namespace GSDescriptorReport
{
inline const char *describe(const Vulkan::DeviceFeatures &features)
{
    if (features.descriptor_heap_features.descriptorHeap)
        return "heap (VK_EXT_descriptor_heap)";
    if (features.supports_descriptor_buffer)
        return "buffer (VK_EXT_descriptor_buffer)";
    if (!features.descriptor_buffer_features.descriptorBuffer)
        return "plain sets (no descriptor heap or buffer enabled)";
    if (!features.descriptor_buffer_properties.combinedImageSamplerDescriptorSingleArray)
        return "plain sets (VK_EXT_descriptor_buffer not usable: no combinedImageSamplerDescriptorSingleArray)";
    return "plain sets (VK_EXT_descriptor_buffer not usable: its ranges are too small)";
}
}
