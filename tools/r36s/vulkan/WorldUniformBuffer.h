#pragma once

#include <vulkan/vulkan.h>

#include <cstring>
#include <limits>
#include <type_traits>

namespace re3::vulkan {

// Use one arena per frame in flight. The caller waits for that frame's fence
// before resetting its offsets or destroying the arena.
class WorldUniformBuffer {
public:
    WorldUniformBuffer() = default;
    WorldUniformBuffer(const WorldUniformBuffer &) = delete;
    WorldUniformBuffer &operator=(const WorldUniformBuffer &) = delete;
    ~WorldUniformBuffer() { Close(); }

    VkResult Open(VkPhysicalDevice physical, VkDevice newDevice, uint32_t capacity, VkDeviceSize maxUniformSize)
    {
        if (device || !physical || !newDevice || !capacity || !maxUniformSize)
            return VK_ERROR_INITIALIZATION_FAILED;
        VkPhysicalDeviceProperties gpu{};
        vkGetPhysicalDeviceProperties(physical, &gpu);
        if (maxUniformSize > gpu.limits.maxUniformBufferRange)
            return VK_ERROR_INITIALIZATION_FAILED;
        const VkDeviceSize alignment = gpu.limits.minUniformBufferOffsetAlignment;
        const VkDeviceSize stride = ((maxUniformSize + alignment - 1) / alignment) * alignment;
        if (stride > std::numeric_limits<uint32_t>::max() / capacity)
            return VK_ERROR_INITIALIZATION_FAILED;

        device = newDevice;
        bufferSize = stride * capacity;
        step = stride;
        range = maxUniformSize;
        const VkResult result = Allocate(physical);
        if (result != VK_SUCCESS)
            Close();
        return result;
    }

    template <typename Uniforms>
    bool Append(const Uniforms &uniforms, uint32_t &dynamicOffset)
    {
        static_assert(std::is_trivially_copyable<Uniforms>::value, "uniforms must be a plain std140 record");
        auto *destination = Reserve(sizeof(uniforms), dynamicOffset);
        if (!destination)
            return false;
        std::memcpy(destination, &uniforms, sizeof(uniforms));
        return true;
    }

    // The shader record appends fields to its common std140 prefix. Write
    // that prefix directly without copying it into another CPU-side record.
    template <typename Prefix, typename Record>
    bool AppendWithPrefix(const Prefix &prefix, const Record &record, uint32_t &dynamicOffset)
    {
        static_assert(std::is_trivially_copyable<Prefix>::value && std::is_trivially_copyable<Record>::value,
                      "uniforms must be plain std140 records");
        static_assert(sizeof(Record) > sizeof(Prefix), "record must append fields to the prefix");
        auto *destination = Reserve(sizeof(record), dynamicOffset);
        if (!destination)
            return false;
        std::memcpy(destination, &prefix, sizeof(prefix));
        std::memcpy(destination + sizeof(prefix), reinterpret_cast<const char *>(&record) + sizeof(prefix),
                    sizeof(record) - sizeof(prefix));
        return true;
    }

    VkDescriptorBufferInfo Descriptor() const { return {buffer, 0, range}; }
    void Reset() { next = 0; }

private:
    char *Reserve(VkDeviceSize bytes, uint32_t &dynamicOffset)
    {
        if (!mapped || bytes > range || next + step > bufferSize)
            return nullptr;
        dynamicOffset = uint32_t(next);
        auto *destination = static_cast<char *>(mapped) + next;
        next += step;
        return destination;
    }

    VkResult Allocate(VkPhysicalDevice physical)
    {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = bufferSize;
        info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        VkResult result = vkCreateBuffer(device, &info, nullptr, &buffer);
        if (result != VK_SUCCESS)
            return result;
        VkPhysicalDeviceMemoryProperties properties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
        VkMemoryRequirements required{};
        vkGetBufferMemoryRequirements(device, buffer, &required);
        constexpr auto hostMemory = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        while (type < properties.memoryTypeCount &&
               (!(required.memoryTypeBits & (1u << type)) ||
                (properties.memoryTypes[type].propertyFlags & hostMemory) != hostMemory))
            ++type;
        if (type == properties.memoryTypeCount)
            return VK_ERROR_FEATURE_NOT_PRESENT;
        VkMemoryAllocateInfo memoryInfo{};
        memoryInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        memoryInfo.allocationSize = required.size;
        memoryInfo.memoryTypeIndex = type;
        result = vkAllocateMemory(device, &memoryInfo, nullptr, &memory);
        if (result != VK_SUCCESS)
            return result;
        result = vkBindBufferMemory(device, buffer, memory, 0);
        if (result != VK_SUCCESS)
            return result;
        return vkMapMemory(device, memory, 0, required.size, 0, &mapped);
    }

    void Close()
    {
        if (mapped)
            vkUnmapMemory(device, memory);
        if (buffer)
            vkDestroyBuffer(device, buffer, nullptr);
        if (memory)
            vkFreeMemory(device, memory, nullptr);
        mapped = nullptr;
        buffer = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
        next = range = step = bufferSize = 0;
    }

    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    VkDeviceSize bufferSize = 0, step = 0, range = 0, next = 0;
};

} // namespace re3::vulkan
