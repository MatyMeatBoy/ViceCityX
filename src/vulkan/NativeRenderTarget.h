#pragma once

#ifdef RE3_NATIVE_VULKAN
#include <vulkan/vulkan.h>

namespace re3::vulkan {

VkExtent2D NativeRenderExtent();
bool NativeRenderInverted();

}
#endif
