#include "Texture.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>

namespace re3::vulkan {
namespace {

constexpr VkFormat ImageFormat = VK_FORMAT_R8G8B8A8_UNORM;

uint32_t Filter(uint32_t filterAddressing)
{
    const uint32_t filter = filterAddressing & 255;
    return filter >= 1 && filter <= 6 ? filter : 2;
}

VkSamplerAddressMode Address(uint32_t mode)
{
    switch (mode) {
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

uint32_t FindMemory(const VkPhysicalDeviceMemoryProperties &memory, uint32_t mask,
                    VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred)
{
    uint32_t fallback = UINT32_MAX;
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        const auto flags = memory.memoryTypes[i].propertyFlags;
        if (!(mask & (1u << i)) || (flags & required) != required)
            continue;
        if ((flags & preferred) == preferred)
            return i;
        if (fallback == UINT32_MAX)
            fallback = i;
    }
    return fallback;
}

uint32_t MipCount(VkExtent2D extent)
{
    uint32_t count = 0;
    for (uint32_t size = std::max(extent.width, extent.height); size; size >>= 1)
        ++count;
    return count;
}

uint32_t BytesPerPixel(TexturePixels type)
{
    switch (type) {
    case TexturePixels::Rgba8:
    case TexturePixels::Bgra8: return 4;
    case TexturePixels::Rgb8: return 3;
    case TexturePixels::Pal8: return 1;
    }
    return 0;
}

using MipCopies = std::array<VkBufferImageCopy, std::numeric_limits<uint32_t>::digits>;

bool SetupCopies(const TextureSource &source, MipCopies &copies, size_t &bytes)
{
    const uint32_t pixelBytes = BytesPerPixel(source.pixels);
    if (!pixelBytes || (source.pixels == TexturePixels::Pal8 &&
        (!source.paletteRgba || !source.paletteEntries || source.paletteEntries > 256)))
        return false;
    uint32_t width = source.extent.width;
    uint32_t height = source.extent.height;
    for (uint32_t level = 0; level < source.levels.size(); ++level) {
        const auto &input = source.levels[level];
        const size_t row = size_t(width) * pixelBytes;
        const size_t pitch = input.rowPitch ? input.rowPitch : row;
        if (!input.pixels || pitch < row || input.bytes < row ||
            height - 1 > (input.bytes - row) / pitch ||
            height > (std::numeric_limits<size_t>::max() - bytes) / (size_t(width) * 4))
            return false;
        VkBufferImageCopy copy{};
        copy.bufferOffset = bytes;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        copy.imageExtent = {width, height, 1};
        copies[level] = copy;
        bytes += size_t(width) * height * 4;
        width = std::max(width >> 1, 1u);
        height = std::max(height >> 1, 1u);
    }
    return true;
}

bool ConvertMip(const TextureSource &source, uint32_t level, VkExtent3D extent, uint8_t *output)
{
    const auto &input = source.levels[level];
    const uint32_t pixelBytes = BytesPerPixel(source.pixels);
    const size_t pitch = input.rowPitch ? input.rowPitch : size_t(extent.width) * pixelBytes;
    const size_t rgbaRowBytes = size_t(extent.width) * 4;
    if (source.pixels == TexturePixels::Rgba8 && !source.bottomUp && pitch == rgbaRowBytes) {
        std::memcpy(output, input.pixels, rgbaRowBytes * extent.height);
        return true;
    }
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint32_t row = source.bottomUp ? extent.height - 1 - y : y;
        const auto *pixels = input.pixels + size_t(row) * pitch;
        if (source.pixels == TexturePixels::Rgba8) {
            std::memcpy(output, pixels, rgbaRowBytes);
            output += rgbaRowBytes;
            continue;
        }
        for (uint32_t x = 0; x < extent.width; ++x, output += 4, pixels += pixelBytes) {
            if (source.pixels == TexturePixels::Pal8) {
                if (*pixels >= source.paletteEntries)
                    return false;
                std::memcpy(output, source.paletteRgba + 4 * *pixels, 4);
            } else {
                const bool bgr = source.pixels == TexturePixels::Bgra8;
                output[0] = pixels[bgr ? 2 : 0];
                output[1] = pixels[1];
                output[2] = pixels[bgr ? 0 : 2];
                output[3] = bgr ? pixels[3] : 255;
            }
        }
    }
    return true;
}

void Barrier(VkCommandBuffer commands, VkImage image, uint32_t base, uint32_t count,
             VkImageLayout oldLayout, VkImageLayout newLayout,
             VkPipelineStageFlags before, VkPipelineStageFlags after,
             VkAccessFlags written, VkAccessFlags used)
{
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = written;
    barrier.dstAccessMask = used;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base, count, 0, 1};
    vkCmdPipelineBarrier(commands, before, after, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void MakeReadable(VkCommandBuffer commands, VkImage image, uint32_t base, uint32_t count,
                  VkImageLayout oldLayout, VkAccessFlags access)
{
    Barrier(commands, image, base, count, oldLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, access,
            VK_ACCESS_SHADER_READ_BIT);
}

void GenerateMips(VkCommandBuffer commands, VkImage image, VkExtent2D extent, uint32_t count)
{
    int32_t width = int32_t(extent.width);
    int32_t height = int32_t(extent.height);
    for (uint32_t level = 1; level < count; ++level) {
        Barrier(commands, image, level - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const int32_t nextWidth = std::max(width >> 1, 1);
        const int32_t nextHeight = std::max(height >> 1, 1);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1};
        blit.srcOffsets[1] = {width, height, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        blit.dstOffsets[1] = {nextWidth, nextHeight, 1};
        vkCmdBlitImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        MakeReadable(commands, image, level - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        width = nextWidth;
        height = nextHeight;
    }
    MakeReadable(commands, image, count - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
}

} // namespace

TextureStaging::~TextureStaging() { Reset(); }

void TextureStaging::Reset()
{
    if (buffer)
        vkDestroyBuffer(device, buffer, nullptr);
    if (memory)
        vkFreeMemory(device, memory, nullptr);
    buffer = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE;
    uploadBytes = allocatedBytes = capacity = 0;
    coherent = false;
}

Texture::~Texture() { Reset(); }

void Texture::Reset()
{
    if (sampler)
        vkDestroySampler(device, sampler, nullptr);
    if (view)
        vkDestroyImageView(device, view, nullptr);
    if (image)
        vkDestroyImage(device, image, nullptr);
    if (memory)
        vkFreeMemory(device, memory, nullptr);
    device = VK_NULL_HANDLE;
    image = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    view = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    levelCount = 0;
}

TextureUploadDevice::TextureUploadDevice(VkPhysicalDevice physical)
{
    if (!physical)
        return;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical, &properties);
    maxImageDimension2D = properties.limits.maxImageDimension2D;
    VkFormatProperties format{};
    vkGetPhysicalDeviceFormatProperties(physical, ImageFormat, &format);
    features = format.optimalTilingFeatures;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
}

VkResult Texture::Upload(VkPhysicalDevice physical, VkDevice target, VkCommandBuffer commands,
                         const TextureSource &source, TextureStaging &staging, TextureUploadTimes *times)
{
    if (staging.device)
        return VK_ERROR_INITIALIZATION_FAILED;
    return Upload(TextureUploadDevice(physical), target, commands, source, staging, times);
}

VkResult Texture::Upload(const TextureUploadDevice &physical, VkDevice target, VkCommandBuffer commands,
                         const TextureSource &source, TextureStaging &staging, TextureUploadTimes *times)
{
    if (!physical.maxImageDimension2D || !target || !commands || device ||
        !source.extent.width || !source.extent.height || source.levels.empty())
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint32_t availableLevels = MipCount(source.extent);
    if (std::max(source.extent.width, source.extent.height) > physical.maxImageDimension2D ||
        source.levels.size() > availableLevels || (source.generateMipmaps && source.levels.size() != 1))
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint32_t count = source.generateMipmaps ? availableLevels : uint32_t(source.levels.size());
    const bool linear = (Filter(source.filterAddressing) & 1) == 0;
    const bool generate = source.generateMipmaps && count > 1;
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (generate)
        required |= VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (generate || linear)
        required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((physical.features & required) != required)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    MipCopies copies;
    const uint32_t uploadedLevels = uint32_t(source.levels.size());
    size_t bytes = 0;
    if (!SetupCopies(source, copies, bytes))
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool reuseStaging = staging.device != VK_NULL_HANDLE;
    if (reuseStaging && (staging.device != target || staging.capacity < bytes))
        return VK_ERROR_INITIALIZATION_FAILED;

    using Clock = std::chrono::steady_clock;
    auto phaseBegin = times ? Clock::now() : Clock::time_point{};
    const auto finishPhase = [&phaseBegin](uint64_t &duration) {
        const auto end = Clock::now();
        duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - phaseBegin).count();
        phaseBegin = end;
    };

    Texture fresh;
    TextureStaging pending;
    fresh.device = pending.device = target;
    const auto &memories = physical.memory;
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = ImageFormat;
    imageInfo.extent = {source.extent.width, source.extent.height, 1};
    imageInfo.mipLevels = count;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (generate)
        imageInfo.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkResult result = vkCreateImage(target, &imageInfo, nullptr, &fresh.image);
    if (result != VK_SUCCESS)
        return result;
    VkMemoryRequirements requirement{};
    vkGetImageMemoryRequirements(target, fresh.image, &requirement);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirement.size;
    allocation.memoryTypeIndex = FindMemory(memories, requirement.memoryTypeBits, 0,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (allocation.memoryTypeIndex == UINT32_MAX)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    result = vkAllocateMemory(target, &allocation, nullptr, &fresh.memory);
    if (result == VK_SUCCESS)
        result = vkBindImageMemory(target, fresh.image, fresh.memory, 0);
    if (result != VK_SUCCESS)
        return result;

    VkImageViewCreateInfo imageView{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    imageView.image = fresh.image;
    imageView.viewType = VK_IMAGE_VIEW_TYPE_2D;
    imageView.format = ImageFormat;
    imageView.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, count, 0, 1};
    result = vkCreateImageView(target, &imageView, nullptr, &fresh.view);
    if (result != VK_SUCCESS)
        return result;
    if (source.createSampler) {
        result = CreateTextureSampler(target, source.filterAddressing, count, &fresh.sampler);
        if (result != VK_SUCCESS)
            return result;
    }
    if (times)
        finishPhase(times->imageSetupNs);

    auto &upload = reuseStaging ? staging : pending;
    if (!reuseStaging) {
        VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        result = vkCreateBuffer(target, &bufferInfo, nullptr, &pending.buffer);
        if (result != VK_SUCCESS)
            return result;
        vkGetBufferMemoryRequirements(target, pending.buffer, &requirement);
        allocation.allocationSize = requirement.size;
        allocation.memoryTypeIndex = FindMemory(memories, requirement.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (allocation.memoryTypeIndex == UINT32_MAX)
            return VK_ERROR_FEATURE_NOT_PRESENT;
        result = vkAllocateMemory(target, &allocation, nullptr, &pending.memory);
        if (result != VK_SUCCESS)
            return result;
        result = vkBindBufferMemory(target, pending.buffer, pending.memory, 0);
        if (result != VK_SUCCESS)
            return result;
        pending.capacity = bytes;
        pending.allocatedBytes = requirement.size;
        pending.coherent = (memories.memoryTypes[allocation.memoryTypeIndex].propertyFlags &
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    void *mapped = nullptr;
    result = vkMapMemory(target, upload.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
    if (result != VK_SUCCESS)
        return result;
    if (times)
        finishPhase(times->stagingAllocationNs);
    for (uint32_t level = 0; level < uploadedLevels; ++level) {
        const auto &copy = copies[level];
        if (!ConvertMip(source, level, copy.imageExtent, static_cast<uint8_t *>(mapped) + copy.bufferOffset)) {
            result = VK_ERROR_INITIALIZATION_FAILED;
            break;
        }
    }
    if (result == VK_SUCCESS && !upload.coherent) {
        VkMappedMemoryRange flush{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        flush.memory = upload.memory;
        flush.size = VK_WHOLE_SIZE;
        result = vkFlushMappedMemoryRanges(target, 1, &flush);
    }
    vkUnmapMemory(target, upload.memory);
    if (result != VK_SUCCESS)
        return result;
    if (times)
        finishPhase(times->stagingWriteNs);

    Barrier(commands, fresh.image, 0, count, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(commands, upload.buffer, fresh.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           uploadedLevels, copies.data());
    if (generate)
        GenerateMips(commands, fresh.image, source.extent, count);
    else
        MakeReadable(commands, fresh.image, 0, count, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT);
    std::swap(device, fresh.device);
    std::swap(image, fresh.image);
    std::swap(memory, fresh.memory);
    std::swap(view, fresh.view);
    std::swap(sampler, fresh.sampler);
    levelCount = count;
    if (!reuseStaging) {
        std::swap(staging.device, pending.device);
        std::swap(staging.buffer, pending.buffer);
        std::swap(staging.memory, pending.memory);
        staging.capacity = pending.capacity;
        staging.allocatedBytes = pending.allocatedBytes;
        staging.coherent = pending.coherent;
    }
    staging.uploadBytes = bytes;
    return VK_SUCCESS;
}

VkDescriptorImageInfo Texture::Descriptor() const
{
    return {sampler, view, view ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED};
}

VkResult CreateTextureSampler(VkDevice device, uint32_t filterAddressing,
                              uint32_t levelCount, VkSampler *sampler)
{
    if (!device || !sampler || levelCount == 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint32_t filter = Filter(filterAddressing);
    const bool linear = (filter & 1) == 0;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.minFilter = info.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = filter >= 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = Address((filterAddressing >> 8) & 15);
    info.addressModeV = Address((filterAddressing >> 12) & 15);
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    info.maxLod = filter >= 3 ? float(levelCount - 1) : 0.0f;
    return vkCreateSampler(device, &info, nullptr, sampler);
}

} // namespace re3::vulkan
