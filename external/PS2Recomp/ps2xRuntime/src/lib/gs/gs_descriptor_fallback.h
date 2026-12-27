// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// DW5XL-DEBUG (issue 071): puts the renderer library on the way it takes on a card that has VK_EXT_descriptor_buffer
// but lacks combinedImageSamplerDescriptorSingleArray (Intel Arc on Windows): the extension is on, the library must not
// use it and works with plain descriptor sets. Used by PS2X_GS_DESCRIPTORS=fallback and by descriptor_fallback_test.
#include "context.hpp"

namespace GSDescriptorFallback
{
// The context must be created without the descriptor heap, which the library would prefer.
inline constexpr Vulkan::ContextCreationFlags creationFlags =
    Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT | Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT;

// Call between init_instance_and_device() and Device::set_context(), which copies the record changed here. The caller
// owns the context and it is not const; the library has no setter for this. False: the card has no descriptor buffer.
inline bool apply(Vulkan::Context &context)
{
    auto &features = const_cast<Vulkan::DeviceFeatures &>(context.get_enabled_device_features());
    if (!features.descriptor_buffer_features.descriptorBuffer)
        return false;
    features.descriptor_buffer_properties.combinedImageSamplerDescriptorSingleArray = VK_FALSE;
    features.supports_descriptor_buffer = false;
    features.supports_descriptor_buffer_or_heap = false;
    return true;
}
}
