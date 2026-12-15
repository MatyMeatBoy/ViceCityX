#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace re3::vulkan {

enum class TexturePixels { Rgba8, Bgra8, Rgb8, Pal8 };

struct TextureMip {
    const uint8_t *pixels;
    size_t bytes;
    size_t rowPitch;   // 0 means tightly packed
};

struct TextureSource {
    VkExtent2D extent{};
    std::vector<TextureMip> levels;
    TexturePixels pixels = TexturePixels::Rgba8;
    const uint8_t *paletteRgba = nullptr;
    uint32_t paletteEntries = 0;
    uint32_t filterAddressing = 0x1102;
    bool bottomUp = false;
    bool generateMipmaps = false;
    bool createSampler = true;   // Leave false when the caller supplies a shared sampler.
};

VkResult CreateTextureSampler(VkDevice device, uint32_t filterAddressing,
                              uint32_t levelCount, VkSampler *sampler);

class TextureUploadDevice {
public:
    explicit TextureUploadDevice(VkPhysicalDevice physical);

private:
    friend class Texture;
    VkPhysicalDeviceMemoryProperties memory{};
    uint32_t maxImageDimension2D = 0;
    VkFormatFeatureFlags features = 0;
};

struct TextureUploadTimes {
    uint64_t imageSetupNs = 0;
    uint64_t stagingAllocationNs = 0;
    uint64_t stagingWriteNs = 0;
};

// Owns the upload buffer. Destroy it only after the command buffer submission retires.
class TextureStaging {
public:
    TextureStaging() = default;
    ~TextureStaging();
    TextureStaging(const TextureStaging &) = delete;
    TextureStaging &operator=(const TextureStaging &) = delete;
    void Reset();
    VkDeviceSize UploadBytes() const { return uploadBytes; }
    VkDeviceSize AllocatedBytes() const { return allocatedBytes; }
    VkDeviceSize Capacity() const { return capacity; }

private:
    friend class Texture;
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize uploadBytes = 0;
    VkDeviceSize allocatedBytes = 0;
    VkDeviceSize capacity = 0;
    bool coherent = false;
};

class Texture {
public:
    Texture() = default;
    ~Texture();
    Texture(const Texture &) = delete;
    Texture &operator=(const Texture &) = delete;

    // Records on a graphics command buffer, outside rendering. Inputs can be freed on return.
    // Use a fresh texture and staging object, and submit on the graphics queue that samples it.
    VkResult Upload(VkPhysicalDevice physical, VkDevice device, VkCommandBuffer commands,
                    const TextureSource &source, TextureStaging &staging,
                    TextureUploadTimes *times = nullptr);
    // A reusable staging buffer must have retired on the graphics queue.
    VkResult Upload(const TextureUploadDevice &physical, VkDevice device, VkCommandBuffer commands,
                    const TextureSource &source, TextureStaging &staging,
                    TextureUploadTimes *times = nullptr);
    VkDescriptorImageInfo Descriptor() const;
    uint32_t LevelCount() const { return levelCount; }
    // Previously recorded uses must have retired before reset.
    void Reset();

private:
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    uint32_t levelCount = 0;
};

} // namespace re3::vulkan
