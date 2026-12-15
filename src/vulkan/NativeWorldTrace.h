#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace re3::vulkan {

class NativeWorldTrace {
public:
    enum Stage { Atomic, Immediate, Geometry, Texture, Descriptor, Pipeline, Uniform, Record, StageCount };

    class Scope {
    public:
        Scope(NativeWorldTrace &trace, Stage stage) : trace(trace), stage(stage), start(trace.sample ? Now() : 0) {}
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
        ~Scope()
        {
            if (start) {
                trace.elapsed[stage] += Now() - start;
                ++trace.calls[stage];
            }
        }
    private:
        NativeWorldTrace &trace;
        Stage stage;
        uint64_t start;
    };

    void Open()
    {
        const char *path = std::getenv("VICECITYX_VK_WORLD_TRACE");
        if (path && *path)
            file = std::fopen(path, "w");
        if (file)
            std::fputs("frame,end_ns,gameplay,presented,atomic_ns,immediate_ns,geometry_ns,texture_ns,"
                       "descriptor_ns,pipeline_ns,uniform_ns,record_ns,atomics,immediate_draws,geometry_uploads,"
                       "texture_lookups,descriptor_lookups,pipeline_lookups,uniform_writes,record_calls,mesh_bytes,"
                       "packed_hits,packed_entries,packed_bytes,resident_hits\n", file);
    }

    void BeginFrame()
    {
        // Measure one out of four frames. Querying clocks for every draw
        // otherwise increases the cost being measured on the handheld.
        sample = file && (frame++ % 4 == 0);
        if (sample) {
            elapsed.fill(0);
            calls.fill(0);
            packedHits = 0;
            residentHits = 0;
        }
    }

    void PackedHit(bool resident)
    {
        if (sample) {
            ++packedHits;
            residentHits += resident;
        }
    }

    void EndFrame(bool gameplay, bool presented, uint64_t meshBytes, size_t packedEntries, size_t packedBytes)
    {
        if (!sample)
            return;
        std::fprintf(file, "%llu,%llu,%u,%u", (unsigned long long)(frame - 1), (unsigned long long)Now(),
                     unsigned(gameplay), unsigned(presented));
        for (auto value : elapsed)
            std::fprintf(file, ",%llu", (unsigned long long)value);
        for (auto count : calls)
            std::fprintf(file, ",%u", count);
        std::fprintf(file, ",%llu,%u,%zu,%zu,%u\n", (unsigned long long)meshBytes, packedHits, packedEntries, packedBytes,
                     residentHits);
    }

    ~NativeWorldTrace()
    {
        if (file)
            std::fclose(file);
    }

private:
    static uint64_t Now()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    FILE *file = nullptr;
    uint64_t frame = 0;
    bool sample = false;
    unsigned packedHits = 0;
    unsigned residentHits = 0;
    std::array<uint64_t, StageCount> elapsed{};
    std::array<unsigned, StageCount> calls{};
};

} // namespace re3::vulkan
