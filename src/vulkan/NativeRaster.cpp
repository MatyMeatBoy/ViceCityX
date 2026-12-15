#include "NativeRaster.h"

#ifdef RE3_NATIVE_VULKAN
#include <rw.h>

#include "CameraRaster.h"
#include "Texture.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>
#include <time.h>

namespace re3::vulkan {
namespace {
using rw::Raster;

struct Mip
{
    int width;
    int height;
    std::vector<uint8_t> pixels;
    bool written = false;
};

struct RasterData
{
    std::vector<Mip> mips;
    std::unique_ptr<Texture> gpu;
    std::unique_ptr<CameraRaster> camera;
    int locked = -1;
    bool dirty = false;
    bool alpha = false;
    bool gpuAlpha = false;
};

std::unordered_map<Raster *, RasterData> rasters;
// Dirty rasters with initialized base levels are eligible for upload when unlocked.
size_t dirtyRasterCount = 0;
struct FrameRasters
{
    std::vector<std::unique_ptr<TextureStaging>> staging;
    std::vector<std::unique_ptr<TextureStaging>> reusableStaging;
    VkDeviceSize reusableStagingBytes = 0;
    std::vector<std::unique_ptr<Texture>> retired;
    std::vector<std::unique_ptr<CameraRaster>> retiredCameras;
    uint64_t stagingBytes = 0;
};

std::vector<FrameRasters> rasterFrames;
unsigned currentRasterFrame = 0;
std::map<std::pair<uint32_t, uint32_t>, VkSampler> samplers;
VkDevice samplerDevice = VK_NULL_HANDLE;
rw::bool32 palettedD3D8Rasters = 1;
bool installed = false;

uint64_t RasterTimeNs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000 + uint64_t(ts.tv_nsec);
}

struct RasterCounters
{
    uint64_t fromImageNs = 0;
    uint64_t imagesWritten = 0;
    uint64_t uploadNs = 0;
    uint64_t imageSetupNs = 0;
    uint64_t stagingAllocationNs = 0;
    uint64_t stagingWriteNs = 0;
    uint64_t texturesUploaded = 0;
    uint64_t textureLevels = 0;
    uint64_t bytesUploaded = 0;
    uint64_t stagingPeakBytes = 0;
    uint64_t retireNs = 0;
    uint64_t stagingRetiredBytes = 0;
    uint64_t stagingRetiredCount = 0;
    uint64_t rastersRetired = 0;
    uint64_t cameraPrepareNs = 0;
    uint64_t cameraAllocations = 0;
    uint64_t cameraCopyNs = 0;
    uint64_t cameraCopies = 0;
    uint64_t cameraCopyPixels = 0;
    uint64_t uploadErrors = 0;
};

struct RasterSample
{
    RasterCounters counters;
    uint64_t endNs;
    bool gameplay;
    bool presented;
};

struct RasterTrace
{
    static constexpr size_t Capacity = 18000;
    const char *path = nullptr;
    RasterCounters pending;
    std::vector<RasterSample> samples;
    size_t dropped = 0;
    bool gameplay = false;
    uint64_t stagingInFlightBytes = 0;

    void Open()
    {
        path = std::getenv("VICECITYX_VK_RASTER_TRACE");
        if (path && !*path)
            path = nullptr;
        if (path)
            samples.reserve(Capacity);
    }

    bool HasPending() const
    {
        return pending.fromImageNs || pending.uploadNs || pending.cameraPrepareNs || pending.cameraCopyNs;
    }

    void Frame(bool presented)
    {
        if (samples.size() == Capacity)
            ++dropped;
        else
            samples.push_back({pending, RasterTimeNs(), gameplay, presented});
        pending = {};
    }

    void Close()
    {
        if (!path)
            return;
        if (HasPending())
            Frame(false);
        FILE *file = std::fopen(path, "wx");
        if (!file) {
            std::perror("VICECITYX_VK_RASTER_TRACE");
        } else {
            std::fputs("# re3 Vulkan raster trace v1\n"
                       "sample,end_ns,phase,presented,from_image_ns,images_written,upload_ns,image_setup_ns,"
                       "staging_allocation_ns,staging_write_ns,textures_uploaded,"
                       "texture_levels,bytes_uploaded,staging_peak_bytes,retire_ns,staging_retired_bytes,"
                       "staging_retired_count,rasters_retired,camera_prepare_ns,"
                       "camera_allocations,camera_copy_ns,camera_copies,camera_copy_pixels,upload_errors\n", file);
            for (size_t i = 0; i < samples.size(); ++i) {
                const auto &s = samples[i];
                const auto &c = s.counters;
                std::fprintf(file, "%zu,%" PRIu64 ",%s,%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                             ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                             ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                             ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                             i, s.endNs, s.gameplay ? "play" : "startup", s.presented,
                             c.fromImageNs, c.imagesWritten, c.uploadNs, c.imageSetupNs, c.stagingAllocationNs,
                             c.stagingWriteNs, c.texturesUploaded, c.textureLevels,
                             c.bytesUploaded, c.stagingPeakBytes, c.retireNs, c.stagingRetiredBytes,
                             c.stagingRetiredCount, c.rastersRetired, c.cameraPrepareNs, c.cameraAllocations,
                             c.cameraCopyNs, c.cameraCopies, c.cameraCopyPixels, c.uploadErrors);
            }
            std::fprintf(file, "# samples=%zu dropped=%zu\n", samples.size(), dropped);
            if (std::ferror(file))
                std::fputs("VICECITYX_VK_RASTER_TRACE: write failed\n", stderr);
            if (std::fclose(file) != 0)
                std::perror("VICECITYX_VK_RASTER_TRACE");
        }
        path = nullptr;
        samples.clear();
        pending = {};
        dropped = 0;
        gameplay = false;
        stagingInFlightBytes = 0;
    }
};

RasterTrace trace;

class RasterTimer
{
public:
    explicit RasterTimer(uint64_t &total) : target(trace.path ? &total : nullptr)
    {
        if (target)
            start = RasterTimeNs();
    }

    ~RasterTimer()
    {
        if (target)
            *target += RasterTimeNs() - start;
    }

private:
    uint64_t *target;
    uint64_t start = 0;
};

void *DestroyRaster(void *object, rw::int32, rw::int32)
{
    const auto found = rasters.find(static_cast<Raster *>(object));
    if (found != rasters.end()) {
        if (found->second.dirty)
            --dirtyRasterCount;
        // The last graphics submission (or the one being recorded) covers
        // every earlier use on this queue.
        if (found->second.gpu)
            rasterFrames[currentRasterFrame].retired.push_back(std::move(found->second.gpu));
        if (found->second.camera)
            rasterFrames[currentRasterFrame].retiredCameras.push_back(std::move(found->second.camera));
        rasters.erase(found);
    }
    return object;
}

Raster *CreateRaster(Raster *raster)
{
    if (raster->width == 0 || raster->height == 0) {
        raster->flags |= Raster::DONTALLOCATE;
        return raster;
    }
    if (raster->type == Raster::CAMERA || raster->type == Raster::ZBUFFER ||
        raster->type == Raster::CAMERATEXTURE ||
        (raster->flags & Raster::DONTALLOCATE))
        return raster;

    if (raster->type != Raster::TEXTURE && raster->type != Raster::NORMAL) {
        raster->destroy();
        return nullptr;
    }
    if (raster->width <= 0 || raster->width > std::numeric_limits<int>::max() / 4 ||
        raster->height <= 0 ||
        size_t(raster->height) > std::numeric_limits<size_t>::max() / (size_t(raster->width) * 4)) {
        raster->destroy();
        return nullptr;
    }

    // Match the GLES raster representation exposed to callers that lock textures.
    const int format = raster->format & 0xF00;
    auto &data = rasters[raster];
    data.alpha = format == Raster::DEFAULT || Raster::formatHasAlpha(format);
    raster->depth = 32;
    raster->stride = raster->width * 4;
    raster->format = (raster->format & (Raster::AUTOMIPMAP | Raster::MIPMAP)) |
                     (data.alpha ? Raster::C8888 : Raster::C888);

    const int count = (raster->format & Raster::MIPMAP) ?
        Raster::calculateNumLevels(raster->width, raster->height) : 1;
    for (int level = 0; level < count; ++level)
        data.mips.push_back({std::max(1, raster->width >> level), std::max(1, raster->height >> level), {}});
    return raster;
}

rw::uint8 *LockRaster(Raster *raster, rw::int32 level, rw::int32 mode)
{
    auto found = rasters.find(raster);
    if (found == rasters.end() || level < 0 || size_t(level) >= found->second.mips.size() ||
        found->second.locked >= 0 || !(mode & (Raster::LOCKREAD | Raster::LOCKWRITE)))
        return nullptr;

    auto &data = found->second;
    auto &mip = data.mips[level];
    if (mip.pixels.empty()) {
        mip.pixels.resize(size_t(mip.width) * mip.height * 4);
        for (size_t alpha = 3; alpha < mip.pixels.size(); alpha += 4)
            mip.pixels[alpha] = 255;
    }
    data.locked = level;
    raster->originalWidth = raster->width;
    raster->originalHeight = raster->height;
    raster->originalStride = raster->stride;
    raster->originalPixels = raster->pixels;
    raster->width = mip.width;
    raster->height = mip.height;
    raster->stride = mip.width * 4;
    raster->pixels = mip.pixels.data();
    if (mode & Raster::LOCKREAD)
        raster->privateFlags |= Raster::PRIVATELOCK_READ;
    if (mode & Raster::LOCKWRITE)
        raster->privateFlags |= Raster::PRIVATELOCK_WRITE;
    return raster->pixels;
}

void UnlockRaster(Raster *raster, rw::int32 level)
{
    auto found = rasters.find(raster);
    if (found == rasters.end() || level < 0 || found->second.locked != level)
        return;

    auto &data = found->second;
    if (raster->privateFlags & Raster::PRIVATELOCK_WRITE) {
        auto &mip = data.mips[level];
        mip.written = true;
        if (!data.dirty && data.mips.front().written) {
            data.dirty = true;
            ++dirtyRasterCount;
        }
        if (level == 0) {
            data.alpha = false;
            for (size_t alpha = 3; alpha < mip.pixels.size() && !data.alpha; alpha += 4)
                data.alpha = mip.pixels[alpha] != 255;
        }
    }
    data.locked = -1;
    raster->width = raster->originalWidth;
    raster->height = raster->originalHeight;
    raster->stride = raster->originalStride;
    raster->pixels = raster->originalPixels;
    raster->privateFlags &= ~(Raster::PRIVATELOCK_READ | Raster::PRIVATELOCK_WRITE);
}

rw::int32 RasterLevels(Raster *raster)
{
    const auto found = rasters.find(raster);
    return found == rasters.end() ? 1 : static_cast<rw::int32>(found->second.mips.size());
}

bool SupportedImage(const rw::Image *image)
{
    if (!image || !image->pixels || image->width <= 0 || image->height <= 0 ||
        image->bpp <= 0 || image->stride < 0 || image->width > image->stride / image->bpp)
        return false;
    switch (image->depth) {
    case 4:
    case 8: return image->bpp == 1 && image->palette;
    case 16: return image->bpp == 2;
    case 24: return image->bpp == 3;
    case 32: return image->bpp == 4;
    default: return false;
    }
}

rw::bool32 FindRasterFormat(rw::Image *image, rw::int32 type, rw::int32 *width,
                           rw::int32 *height, rw::int32 *depth, rw::int32 *format)
{
    if (!SupportedImage(image) ||
        (type != Raster::TEXTURE && type != Raster::NORMAL))
        return 0;
    *width = image->width;
    *height = image->height;
    *depth = 32;
    *format = type | (image->hasAlpha() ? Raster::C8888 : Raster::C888);
    return 1;
}

rw::bool32 FromImage(Raster *raster, rw::Image *image)
{
    RasterTimer measure(trace.pending.fromImageNs);
    if (!SupportedImage(image) || image->width != raster->width || image->height != raster->height)
        return 0;
    const bool acquire = raster->pixels == nullptr;
    if (acquire && !LockRaster(raster, 0, Raster::LOCKWRITE | Raster::LOCKNOFETCH))
        return 0;
    if (!(raster->privateFlags & Raster::PRIVATELOCK_WRITE))
        return 0;

    for (int y = 0; y < image->height; ++y) {
        // These shaders keep librw GLSL's 1-v lookup. Match GL's lock row order.
        uint8_t *input = image->pixels + size_t(image->height - 1 - y) * image->stride;
        uint8_t *output = raster->pixels + size_t(y) * raster->stride;
        if (image->depth == 32) {
            // D3D8 palette loading and DXT decoding already produce RGBA rows.
            std::memcpy(output, input, size_t(image->width) * 4);
            continue;
        }
        for (int x = 0; x < image->width; ++x, input += image->bpp, output += 4) {
            switch (image->depth) {
            case 4:
            case 8:
                std::memcpy(output, image->palette + (*input % (1 << image->depth)) * 4, 4);
                break;
            case 16: rw::conv_RGBA8888_from_ARGB1555(output, input); break;
            case 24: rw::conv_RGBA8888_from_RGB888(output, input); break;
            }
        }
    }
    if (acquire)
        UnlockRaster(raster, 0);
    if (trace.path)
        ++trace.pending.imagesWritten;
    return 1;
}

rw::Image *ToImage(Raster *raster)
{
    const bool acquire = raster->pixels == nullptr;
    if (acquire && !LockRaster(raster, 0, Raster::LOCKREAD))
        return nullptr;
    auto *image = rw::Image::create(raster->width, raster->height, 32);
    image->allocate();
    for (int y = 0; y < image->height; ++y)
        std::memcpy(image->pixels + size_t(image->height - 1 - y) * image->stride,
                    raster->pixels + size_t(y) * raster->stride, size_t(image->width) * 4);
    if (acquire)
        UnlockRaster(raster, 0);
    return image;
}

VkResult FindCameraRaster(Raster *raster, VkPhysicalDevice physical, VkDevice device,
                          VkFormat format, CameraRaster *&camera)
{
    if (raster && raster->parent != raster)
        raster = raster->parent;
    if (rasterFrames.empty() || !raster || raster->width <= 0 || raster->height <= 0 ||
        (raster->type != Raster::CAMERATEXTURE && raster->type != Raster::ZBUFFER))
        return VK_ERROR_INITIALIZATION_FAILED;

    auto &data = rasters[raster];
    if (!data.camera) {
        VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
        if (raster->type == Raster::ZBUFFER) {
            aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
            if (format == VK_FORMAT_D16_UNORM_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT ||
                format == VK_FORMAT_D32_SFLOAT_S8_UINT)
                aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        auto opened = std::make_unique<CameraRaster>();
        const VkExtent2D extent{uint32_t(raster->width), uint32_t(raster->height)};
        const VkResult result = opened->Open(physical, device, extent, format, aspects);
        if (result != VK_SUCCESS)
            return result;
        data.camera = std::move(opened);
        if (trace.path)
            ++trace.pending.cameraAllocations;
    }
    camera = data.camera.get();
    return camera->Format() == format ? VK_SUCCESS : VK_ERROR_FORMAT_NOT_SUPPORTED;
}

} // namespace

void RegisterNativeRasterPlugin()
{
    trace.Open();
    constexpr rw::uint32 NativeRasterPlugin = 0x52333656;
    Raster::registerPlugin(0, NativeRasterPlugin, nullptr, DestroyRaster, nullptr);
}

void InstallNativeRasterDriver()
{
    if (!installed) {
        // Ask the D3D8 reader to expand TXD palettes, including XRGB's unused alpha byte.
        palettedD3D8Rasters = rw::d3d::isP8supported;
        rw::d3d::isP8supported = 0;
        installed = true;
    }
    auto &driver = *rw::engine->driver[rw::PLATFORM_GL3];
    driver.rasterCreate = CreateRaster;
    driver.rasterLock = LockRaster;
    driver.rasterUnlock = UnlockRaster;
    driver.rasterLockPalette = [](Raster *, rw::int32) -> rw::uint8 * { return nullptr; };
    driver.rasterUnlockPalette = [](Raster *) {};
    driver.rasterNumLevels = RasterLevels;
    driver.imageFindRasterFormat = FindRasterFormat;
    driver.rasterFromImage = FromImage;
    driver.rasterToImage = ToImage;
}

VkResult UploadNativeRasters(VkPhysicalDevice physical, VkDevice device, VkCommandBuffer commands,
                             unsigned frameSlot, unsigned frameSlotCount)
{
    if (frameSlot >= frameSlotCount || (!rasterFrames.empty() && rasterFrames.size() != frameSlotCount))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (rasterFrames.empty())
        rasterFrames.resize(frameSlotCount);

    currentRasterFrame = frameSlot;
    auto &frame = rasterFrames[frameSlot];
    {
        RasterTimer measure(trace.pending.retireNs);
        if (trace.path) {
            trace.pending.stagingRetiredBytes += frame.stagingBytes;
            trace.pending.stagingRetiredCount += frame.staging.size();
            trace.pending.rastersRetired += frame.retired.size() + frame.retiredCameras.size();
            trace.stagingInFlightBytes -= frame.stagingBytes;
        }
        // Panel::BeginFrame has waited for the fence associated with this slot.
        constexpr VkDeviceSize cacheLimit = 2 * 1024 * 1024;
        constexpr size_t cacheBufferLimit = 16;
        // Keep the sizes from the latest upload batch instead of retaining stale sizes.
        if (!frame.staging.empty()) {
            frame.reusableStaging.clear();
            frame.reusableStagingBytes = 0;
        }
        for (auto &upload : frame.staging) {
            if (frame.reusableStaging.size() < cacheBufferLimit &&
                upload->AllocatedBytes() <= cacheLimit - frame.reusableStagingBytes) {
                frame.reusableStagingBytes += upload->AllocatedBytes();
                frame.reusableStaging.push_back(std::move(upload));
            }
        }
        frame.stagingBytes = 0;
        frame.staging.clear();
        frame.retired.clear();
        frame.retiredCameras.clear();
    }
    RasterTimer measure(trace.pending.uploadNs);
    samplerDevice = device;
    if (!dirtyRasterCount)
        return VK_SUCCESS;
    const TextureUploadDevice uploadDevice(physical);
    for (auto &entry : rasters) {
        auto &data = entry.second;
        if (!data.dirty || data.locked >= 0)
            continue;

        TextureSource source;
        source.createSampler = false;
        source.extent = {uint32_t(data.mips[0].width), uint32_t(data.mips[0].height)};
        VkDeviceSize bytes = 0;
        for (const auto &mip : data.mips) {
            if (!mip.written)
                break;
            source.levels.push_back({mip.pixels.data(), mip.pixels.size(), size_t(mip.width) * 4});
            bytes += mip.pixels.size();
        }
        source.generateMipmaps = source.levels.size() == 1 && data.mips.size() > 1 &&
                                 (entry.first->format & Raster::AUTOMIPMAP);
        auto texture = std::make_unique<Texture>();
        auto best = frame.reusableStaging.end();
        for (auto it = frame.reusableStaging.begin(); it != frame.reusableStaging.end(); ++it) {
            if ((*it)->Capacity() >= bytes && (*it)->Capacity() - bytes <= bytes &&
                (best == frame.reusableStaging.end() || (*it)->Capacity() < (*best)->Capacity()))
                best = it;
        }
        std::unique_ptr<TextureStaging> upload;
        if (best == frame.reusableStaging.end()) {
            upload = std::make_unique<TextureStaging>();
        } else {
            upload = std::move(*best);
            frame.reusableStagingBytes -= upload->AllocatedBytes();
            frame.reusableStaging.erase(best);
        }
        TextureUploadTimes times;
        const VkResult result = texture->Upload(uploadDevice, device, commands, source, *upload,
                                                trace.path ? &times : nullptr);
        if (result != VK_SUCCESS) {
            if (trace.path)
                ++trace.pending.uploadErrors;
            return result;
        }
        if (trace.path) {
            trace.pending.imageSetupNs += times.imageSetupNs;
            trace.pending.stagingAllocationNs += times.stagingAllocationNs;
            trace.pending.stagingWriteNs += times.stagingWriteNs;
            ++trace.pending.texturesUploaded;
            trace.pending.textureLevels += texture->LevelCount();
            trace.pending.bytesUploaded += upload->UploadBytes();
            frame.stagingBytes += upload->AllocatedBytes();
            trace.stagingInFlightBytes += upload->AllocatedBytes();
            trace.pending.stagingPeakBytes = std::max(trace.pending.stagingPeakBytes, trace.stagingInFlightBytes);
        }
        if (data.gpu)
            frame.retired.push_back(std::move(data.gpu));
        data.gpu = std::move(texture);
        data.gpuAlpha = data.alpha;
        data.dirty = false;
        frame.staging.push_back(std::move(upload));
        if (--dirtyRasterCount == 0)
            break;
    }
    return VK_SUCCESS;
}

void RecordNativeRasterFrame(bool gameplay, bool presented)
{
    if (trace.path) {
        trace.gameplay = gameplay;
        trace.Frame(presented);
    }
}

void SetNativeRasterTraceGameplay(bool gameplay)
{
    if (trace.path && gameplay != trace.gameplay) {
        if (trace.HasPending())
            trace.Frame(false);
        trace.gameplay = gameplay;
    }
}

bool ResolveNativeRaster(rw::Texture *texture, VkDescriptorImageInfo &descriptor, bool &hasAlpha)
{
    return texture && ResolveNativeRaster(texture->raster, texture->filterAddressing, descriptor, hasAlpha);
}

bool ResolveNativeRaster(rw::Raster *raster, uint32_t filterAddressing,
                         VkDescriptorImageInfo &descriptor, bool &hasAlpha)
{
    if (raster && raster->parent != raster)
        raster = raster->parent;
    const auto found = rasters.find(raster);
    if (found == rasters.end())
        return false;
    auto &data = found->second;
    uint32_t levels = 1;
    if (data.gpu) {
        descriptor = data.gpu->Descriptor();
        hasAlpha = data.gpuAlpha;
        levels = data.gpu->LevelCount();
    } else if (data.camera && data.camera->Layout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        descriptor = {VK_NULL_HANDLE, data.camera->View(), data.camera->Layout()};
        hasAlpha = false;
    } else {
        return false;
    }
    const auto key = std::make_pair(filterAddressing & 0xffff, levels);
    auto sample = samplers.find(key);
    if (sample == samplers.end()) {
        VkSampler sampler;
        if (CreateTextureSampler(samplerDevice, key.first, key.second, &sampler) != VK_SUCCESS)
            return false;
        sample = samplers.emplace(key, sampler).first;
    }
    descriptor.sampler = sample->second;
    return true;
}

VkResult PrepareNativeCameraRaster(rw::Raster *raster, VkPhysicalDevice physical, VkDevice device,
                                   VkCommandBuffer commands, VkFormat format, VkImageView &view)
{
    RasterTimer measure(trace.pending.cameraPrepareNs);
    CameraRaster *camera = nullptr;
    const VkResult result = FindCameraRaster(raster, physical, device, format, camera);
    if (result != VK_SUCCESS)
        return result;
    if (!camera->PrepareAttachment(commands))
        return VK_ERROR_INITIALIZATION_FAILED;
    view = camera->View();
    return VK_SUCCESS;
}

bool FinishNativeCameraRaster(rw::Raster *raster, VkCommandBuffer commands)
{
    if (raster && raster->parent != raster)
        raster = raster->parent;
    const auto entry = rasters.find(raster);
    return entry != rasters.end() && entry->second.camera &&
           entry->second.camera->PrepareSampling(commands);
}

VkResult CopyNativeCameraRaster(rw::Raster *destination, VkPhysicalDevice physical, VkDevice device,
                                VkCommandBuffer commands, VkImage source, VkFormat sourceFormat,
                                VkImageLayout sourceLayout, VkRect2D sourceRect,
                                VkOffset2D destinationOffset)
{
    RasterTimer measure(trace.pending.cameraCopyNs);
    if (!destination || destination->type != Raster::CAMERATEXTURE || destinationOffset.y < 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (destination->parent != destination)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    const int64_t offsetY = int64_t(destination->height) - sourceRect.extent.height - destinationOffset.y;
    if (offsetY < 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    destinationOffset.y = int32_t(offsetY);
    CameraRaster *camera = nullptr;
    const VkResult result = FindCameraRaster(destination, physical, device, sourceFormat, camera);
    if (result != VK_SUCCESS)
        return result;
    const VkResult copy = camera->CopyColor(commands, source, sourceFormat, sourceLayout,
                                            sourceRect, destinationOffset, true);
    if (trace.path && copy == VK_SUCCESS) {
        ++trace.pending.cameraCopies;
        trace.pending.cameraCopyPixels += uint64_t(sourceRect.extent.width) * sourceRect.extent.height;
    }
    return copy;
}

void ReleaseNativeRasters()
{
    if (installed) {
        rw::d3d::isP8supported = palettedD3D8Rasters;
        installed = false;
    }
    rasterFrames.clear();
    currentRasterFrame = 0;
    dirtyRasterCount = 0;
    for (auto &entry : rasters) {
        entry.second.gpu.reset();
        entry.second.camera.reset();
        entry.second.dirty = !entry.second.mips.empty() && entry.second.mips.front().written;
        dirtyRasterCount += entry.second.dirty;
    }
    for (const auto &sample : samplers)
        vkDestroySampler(samplerDevice, sample.second, nullptr);
    samplers.clear();
    samplerDevice = VK_NULL_HANDLE;
    trace.Close();
}

} // namespace re3::vulkan
#endif
