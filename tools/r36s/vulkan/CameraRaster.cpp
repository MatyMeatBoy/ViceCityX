#include "CameraRaster.h"

#include <climits>
#include <cstdint>

namespace re3::vulkan {
namespace {

struct ImageAccess
{
    VkPipelineStageFlags stages;
    VkAccessFlags access;
};

ImageAccess GetAccess(VkImageLayout layout)
{
    switch (layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT};
    default:
        return {VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0};
    }
}

void TransitionImage(VkCommandBuffer commands, VkImage image, VkImageAspectFlags aspects,
                     VkImageLayout oldLayout, VkImageLayout newLayout)
{
    const ImageAccess before = GetAccess(oldLayout);
    const ImageAccess after = GetAccess(newLayout);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = before.access;
    barrier.dstAccessMask = after.access;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspects, 0, 1, 0, 1};
    vkCmdPipelineBarrier(commands, before.stages, after.stages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

VkFormatFeatureFlags OptimalFeatures(VkPhysicalDevice physical, VkFormat format)
{
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
    return properties.optimalTilingFeatures;
}

} // namespace

CameraRaster::~CameraRaster()
{
    Reset();
}

void CameraRaster::Reset()
{
    if (view)
        vkDestroyImageView(device, view, nullptr);
    if (image)
        vkDestroyImage(device, image, nullptr);
    if (memory)
        vkFreeMemory(device, memory, nullptr);
    view = VK_NULL_HANDLE;
    image = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

VkResult CameraRaster::Open(VkPhysicalDevice gpu, VkDevice target, VkExtent2D size,
                            VkFormat imageFormat, VkImageAspectFlags aspect)
{
    const bool isColor = aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    const bool isDepth = aspect == VK_IMAGE_ASPECT_DEPTH_BIT ||
                         aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (image || !gpu || !target || !size.width || !size.height || (!isColor && !isDepth))
        return VK_ERROR_INITIALIZATION_FAILED;

    VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    create.imageType = VK_IMAGE_TYPE_2D;
    create.format = imageFormat;
    create.extent = {size.width, size.height, 1};
    create.mipLevels = create.arrayLayers = 1;
    create.samples = VK_SAMPLE_COUNT_1_BIT;
    create.tiling = VK_IMAGE_TILING_OPTIMAL;
    create.usage = isColor ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                           : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkImageFormatProperties properties{};
    VkResult result = vkGetPhysicalDeviceImageFormatProperties(gpu, imageFormat, create.imageType,
        create.tiling, create.usage, create.flags, &properties);
    if (result != VK_SUCCESS)
        return result;
    if (size.width > properties.maxExtent.width || size.height > properties.maxExtent.height)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    device = target;
    result = vkCreateImage(device, &create, nullptr, &image);
    if (result != VK_SUCCESS)
        return result;
    VkMemoryRequirements requirements{};
    VkPhysicalDeviceMemoryProperties types{};
    vkGetImageMemoryRequirements(device, image, &requirements);
    vkGetPhysicalDeviceMemoryProperties(gpu, &types);
    uint32_t index = UINT32_MAX;
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) &&
            (types.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            index = i;
            break;
        }
    }
    if (index == UINT32_MAX) {
        Reset();
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = index;
    result = vkAllocateMemory(device, &allocation, nullptr, &memory);
    if (result == VK_SUCCESS)
        result = vkBindImageMemory(device, image, memory, 0);
    if (result == VK_SUCCESS) {
        VkImageViewCreateInfo imageView{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        imageView.image = image;
        imageView.viewType = VK_IMAGE_VIEW_TYPE_2D;
        imageView.format = imageFormat;
        imageView.subresourceRange = {aspect, 0, 1, 0, 1};
        result = vkCreateImageView(device, &imageView, nullptr, &view);
    }
    if (result != VK_SUCCESS) {
        Reset();
        return result;
    }
    physical = gpu;
    extent = size;
    aspects = aspect;
    format = imageFormat;
    return VK_SUCCESS;
}

void CameraRaster::Transition(VkCommandBuffer commands, VkImageLayout destination)
{
    TransitionImage(commands, image, aspects, layout, destination);
    layout = destination;
}

bool CameraRaster::PrepareAttachment(VkCommandBuffer commands)
{
    if (!image || !commands)
        return false;
    const VkImageLayout attachment = aspects == VK_IMAGE_ASPECT_COLOR_BIT ?
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    Transition(commands, attachment);
    return true;
}

bool CameraRaster::PrepareSampling(VkCommandBuffer commands)
{
    if (!image || !commands || aspects != VK_IMAGE_ASPECT_COLOR_BIT || layout == VK_IMAGE_LAYOUT_UNDEFINED)
        return false;
    if (layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        Transition(commands, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}

VkResult CameraRaster::CopyColor(VkCommandBuffer commands, VkImage source, VkFormat sourceFormat,
                                 VkImageLayout sourceLayout, VkRect2D sourceRect,
                                 VkOffset2D destinationOffset, bool flipVertically)
{
    if (!image || !source || !commands || image == source || aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        sourceLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
        sourceRect.offset.x < 0 || sourceRect.offset.y < 0 || destinationOffset.x < 0 ||
        destinationOffset.y < 0 || !sourceRect.extent.width || !sourceRect.extent.height ||
        uint64_t(sourceRect.offset.x) + sourceRect.extent.width > INT32_MAX ||
        uint64_t(sourceRect.offset.y) + sourceRect.extent.height > INT32_MAX ||
        uint64_t(destinationOffset.x) + sourceRect.extent.width > extent.width ||
        uint64_t(destinationOffset.y) + sourceRect.extent.height > extent.height)
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool blit = flipVertically || sourceFormat != format;
    if (blit && (!(OptimalFeatures(physical, sourceFormat) & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
                 !(OptimalFeatures(physical, format) & VK_FORMAT_FEATURE_BLIT_DST_BIT)))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    const bool initialize = layout == VK_IMAGE_LAYOUT_UNDEFINED &&
        (sourceRect.extent.width != extent.width || sourceRect.extent.height != extent.height);
    Transition(commands, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (initialize) {
        const VkClearColorValue color{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(commands, image, layout, &color, 1, &range);
        Transition(commands, layout);
    }
    const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkImageLayout transferSource = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    TransitionImage(commands, source, VK_IMAGE_ASPECT_COLOR_BIT, sourceLayout, transferSource);
    if (blit) {
        VkImageBlit region{};
        region.srcSubresource = region.dstSubresource = layers;
        region.srcOffsets[0] = {sourceRect.offset.x, sourceRect.offset.y, 0};
        region.srcOffsets[1] = {sourceRect.offset.x + int32_t(sourceRect.extent.width),
                                sourceRect.offset.y + int32_t(sourceRect.extent.height), 1};
        region.dstOffsets[0] = {destinationOffset.x, destinationOffset.y, 0};
        region.dstOffsets[1] = {destinationOffset.x + int32_t(sourceRect.extent.width),
                                destinationOffset.y + int32_t(sourceRect.extent.height), 1};
        if (flipVertically) {
            region.dstOffsets[0].y = region.dstOffsets[1].y;
            region.dstOffsets[1].y = destinationOffset.y;
        }
        vkCmdBlitImage(commands, source, transferSource, image, layout, 1, &region, VK_FILTER_NEAREST);
    } else {
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = layers;
        region.srcOffset = {sourceRect.offset.x, sourceRect.offset.y, 0};
        region.dstOffset = {destinationOffset.x, destinationOffset.y, 0};
        region.extent = {sourceRect.extent.width, sourceRect.extent.height, 1};
        vkCmdCopyImage(commands, source, transferSource, image, layout, 1, &region);
    }
    TransitionImage(commands, source, VK_IMAGE_ASPECT_COLOR_BIT, transferSource, sourceLayout);
    PrepareSampling(commands);
    return VK_SUCCESS;
}

} // namespace re3::vulkan
