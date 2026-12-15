#pragma once

#ifdef RE3_NATIVE_VULKAN
#include <vulkan/vulkan.h>
#include <cstdint>

namespace rw { struct Raster; struct Texture; }

namespace re3::vulkan {

// Register before Engine::open and install the callbacks after Engine::start.
void RegisterNativeRasterPlugin();
void InstallNativeRasterDriver();

// Call before rendering, after waiting for the selected graphics queue frame slot.
// Keep the frame slot count fixed until ReleaseNativeRasters.
VkResult UploadNativeRasters(VkPhysicalDevice physical, VkDevice device, VkCommandBuffer commands,
                             unsigned frameSlot = 0, unsigned frameSlotCount = 1);
// Call after presenting. VICECITYX_VK_RASTER_TRACE controls collection.
void RecordNativeRasterFrame(bool gameplay, bool presented);
// Call before dispatching a new game phase so pending uploads stay in the old phase.
void SetNativeRasterTraceGameplay(bool gameplay);
bool ResolveNativeRaster(rw::Texture *texture, VkDescriptorImageInfo &descriptor, bool &hasAlpha);
bool ResolveNativeRaster(rw::Raster *raster, uint32_t filterAddressing,
                         VkDescriptorImageInfo &descriptor, bool &hasAlpha);

// Call outside rendering. Offscreen color uses the same bottom-up convention as
// librw textures. Use a negative viewport height when rendering into it.
VkResult PrepareNativeCameraRaster(rw::Raster *raster, VkPhysicalDevice physical, VkDevice device,
                                   VkCommandBuffer commands, VkFormat format, VkImageView &view);
bool FinishNativeCameraRaster(rw::Raster *raster, VkCommandBuffer commands);
// sourceRect and destinationOffset use top-left-origin coordinates.
VkResult CopyNativeCameraRaster(rw::Raster *destination, VkPhysicalDevice physical, VkDevice device,
                                VkCommandBuffer commands, VkImage source, VkFormat sourceFormat,
                                VkImageLayout sourceLayout, VkRect2D sourceRect,
                                VkOffset2D destinationOffset);
void ReleaseNativeRasters();

} // namespace re3::vulkan
#endif
