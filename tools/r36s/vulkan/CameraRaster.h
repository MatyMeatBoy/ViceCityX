#pragma once

#include <vulkan/vulkan.h>

namespace re3::vulkan {

// Recording and destruction are externally synchronized on the graphics queue.
class CameraRaster
{
public:
    CameraRaster() = default;
    ~CameraRaster();
    CameraRaster(const CameraRaster &) = delete;
    CameraRaster &operator=(const CameraRaster &) = delete;

    VkResult Open(VkPhysicalDevice physical, VkDevice device, VkExtent2D extent,
                  VkFormat format, VkImageAspectFlags aspects);
    bool PrepareAttachment(VkCommandBuffer commands);
    bool PrepareSampling(VkCommandBuffer commands);
    VkResult CopyColor(VkCommandBuffer commands, VkImage source, VkFormat sourceFormat,
                       VkImageLayout sourceLayout, VkRect2D sourceRect,
                       VkOffset2D destinationOffset, bool flipVertically);

    VkImage Image() const { return image; }
    VkImageView View() const { return view; }
    VkFormat Format() const { return format; }
    VkImageLayout Layout() const { return layout; }

private:
    void Transition(VkCommandBuffer commands, VkImageLayout destination);
    void Reset();

    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkImageAspectFlags aspects = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

} // namespace re3::vulkan
