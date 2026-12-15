#pragma once

#include <array>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace re3::vulkan {

using NativePipelineRecord = std::array<unsigned, 11>;
inline constexpr size_t NativePipelineRecordLimit = 256;
inline constexpr const char *NativePipelineProfileVersion = "vicecityx-vulkan-world-pipelines-1";

inline std::vector<NativePipelineRecord> LoadNativePipelineProfile(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    char signature[64]{};
    if (!file.getline(signature, sizeof(signature)) || std::string(signature) != NativePipelineProfileVersion)
        return {};
    std::vector<NativePipelineRecord> profile;
    char line[128]{};
    while (profile.size() < NativePipelineRecordLimit && file.getline(line, sizeof(line))) {
        NativePipelineRecord entry{};
        std::istringstream record(line);
        for (auto &field : entry)
            record >> field;
        if (record && (record >> std::ws).eof())
            profile.push_back(entry);
    }
    return profile;
}

inline bool SaveNativePipelineProfile(const std::string &path, const std::vector<NativePipelineRecord> &profile)
{
    std::string staging = path + ".XXXXXX";
    const int fd = mkstemp(staging.data());
    if (fd < 0)
        return false;
    auto *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        std::remove(staging.c_str());
        return false;
    }
    bool ok = std::fprintf(file, "%s\n", NativePipelineProfileVersion) > 0;
    for (size_t index = 0; ok && index < profile.size() && index < NativePipelineRecordLimit; ++index) {
        const auto &entry = profile[index];
        ok = std::fprintf(file, "%u %u %u %u %u %u %u %u %u %u %u\n", entry[0], entry[1], entry[2],
                          entry[3], entry[4], entry[5], entry[6], entry[7], entry[8], entry[9], entry[10]) > 0;
    }
    ok = std::fclose(file) == 0 && ok;
    if (ok && std::rename(staging.c_str(), path.c_str()) == 0)
        return true;
    std::remove(staging.c_str());
    return false;
}

} // namespace re3::vulkan
