#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

namespace re3::vulkan {

// One driver cache for every renderer, kept on disk between sessions so that
// shaders compiled once don't stall later launches or scenes.
class SharedPipelineCache {
public:
    static SharedPipelineCache &Get()
    {
        static SharedPipelineCache instance;
        return instance;
    }

    VkPipelineCache Handle(VkDevice owner, VkPhysicalDevice physical)
    {
        if (cache || !owner)
            return cache;
        device = owner;
        const char *setting = std::getenv("VICECITYX_VK_PIPELINE_CACHE");
        const char *seed = std::getenv("VICECITYX_VK_PIPELINE_SEED");
        path = setting ? setting : "";
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        auto data = Load(path.c_str(), properties);
        const char *source = "local";
        savedBytes = 0;
        savedHash = 0;
        if (!data.empty() && Create(data)) {
            savedBytes = data.size();
            savedHash = Hash(data.data(), data.size());
        } else {
            data = Load(seed, properties);
            source = "seed";
            if (data.empty() || !Create(data)) {
                data.clear();
                source = "cold";
                Create(data);
            }
        }
        if (!path.empty() || (seed && *seed))
            std::fprintf(stderr, "Native Vulkan: pipeline cache loaded %zu bytes source=%s\n", data.size(), source);
        return cache;
    }

    // Safe while other threads create pipelines: both calls synchronize inside
    // the driver. Only the caller's own saves must not overlap.
    bool Save()
    {
        size_t size = 0;
        if (!cache || path.empty() || vkGetPipelineCacheData(device, cache, &size, nullptr) != VK_SUCCESS || !size ||
            size > Limit)
            return false;
        std::vector<unsigned char> data(size);
        if (vkGetPipelineCacheData(device, cache, &size, data.data()) != VK_SUCCESS)
            return false;
        const Header header{Magic, size, Hash(data.data(), size)};
        if (size == savedBytes && header.hash == savedHash)
            return false;
        std::string staging = path + ".XXXXXX";
        const int fd = mkstemp(staging.data());
        if (fd < 0)
            return false;
        auto *file = fdopen(fd, "wb");
        if (!file) {
            close(fd);
            std::remove(staging.c_str());
            return false;
        }
        bool ok = std::fwrite(&header, sizeof(header), 1, file) == 1 && std::fwrite(data.data(), 1, size, file) == size;
        ok = std::fflush(file) == 0 && fsync(fd) == 0 && ok;
        ok = std::fclose(file) == 0 && ok;
        if (ok && std::rename(staging.c_str(), path.c_str()) == 0) {
            savedBytes = size;
            savedHash = header.hash;
            return true;
        }
        std::remove(staging.c_str());
        return false;
    }

    void Close()
    {
        if (cache)
            vkDestroyPipelineCache(device, cache, nullptr);
        cache = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
    }

private:
    struct Header {
        uint64_t magic, size, hash;
    };
    static constexpr uint64_t Magic = 0x3143504b56584356ull;
    static constexpr uint64_t Limit = 32 * 1024 * 1024;

    static uint64_t Hash(const unsigned char *data, size_t size)
    {
        uint64_t hash = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < size; ++i)
            hash = (hash ^ data[i]) * 0x100000001b3ull;
        return hash;
    }

    bool Create(const std::vector<unsigned char> &data)
    {
        VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        info.initialDataSize = data.size();
        info.pInitialData = data.empty() ? nullptr : data.data();
        VkPipelineCache created = VK_NULL_HANDLE;
        if (vkCreatePipelineCache(device, &info, nullptr, &created) != VK_SUCCESS)
            return false;
        cache = created;
        return true;
    }

    static std::vector<unsigned char> Load(const char *filePath,
                                          const VkPhysicalDeviceProperties &properties)
    {
        std::vector<unsigned char> data;
        auto *file = filePath && *filePath ? std::fopen(filePath, "rb") : nullptr;
        if (!file)
            return data;
        Header header{};
        constexpr size_t minimumBytes = sizeof(VkPipelineCacheHeaderVersionOne);
        if (std::fread(&header, sizeof(header), 1, file) == 1 && header.magic == Magic &&
            header.size >= minimumBytes && header.size <= Limit) {
            data.resize(header.size);
            VkPipelineCacheHeaderVersionOne driver{};
            if (std::fread(data.data(), 1, data.size(), file) != data.size() ||
                std::fgetc(file) != EOF || std::ferror(file)) {
                data.clear();
            } else {
                std::memcpy(&driver, data.data(), sizeof(driver));
                if (driver.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
                    driver.headerSize < minimumBytes || driver.headerSize > data.size() ||
                    driver.vendorID != properties.vendorID || driver.deviceID != properties.deviceID ||
                    std::memcmp(driver.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE) != 0 ||
                    Hash(data.data(), data.size()) != header.hash)
                    data.clear();
            }
        }
        std::fclose(file);
        return data;
    }

    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    std::string path;
    size_t savedBytes = 0;
    uint64_t savedHash = 0;
};

} // namespace re3::vulkan
