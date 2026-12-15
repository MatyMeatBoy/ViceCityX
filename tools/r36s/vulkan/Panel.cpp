#include "Panel.h"

#ifdef RE3_NATIVE_VULKAN
#include <SDL.h>
#include <SDL_vulkan.h>
#endif

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <string>

namespace re3::vulkan {
namespace {

// KMS can advertise the 59.94 Hz panel timing to Vulkan rounded to 60 Hz.
constexpr uint32_t DisplayRefreshToleranceMilliHz = 500;

bool Check(VkResult result, const char *operation)
{
    if (result == VK_SUCCESS)
        return true;
    std::fprintf(stderr, "%s failed (VkResult %d)\n", operation, int(result));
    return false;
}

template <typename T, typename Enumerate>
bool EnumerateList(std::vector<T> &items, Enumerate enumerate)
{
    uint32_t size = 0;
    if (enumerate(&size, nullptr) != VK_SUCCESS || size == 0)
        return false;
    items.resize(size);
    if (enumerate(&size, items.data()) != VK_SUCCESS || size == 0)
        return false;
    items.resize(size);
    return true;
}

bool SupportsDynamicRendering(VkPhysicalDevice gpu, VkPhysicalDeviceProperties &properties)
{
    vkGetPhysicalDeviceProperties(gpu, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_3)
        return false;
    VkPhysicalDeviceVulkan13Features features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.pNext = &features;
    vkGetPhysicalDeviceFeatures2(gpu, &features2);
    return features.dynamicRendering;
}

bool GraphicsPresentQueue(VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t &family)
{
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    if (!count)
        return false;
    std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, queues.data());
    for (uint32_t i = 0; i < count; ++i) {
        VkBool32 canPresent = VK_FALSE;
        if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
            vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &canPresent) == VK_SUCCESS && canPresent) {
            family = i;
            return true;
        }
    }
    return false;
}

void Transition(VkCommandBuffer commands, VkImage image, VkImageLayout before, VkImageLayout after,
                VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
{
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = before;
    barrier.newLayout = after;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, 1, 0, 1};
    vkCmdPipelineBarrier(commands, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

} // namespace

struct Panel::GpuTrace {
    struct Sample {
        uint64_t frameNumber = 0, startNs = 0, fenceWaitNs = 0, acquireNs = 0;
        uint64_t submitNs = 0, presentNs = 0, presentEndNs = 0, gpuTicks = 0;
        VkResult result = VK_NOT_READY;
        bool gameplay = false, gpuValid = false, submitted = false;
    };

    static constexpr size_t Capacity = 32768;
    explicit GpuTrace(const char *filename) : filename(filename) { rows.reserve(Capacity); }

    static uint64_t Now()
    {
#ifdef __linux__
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return uint64_t(ts.tv_sec) * 1000000000 + uint64_t(ts.tv_nsec);
#else
        using namespace std::chrono;
        return uint64_t(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
#endif
    }

    void Save(Sample &sample)
    {
        if (rows.size() < Capacity)
            rows.push_back(sample);
        else
            ++dropped;
        sample = {};
    }

    void Retire(VkDevice device, unsigned slot, bool completed)
    {
        auto &sample = active[slot];
        if (!sample.submitted)
            return;
        if (completed) {
            uint64_t values[4]{};
            const auto flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;
            // The existing frame fence has signaled, so do not pass WAIT_BIT.
            if (vkGetQueryPoolResults(device, pool, slot * 2, 2, sizeof(values), values,
                                     2 * sizeof(uint64_t), flags) == VK_SUCCESS && values[1] && values[3]) {
                const auto mask = validBits == 64 ? UINT64_MAX : (uint64_t(1) << validBits) - 1;
                sample.gpuTicks = (values[2] - values[0]) & mask;
                sample.gpuValid = true;
            }
        }
        Save(sample);
    }

    void Flush()
    {
        std::sort(rows.begin(), rows.end(), [](const Sample &a, const Sample &b) {
            return a.frameNumber < b.frameNumber;
        });
        FILE *file = std::fopen(filename.c_str(), "wx");
        if (!file) {
            std::perror("VICECITYX_VK_GPU_TRACE");
            return;
        }
        std::fprintf(file, "# ViceCityX Vulkan GPU trace v1 timestamp_valid_bits=%u timestamp_period_ps=%" PRIu64 "\n",
                     validBits, uint64_t(double(periodNs) * 1000.0 + 0.5));
        std::fputs("# gpu_top_to_bottom_ns measures the submitted commands and may include an acquire-semaphore wait.\n"
                   "frame,phase,frame_start_ns,present_end_ns,cpu_fence_wait_ns,cpu_acquire_ns,"
                   "cpu_submit_ns,cpu_present_ns,vk_result,gpu_valid,gpu_ticks,gpu_top_to_bottom_ns\n", file);
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto &r = rows[i];
            std::fprintf(file, "%zu,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                         ",%" PRIu64 ",%" PRIu64 ",%d,%d,%" PRIu64 ",%" PRIu64 "\n",
                         size_t(r.frameNumber), r.gameplay ? "gameplay" : "startup", r.startNs, r.presentEndNs,
                         r.fenceWaitNs, r.acquireNs, r.submitNs, r.presentNs, int(r.result), int(r.gpuValid),
                         r.gpuTicks, uint64_t(double(r.gpuTicks) * periodNs + 0.5));
        }
        std::fprintf(file, "# samples=%zu dropped=%zu\n", rows.size(), dropped);
        if (std::fclose(file) != 0)
            std::perror("VICECITYX_VK_GPU_TRACE");
    }

    std::string filename;
    std::vector<Sample> rows;
    std::array<Sample, 2> active{};
    uint64_t nextFrameNumber = 0;
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t validBits = 0;
    float periodNs = 0;
    size_t dropped = 0;
    bool gameplay = false;
};

Panel::Panel(unsigned frameSlots) : frameSlotCount(frameSlots == 2 ? 2 : 1) {}

void Panel::OpenGpuTrace()
{
    const char *filename = std::getenv("VICECITYX_VK_GPU_TRACE");
    if (!filename || !*filename)
        return;
    uint32_t queueCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queueCount, nullptr);
    std::vector<VkQueueFamilyProperties> queues(queueCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queueCount, queues.data());
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical, &properties);
    if (family >= queueCount || queues[family].timestampValidBits == 0 ||
        queues[family].timestampValidBits > 64 || properties.limits.timestampPeriod <= 0) {
        std::fputs("VICECITYX_VK_GPU_TRACE: selected graphics queue has no Vulkan timestamps\n", stderr);
        return;
    }
    auto trace = std::make_unique<GpuTrace>(filename);
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = frameSlotCount * 2;
    if (!Check(vkCreateQueryPool(device, &info, nullptr, &trace->pool), "GPU timestamp query pool"))
        return;
    trace->validBits = queues[family].timestampValidBits;
    trace->periodNs = properties.limits.timestampPeriod;
    gpuTrace = std::move(trace);
}

void Panel::SetGameplay(bool gameplay)
{
    if (gpuTrace)
        gpuTrace->gameplay = gameplay;
}

Panel::~Panel()
{
    if (device) {
        const auto idle = vkDeviceWaitIdle(device);
        if (gpuTrace) {
            for (unsigned slot = 0; slot < frameSlotCount; ++slot)
                gpuTrace->Retire(device, slot, idle == VK_SUCCESS);
            vkDestroyQueryPool(device, gpuTrace->pool, nullptr);
            gpuTrace->Flush();
        }
        for (auto &frame : frames) {
            if (frame.pool)
                vkDestroyCommandPool(device, frame.pool, nullptr);
            if (frame.depthView)
                vkDestroyImageView(device, frame.depthView, nullptr);
            if (frame.depthImage)
                vkDestroyImage(device, frame.depthImage, nullptr);
            if (frame.depthMemory)
                vkFreeMemory(device, frame.depthMemory, nullptr);
            if (frame.acquired)
                vkDestroySemaphore(device, frame.acquired, nullptr);
            if (frame.fence)
                vkDestroyFence(device, frame.fence, nullptr);
        }
        for (const auto semaphore : rendered)
            if (semaphore)
                vkDestroySemaphore(device, semaphore, nullptr);
        for (const auto view : views)
            if (view)
                vkDestroyImageView(device, view, nullptr);
        if (swapchain)
            vkDestroySwapchainKHR(device, swapchain, nullptr);
        vkDestroyDevice(device, nullptr);
    }
    if (surface)
        vkDestroySurfaceKHR(instance, surface, nullptr);
    if (instance)
        vkDestroyInstance(instance, nullptr);
}

bool Panel::Open(VkExtent2D requestedExtent, uint32_t refreshMilliHz)
{
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ViceCityX Vulkan panel";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = 2;
    info.ppEnabledExtensionNames = extensions;
    return Check(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance") &&
           OpenDisplay(requestedExtent, refreshMilliHz) && OpenDevice() &&
           OpenSwapchain() && OpenFrames();
}

#ifdef RE3_NATIVE_VULKAN
bool Panel::OpenWindow(SDL_Window *window)
{
    std::vector<const char *> extensions;
    if (!EnumerateList(extensions, [&](auto count, auto out) {
            return SDL_Vulkan_GetInstanceExtensions(window, count, out) ? VK_SUCCESS : VK_ERROR_EXTENSION_NOT_PRESENT;
        })) {
        std::fprintf(stderr, "SDL Vulkan instance extensions: %s\n", SDL_GetError());
        return false;
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ViceCityX Vulkan window";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    if (!Check(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance"))
        return false;
    if (!SDL_Vulkan_CreateSurface(window, instance, &surface)) {
        std::fprintf(stderr, "SDL Vulkan window surface: %s\n", SDL_GetError());
        return false;
    }
    std::vector<VkPhysicalDevice> devices;
    if (!EnumerateList(devices, [&](auto count, auto out) { return vkEnumeratePhysicalDevices(instance, count, out); }))
        return false;
    for (const auto gpu : devices) {
        VkPhysicalDeviceProperties properties{};
        if (!SupportsDynamicRendering(gpu, properties) || !GraphicsPresentQueue(gpu, surface, family))
            continue;
        int width = 0, height = 0;
        SDL_Vulkan_GetDrawableSize(window, &width, &height);
        if (width <= 0 || height <= 0)
            return false;
        extent = {uint32_t(width), uint32_t(height)};
        physical = gpu;
        std::fprintf(stderr, "Vulkan %s, %ux%u on SDL window surface\n", properties.deviceName,
                     extent.width, extent.height);
        return OpenDevice() && OpenSwapchain() && OpenFrames();
    }
    std::fputs("No Vulkan 1.3 graphics queue supports the SDL window surface\n", stderr);
    return false;
}
#endif

bool Panel::OpenDisplay(VkExtent2D requestedExtent, uint32_t refreshMilliHz)
{
    std::vector<VkPhysicalDevice> devices;
    if (!EnumerateList(devices, [&](auto count, auto out) {
            return vkEnumeratePhysicalDevices(instance, count, out);
        }))
        return false;

    for (const auto gpu : devices) {
        VkPhysicalDeviceProperties properties;
        if (!SupportsDynamicRendering(gpu, properties))
            continue;

        std::vector<VkDisplayPropertiesKHR> displays;
        std::vector<VkDisplayPlanePropertiesKHR> planes;
        if (!EnumerateList(displays, [&](auto count, auto out) {
                return vkGetPhysicalDeviceDisplayPropertiesKHR(gpu, count, out);
            }) || !EnumerateList(planes, [&](auto count, auto out) {
                return vkGetPhysicalDeviceDisplayPlanePropertiesKHR(gpu, count, out);
            }))
            continue;
        for (const auto &display : displays) {
            if (!(display.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR))
                continue;
            std::vector<VkDisplayModePropertiesKHR> modes;
            if (!EnumerateList(modes, [&](auto count, auto out) {
                    return vkGetDisplayModePropertiesKHR(gpu, display.display, count, out);
                }))
                continue;
            const VkDisplayModePropertiesKHR *best = nullptr;
            uint32_t bestGap = std::numeric_limits<uint32_t>::max();
            for (const auto &mode : modes) {
                const auto &m = mode.parameters;
                if (m.visibleRegion.width != requestedExtent.width || m.visibleRegion.height != requestedExtent.height)
                    continue;
                const uint32_t gap = m.refreshRate > refreshMilliHz ? m.refreshRate - refreshMilliHz : refreshMilliHz - m.refreshRate;
                if (gap < bestGap) {
                    best = &mode;
                    bestGap = gap;
                }
            }
            if (!best || bestGap > DisplayRefreshToleranceMilliHz)
                continue;

            // The R36H primary plane is free or attached to this display and advertises opaque alpha only.
            for (uint32_t index = 0; index < planes.size(); ++index) {
                const auto &plane = planes[index];
                if (plane.currentDisplay && plane.currentDisplay != display.display)
                    continue;
                std::vector<VkDisplayKHR> supported;
                if (!EnumerateList(supported, [&](auto count, auto out) {
                        return vkGetDisplayPlaneSupportedDisplaysKHR(gpu, index, count, out);
                    }) || std::find(supported.begin(), supported.end(), display.display) == supported.end())
                    continue;
                VkDisplayPlaneCapabilitiesKHR caps{};
                if (vkGetDisplayPlaneCapabilitiesKHR(gpu, best->displayMode, index, &caps) != VK_SUCCESS ||
                    !(caps.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR))
                    continue;
                VkDisplaySurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
                info.displayMode = best->displayMode;
                info.planeIndex = index;
                info.planeStackIndex = plane.currentStackIndex;
                info.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
                info.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
                info.imageExtent = best->parameters.visibleRegion;
                if (!Check(vkCreateDisplayPlaneSurfaceKHR(instance, &info, nullptr, &surface), "vkCreateDisplayPlaneSurfaceKHR"))
                    continue;
                if (!GraphicsPresentQueue(gpu, surface, family)) {
                    vkDestroySurfaceKHR(instance, surface, nullptr);
                    surface = VK_NULL_HANDLE;
                    continue;
                }
                physical = gpu;
                extent = info.imageExtent;
                std::fprintf(stderr, "Vulkan %s, %ux%u at %.3f Hz, plane %u\n", properties.deviceName,
                             extent.width, extent.height, best->parameters.refreshRate / 1000.0, index);
                return true;
            }
        }
    }
    std::fprintf(stderr, "No Vulkan display plane matched %ux%u at %.3f Hz (tolerance %.3f Hz)\n",
                 requestedExtent.width, requestedExtent.height, refreshMilliHz / 1000.0,
                 DisplayRefreshToleranceMilliHz / 1000.0);
    return false;
}

bool Panel::OpenDevice()
{
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = family;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features.dynamicRendering = VK_TRUE;
    const char *extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.pNext = &features;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = &extension;
    if (!Check(vkCreateDevice(physical, &info, nullptr, &device), "vkCreateDevice"))
        return false;
    vkGetDeviceQueue(device, family, 0, &queue);
    return true;
}

bool Panel::OpenSwapchain()
{
    VkSurfaceCapabilitiesKHR caps{};
    if (!Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "surface capabilities") ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        return false;
    std::vector<VkSurfaceFormatKHR> formats;
    if (!EnumerateList(formats, [&](auto count, auto out) {
            return vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, count, out);
        }))
        return false;
    auto chosen = formats.front();
    for (const auto &option : formats) {
        if (option.format == VK_FORMAT_B8G8R8A8_UNORM) {
            chosen = option;
            break;
        }
    }
    format = chosen.format == VK_FORMAT_UNDEFINED ? VK_FORMAT_B8G8R8A8_UNORM : chosen.format;
    if (caps.currentExtent.width != std::numeric_limits<uint32_t>::max())
        extent = caps.currentExtent;
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    const uint32_t maximum = caps.maxImageCount ? caps.maxImageCount : UINT32_MAX;
    const uint32_t baseline = caps.minImageCount < maximum ? caps.minImageCount + 1 : caps.minImageCount;
    const char *extra = std::getenv("VICECITYX_VK_SWAPCHAIN_EXTRA_IMAGE");
    const bool extraRequested = extra && std::strcmp(extra, "1") == 0;
    const uint32_t requested = extraRequested && baseline < maximum ? baseline + 1 : baseline;
    info.minImageCount = requested;
    info.imageFormat = format;
    info.imageColorSpace = chosen.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    canCopyColor = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0 &&
                   (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_R8G8B8A8_UNORM);
    if (canCopyColor)
        info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha & (0u - caps.supportedCompositeAlpha));
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    VkSwapchainKHR created = VK_NULL_HANDLE;
    auto result = vkCreateSwapchainKHR(device, &info, nullptr, &created);
    if (requested != baseline && (result == VK_ERROR_OUT_OF_HOST_MEMORY ||
        result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_INITIALIZATION_FAILED)) {
        std::fprintf(stderr, "Vulkan swapchain: extra image rejected (VkResult %d), retrying with %u images\n",
                     int(result), baseline);
        info.minImageCount = baseline;
        created = VK_NULL_HANDLE;
        result = vkCreateSwapchainKHR(device, &info, nullptr, &created);
    }
    if (!Check(result, "vkCreateSwapchainKHR"))
        return false;
    swapchain = created;
    if (!EnumerateList(images, [&](auto count, auto out) { return vkGetSwapchainImagesKHR(device, swapchain, count, out); }))
        return false;

    views.resize(images.size());
    rendered.resize(images.size());
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (size_t i = 0; i < images.size(); ++i) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = images[i];
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (!Check(vkCreateImageView(device, &view, nullptr, &views[i]), "swapchain image view") ||
            !Check(vkCreateSemaphore(device, &semaphore, nullptr, &rendered[i]), "swapchain image semaphore"))
            return false;
    }
    std::fprintf(stderr, "Vulkan swapchain: mode=FIFO min=%u max=%u baseline=%u extra=%u requested=%u "
                         "used_request=%u actual=%zu color_views=%zu render_semaphores=%zu "
                         "frame_slots=%u extent=%ux%u format=%d\n",
                 caps.minImageCount, caps.maxImageCount, baseline, unsigned(extraRequested), requested,
                 info.minImageCount, images.size(), views.size(), rendered.size(),
                 frameSlotCount, extent.width, extent.height, int(format));
    return true;
}

bool Panel::OpenFrames()
{
    for (const auto candidate : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(physical, candidate, &properties);
        if (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            depthFormat = candidate;
            break;
        }
    }
    if (depthFormat == VK_FORMAT_UNDEFINED)
        return false;

    for (unsigned slot = 0; slot < frameSlotCount; ++slot)
        if (!OpenDepth(frames[slot]) || !OpenCommands(frames[slot]))
            return false;
    OpenGpuTrace();
    return true;
}

bool Panel::OpenDepth(Frame &frame)
{
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = depthFormat;
    image.extent = {extent.width, extent.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!Check(vkCreateImage(device, &image, nullptr, &frame.depthImage), "depth image"))
        return false;

    VkMemoryRequirements size{};
    vkGetImageMemoryRequirements(device, frame.depthImage, &size);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    uint32_t type = 0;
    for (; type < memory.memoryTypeCount; ++type)
        if ((size.memoryTypeBits & (1u << type)) &&
            (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            break;
    if (type == memory.memoryTypeCount)
        return false;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = size.size;
    allocate.memoryTypeIndex = type;
    if (!Check(vkAllocateMemory(device, &allocate, nullptr, &frame.depthMemory), "depth memory") ||
        !Check(vkBindImageMemory(device, frame.depthImage, frame.depthMemory, 0), "bind depth memory"))
        return false;

    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = frame.depthImage;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = depthFormat;
    view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    return Check(vkCreateImageView(device, &view, nullptr, &frame.depthView), "depth view");
}

bool Panel::OpenCommands(Frame &frame)
{
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = family;
    if (!Check(vkCreateCommandPool(device, &poolInfo, nullptr, &frame.pool), "vkCreateCommandPool"))
        return false;
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = frame.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (!Check(vkAllocateCommandBuffers(device, &allocate, &frame.commands), "vkAllocateCommandBuffers") ||
        !Check(vkCreateSemaphore(device, &semaphore, nullptr, &frame.acquired), "acquire semaphore") ||
        !Check(vkCreateFence(device, &fence, nullptr, &frame.fence), "frame fence"))
        return false;
    return true;
}

VkCommandBuffer Panel::AllocateSecondary()
{
    VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    info.commandPool = frames[frameSlot].pool;
    info.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    info.commandBufferCount = 1;
    VkCommandBuffer secondary = VK_NULL_HANDLE;
    return Check(vkAllocateCommandBuffers(device, &info, &secondary), "secondary command buffer")
        ? secondary : VK_NULL_HANDLE;
}

bool Panel::BeginFrame()
{
    frameSlot = nextFrameSlot;
    nextFrameSlot = (frameSlot + 1) % frameSlotCount;
    auto &frame = frames[frameSlot];
    const auto start = gpuTrace ? GpuTrace::Now() : 0;
    if (!Check(vkWaitForFences(device, 1, &frame.fence, VK_TRUE, UINT64_MAX), "frame fence wait"))
        return false;
    uint64_t acquireStart = 0;
    if (gpuTrace) {
        const auto waited = GpuTrace::Now() - start;
        gpuTrace->Retire(device, frameSlot, true);
        auto &sample = gpuTrace->active[frameSlot];
        sample.frameNumber = gpuTrace->nextFrameNumber++;
        sample.startNs = start;
        sample.fenceWaitNs = waited;
        sample.gameplay = gpuTrace->gameplay;
        acquireStart = GpuTrace::Now();
    }
    const auto result = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, frame.acquired, VK_NULL_HANDLE, &imageIndex);
    if (gpuTrace)
        gpuTrace->active[frameSlot].acquireNs = GpuTrace::Now() - acquireStart;
    if ((result != VK_SUBOPTIMAL_KHR && !Check(result, "vkAcquireNextImageKHR")) ||
        !Check(vkResetCommandBuffer(frame.commands, 0), "command buffer reset"))
        return false;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!Check(vkBeginCommandBuffer(frame.commands, &begin), "vkBeginCommandBuffer"))
        return false;
    if (gpuTrace) {
        vkCmdResetQueryPool(frame.commands, gpuTrace->pool, frameSlot * 2, 2);
        vkCmdWriteTimestamp(frame.commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gpuTrace->pool, frameSlot * 2);
    }
    Transition(frame.commands, images[imageIndex], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    copiedColor = false;
    Transition(frame.commands, frame.depthImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT);
    return true;
}

bool Panel::CopyColorSamples(VkBuffer destination, VkDeviceSize offset, VkOffset2D sample)
{
    if (!canCopyColor)
        return false;
    Transition(Commands(), images[imageIndex], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy pixels[2]{};
    for (auto &sample : pixels) {
        sample.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        sample.imageExtent = {1, 1, 1};
    }
    pixels[0].bufferOffset = offset;
    pixels[1].bufferOffset = offset + 4;
    pixels[1].imageOffset = {sample.x, sample.y, 0};
    vkCmdCopyImageToBuffer(Commands(), images[imageIndex], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination, 2, pixels);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(Commands(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &barrier, 0, nullptr, 0, nullptr);
    copiedColor = true;
    return true;
}

bool Panel::Present()
{
    auto &frame = frames[frameSlot];
    Transition(frame.commands, images[imageIndex],
               copiedColor ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               copiedColor ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
               copiedColor ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
    if (gpuTrace)
        vkCmdWriteTimestamp(frame.commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuTrace->pool, frameSlot * 2 + 1);
    if (!Check(vkEndCommandBuffer(frame.commands), "vkEndCommandBuffer"))
        return false;
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &frame.acquired;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &frame.commands;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &rendered[imageIndex];
    if (!Check(vkResetFences(device, 1, &frame.fence), "frame fence reset"))
        return false;
    const auto submitStart = gpuTrace ? GpuTrace::Now() : 0;
    const auto submitted = vkQueueSubmit(queue, 1, &submit, frame.fence);
    if (gpuTrace) {
        auto &sample = gpuTrace->active[frameSlot];
        sample.submitNs = GpuTrace::Now() - submitStart;
        sample.result = submitted;
        sample.submitted = submitted == VK_SUCCESS;
        if (!sample.submitted)
            gpuTrace->Save(sample);
    }
    if (!Check(submitted, "vkQueueSubmit"))
        return false;
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &rendered[imageIndex];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &imageIndex;
    const auto presentStart = gpuTrace ? GpuTrace::Now() : 0;
    const auto result = vkQueuePresentKHR(queue, &present);
    if (gpuTrace) {
        auto &sample = gpuTrace->active[frameSlot];
        sample.presentEndNs = GpuTrace::Now();
        sample.presentNs = sample.presentEndNs - presentStart;
        sample.result = result;
    }
    return result == VK_SUBOPTIMAL_KHR || Check(result, "vkQueuePresentKHR");
}

} // namespace re3::vulkan
