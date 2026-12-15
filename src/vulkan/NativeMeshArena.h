#pragma once

#include <vulkan/vulkan.h>

#include <cstring>
#include <iterator>
#include <map>
#include <memory>

namespace re3::vulkan {

class NativeMeshBuffer {
public:
    NativeMeshBuffer() = default;
    NativeMeshBuffer(const NativeMeshBuffer &) = delete;
    NativeMeshBuffer &operator=(const NativeMeshBuffer &) = delete;
    ~NativeMeshBuffer()
    {
        if (data)
            vkUnmapMemory(device, memory);
        if (buffer)
            vkDestroyBuffer(device, buffer, nullptr);
        if (memory)
            vkFreeMemory(device, memory, nullptr);
    }

    bool Open(VkPhysicalDevice physical, VkDevice owner, VkDeviceSize capacity)
    {
        device = owner;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = capacity;
        info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        if (vkCreateBuffer(device, &info, nullptr, &buffer) != VK_SUCCESS)
            return false;
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, buffer, &requirements);
        VkPhysicalDeviceMemoryProperties properties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
        constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        while (type < properties.memoryTypeCount && (!(requirements.memoryTypeBits & (1u << type)) ||
               (properties.memoryTypes[type].propertyFlags & flags) != flags))
            ++type;
        if (type == properties.memoryTypeCount)
            return false;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        void *mapped = nullptr;
        if (vkAllocateMemory(device, &allocation, nullptr, &memory) != VK_SUCCESS ||
            vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS ||
            vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
            return false;
        data = static_cast<unsigned char *>(mapped);
        return true;
    }

    VkBuffer Handle() const { return buffer; }
    unsigned char *Data() const { return data; }

private:
    VkDevice device = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    unsigned char *data = nullptr;
};

class NativeMeshArena {
public:
    struct Block {
        const VkDeviceSize offset;
        Block(const Block &) = delete;
        Block &operator=(const Block &) = delete;
        ~Block() { arena.Release(offset, size); }

    private:
        friend class NativeMeshArena;
        Block(NativeMeshArena &arena, VkDeviceSize offset, VkDeviceSize size)
            : offset(offset), arena(arena), size(size) {}
        NativeMeshArena &arena;
        VkDeviceSize size;
    };

    bool Open(VkPhysicalDevice physical, VkDevice device, VkDeviceSize bytes)
    {
        if (!storage.Open(physical, device, bytes))
            return false;
        capacity = bytes;
        ranges.emplace(0, bytes);
        return true;
    }

    std::shared_ptr<const Block> Store(const void *source, VkDeviceSize size)
    {
        if (!size || size > capacity)
            return {};
        const VkDeviceSize alignedSize = (size + 3) & ~VkDeviceSize(3);
        auto range = ranges.begin();
        while (range != ranges.end() && range->second < alignedSize)
            ++range;
        if (range == ranges.end())
            return {};
        const auto offset = range->first;
        const auto remaining = range->second - alignedSize;
        ranges.erase(range);
        if (remaining)
            ranges.emplace(offset + alignedSize, remaining);
        auto block = std::shared_ptr<const Block>(new Block(*this, offset, alignedSize));
        std::memcpy(storage.Data() + offset, source, size);
        return block;
    }

    VkBuffer Handle() const { return storage.Handle(); }
    const unsigned char *Data() const { return storage.Data(); }

private:
    void Release(VkDeviceSize offset, VkDeviceSize size)
    {
        auto next = ranges.lower_bound(offset);
        if (next != ranges.end() && offset + size == next->first) {
            size += next->second;
            next = ranges.erase(next);
        }
        if (next != ranges.begin()) {
            const auto previous = std::prev(next);
            if (previous->first + previous->second == offset) {
                previous->second += size;
                return;
            }
        }
        ranges.emplace_hint(next, offset, size);
    }

    NativeMeshBuffer storage;
    VkDeviceSize capacity = 0;
    std::map<VkDeviceSize, VkDeviceSize> ranges;
};

} // namespace re3::vulkan
