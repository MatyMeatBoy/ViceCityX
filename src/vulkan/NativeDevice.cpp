#include "NativeDevice.h"

#ifdef RE3_NATIVE_VULKAN
#include <rw.h>
#include "NativeRaster.h"
#include "NativeRenderTarget.h"
#include "NativeImmediate3D.h"
#include "NativeWorld.h"
#include "Panel.h"
#include "Immediate.h"

#include <algorithm>
#include <array>
#include <limits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace re3::vulkan {
namespace {

constexpr uint32_t PanelRefreshMilliHz = 59936;
constexpr unsigned ProbeFrameCount = 90;

struct ImmediateFrame {
    std::unique_ptr<Immediate> immediate;
    std::unique_ptr<Immediate> droplets;
    std::array<std::unique_ptr<Immediate>, 2> colorEffects;
};

struct DeviceContext {
    SDL_Window **gameWindow = nullptr;
    SDL_Window *window = nullptr;
    std::unique_ptr<Panel> panel;
    std::array<ImmediateFrame, 2> immediateFrames;
    Immediate *colorEffect = nullptr;
    std::array<void *, rw::GSALPHATESTREF + 1> states{};
    std::string title;
    bool ownsSDL = false;
    rw::Camera *camera = nullptr;
    VkExtent2D renderExtent{};
    bool frameAcquired = false;
    bool displayWritten = false;
    bool rendering = false;
    bool failed = false;
    bool gameplay = false;
    unsigned presented = 0;
    unsigned texturedIm2D = 0;
    unsigned colorEffectDraws = 0;
    unsigned dropletDraws = 0;
};

DeviceContext context;

void Fail(const char *reason)
{
    if (!context.failed)
        std::fprintf(stderr, "Native Vulkan device: %s\n", reason);
    context.failed = true;
}

void Stop()
{
    if (context.gameWindow)
        *context.gameWindow = nullptr;
    context.colorEffect = nullptr;
    if (context.panel && context.panel->Device())
        vkDeviceWaitIdle(context.panel->Device());
    for (auto &frame : context.immediateFrames)
        frame = {};
    if (context.panel && context.panel->Device()) {
        CloseNativeImmediate3D();
        CloseNativeWorld();
        ReleaseNativeRasters();
    }
    context.panel.reset();
    if (context.window)
        SDL_DestroyWindow(context.window);
    context.window = nullptr;
    context.camera = nullptr;
    context.frameAcquired = false;
    context.rendering = false;
}

int System(rw::DeviceReq request, void *argument, rw::int32 index)
{
    switch (request) {
    case rw::DEVICEOPEN: {
        auto &parameters = *static_cast<rw::EngineOpenParams *>(argument);
        context.gameWindow = parameters.window;
        context.title = parameters.windowtitle ? parameters.windowtitle : "ViceCityX";
        context.states = {};
        context.states[rw::TEXTUREFILTER] = reinterpret_cast<void *>(rw::Texture::NEAREST);
        context.states[rw::TEXTUREADDRESSU] = reinterpret_cast<void *>(rw::Texture::WRAP);
        context.states[rw::TEXTUREADDRESSV] = reinterpret_cast<void *>(rw::Texture::WRAP);
        context.states[rw::ZTESTENABLE] = reinterpret_cast<void *>(1);
        context.states[rw::ZWRITEENABLE] = reinterpret_cast<void *>(1);
        context.states[rw::CULLMODE] = reinterpret_cast<void *>(rw::CULLNONE);
        context.states[rw::SRCBLEND] = reinterpret_cast<void *>(rw::BLENDSRCALPHA);
        context.states[rw::DESTBLEND] = reinterpret_cast<void *>(rw::BLENDINVSRCALPHA);
        context.states[rw::ALPHATESTFUNC] = reinterpret_cast<void *>(rw::ALPHAGREATEREQUAL);
        context.states[rw::ALPHATESTREF] = reinterpret_cast<void *>(10);
        context.states[rw::GSALPHATESTREF] = reinterpret_cast<void *>(128);
        context.failed = false;
        context.presented = 0;
        context.texturedIm2D = 0;
        context.colorEffectDraws = 0;
        context.dropletDraws = 0;
        if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
            Fail(SDL_GetError());
            return 0;
        }
        context.ownsSDL = true;
        return 1;
    }
    case rw::DEVICEINIT: {
        const char *testSurface = std::getenv("VICECITYX_VK_SDL_SURFACE");
        const bool useSDLWindow = testSurface && std::strcmp(testSurface, "1") == 0;
        const Uint32 windowFlags = SDL_WINDOW_VULKAN | (useSDLWindow ? 0 : SDL_WINDOW_FULLSCREEN);
        context.window = SDL_CreateWindow(context.title.c_str(), SDL_WINDOWPOS_UNDEFINED,
            SDL_WINDOWPOS_UNDEFINED, 640, 480, windowFlags);
        if (!context.window) {
            Fail(SDL_GetError());
            return 0;
        }
        const char *overlap = std::getenv("VICECITYX_VK_FRAMES_IN_FLIGHT");
        const unsigned frameSlots = overlap && std::strcmp(overlap, "2") == 0 ? 2 : 1;
        context.panel = std::make_unique<Panel>(frameSlots);
        const bool ready = useSDLWindow ? context.panel->OpenWindow(context.window) :
            context.panel->Open({640, 480}, PanelRefreshMilliHz);
        if (!ready) {
            Fail(useSDLWindow ? "could not open Vulkan window surface" : "could not open direct display");
            Stop();
            return 0;
        }
        if (context.gameWindow)
            *context.gameWindow = context.window;
        std::fprintf(stderr, "Native Vulkan device: %u frame slots\n", context.panel->FrameSlotCount());
        return 1;
    }
    case rw::DEVICEFINALIZE:
        return 1;
    case rw::DEVICETERM:
        Stop();
        return 1;
    case rw::DEVICECLOSE:
        Stop();
        if (context.ownsSDL)
            SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);
        context.ownsSDL = false;
        context.gameWindow = nullptr;
        return 1;
    case rw::DEVICEGETNUMSUBSYSTEMS:
    case rw::DEVICEGETNUMVIDEOMODES:
    case rw::DEVICEGETMAXMULTISAMPLINGLEVELS:
    case rw::DEVICEGETMULTISAMPLINGLEVELS:
        return 1;
    case rw::DEVICEGETCURRENTSUBSYSTEM:
    case rw::DEVICEGETCURRENTVIDEOMODE:
        return 0;
    case rw::DEVICESETSUBSYSTEM:
    case rw::DEVICESETVIDEOMODE:
        return index == 0;
    case rw::DEVICESETMULTISAMPLINGLEVELS:
        return index <= 1;
    case rw::DEVICEGETSUBSSYSTEMINFO:
        if (index != 0)
            return 0;
        std::snprintf(static_cast<rw::SubSystemInfo *>(argument)->name,
                      sizeof(rw::SubSystemInfo::name), "Vulkan direct display");
        return 1;
    case rw::DEVICEGETVIDEOMODEINFO:
        if (index != 0)
            return 0;
        *static_cast<rw::VideoMode *>(argument) = {640, 480, 32, rw::VIDEOMODEEXCLUSIVE};
        return 1;
    }
    return 0;
}

bool CameraIsOffscreen(const rw::Camera *camera)
{
    return camera && camera->frameBuffer && camera->frameBuffer->type == rw::Raster::CAMERATEXTURE;
}

bool BeginFrame()
{
    if (context.frameAcquired)
        return true;
    auto &panel = *context.panel;
    if (!panel.BeginFrame()) {
        Fail("frame acquisition failed");
        return false;
    }
    context.frameAcquired = true;
    context.displayWritten = false;
    auto &frame = context.immediateFrames[panel.FrameSlot()];
    context.colorEffect = nullptr;
    if (frame.immediate && !frame.immediate->BeginFrame())
        Fail("could not reset Im2D state for the new frame");
    for (auto &effect : frame.colorEffects)
        if (effect && !effect->BeginFrame())
            Fail("could not reset the Im2D color effect for the new frame");
    if (frame.droplets && !frame.droplets->BeginFrame())
        Fail("could not reset the screen droplets renderer for the new frame");
    BeginNativeWorldFrame();
    BeginNativeImmediate3DFrame();
    if (UploadNativeRasters(panel.PhysicalDevice(), panel.Device(), panel.Commands(),
                            panel.FrameSlot(), panel.FrameSlotCount()) != VK_SUCCESS)
        Fail("texture upload commands failed");
    return !context.failed;
}

void EndPass()
{
    if (!context.rendering)
        return;
    auto &panel = *context.panel;
    vkCmdEndRendering(panel.Commands());
    context.displayWritten |= !CameraIsOffscreen(context.camera);
    if (CameraIsOffscreen(context.camera) &&
        !FinishNativeCameraRaster(context.camera->frameBuffer, panel.Commands()))
        Fail("could not transition the offscreen color raster for sampling");
    context.rendering = false;
    context.camera = nullptr;
}

void BeginPass(rw::Camera *camera, const rw::RGBA *color, rw::uint32 flags, bool loadExisting)
{
    if (context.failed || !context.panel || !BeginFrame())
        return;
    if (!camera || !camera->frameBuffer) {
        Fail("camera is missing its color raster");
        return;
    }
    if (context.rendering)
        EndPass();
    if (context.failed)
        return;
    auto &panel = *context.panel;
    const bool offscreen = CameraIsOffscreen(camera);
    auto *colorRaster = camera->frameBuffer;
    VkImageView colorView = panel.ColorView();
    VkImageView depthView = camera->zBuffer ? panel.DepthView() : VK_NULL_HANDLE;
    VkExtent2D extent = panel.Extent();
    if (offscreen) {
        if (colorRaster->width <= 0 || colorRaster->height <= 0 ||
            colorRaster->offsetX || colorRaster->offsetY) {
            Fail("offscreen camera requires a positive raster extent without an offset");
            return;
        }
        extent = {uint32_t(colorRaster->width), uint32_t(colorRaster->height)};
        const auto prepare = [&](rw::Raster *raster, VkFormat format, VkImageView &view) {
            return PrepareNativeCameraRaster(raster, panel.PhysicalDevice(), panel.Device(),
                                             panel.Commands(), format, view) == VK_SUCCESS;
        };
        if (!prepare(colorRaster, panel.Format(), colorView) ||
            (camera->zBuffer && !prepare(camera->zBuffer, panel.DepthFormat(), depthView))) {
            Fail("could not prepare Vulkan offscreen camera rasters");
            return;
        }
    } else if (colorRaster->type != rw::Raster::CAMERA) {
        Fail("unsupported Vulkan camera raster type");
        return;
    }
    loadExisting |= !offscreen && context.displayWritten;
    if (loadExisting) {
        VkMemoryBarrier access{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        access.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        access.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        vkCmdPipelineBarrier(panel.Commands(), stages, stages, VK_DEPENDENCY_BY_REGION_BIT,
                             1, &access, 0, nullptr, 0, nullptr);
    }
    VkRenderingAttachmentInfo target{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    target.imageView = colorView;
    target.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    target.loadOp = (flags & rw::Camera::CLEARIMAGE) ? VK_ATTACHMENT_LOAD_OP_CLEAR :
        loadExisting ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    target.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (color) {
        const float normalize = 1.0f / 255.0f;
        target.clearValue.color = {{color->red * normalize, color->green * normalize,
                                    color->blue * normalize, color->alpha * normalize}};
    }
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = depthView;
    depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth.loadOp = (flags & rw::Camera::CLEARZ) ? VK_ATTACHMENT_LOAD_OP_CLEAR :
        loadExisting ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.clearValue.depthStencil = {1.0f, 0};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, extent};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &target;
    rendering.pDepthAttachment = depthView ? &depth : nullptr;
    vkCmdBeginRendering(panel.Commands(), &rendering);
    context.camera = camera;
    context.renderExtent = extent;
    context.rendering = true;
    SetNativeWorldCamera(camera);
    SetNativeImmediate3DCamera(camera);
}

void ClearCamera(rw::Camera *camera, rw::RGBA *color, rw::uint32 flags)
{
    BeginPass(camera, color, flags, context.rendering && context.camera == camera);
}

void BeginCamera(rw::Camera *camera)
{
    if (!context.rendering || context.camera != camera)
        BeginPass(camera, nullptr, 0, false);
}

void EndCamera(rw::Camera *camera)
{
    if (context.camera == camera && CameraIsOffscreen(camera))
        EndPass();
}

void ShowRaster(rw::Raster *raster, rw::uint32)
{
    if (!context.frameAcquired || !raster || raster->type != rw::Raster::CAMERA)
        return;
    EndPass();
    context.frameAcquired = false;
    const bool presented = context.panel->Present();
    RecordNativeWorldFrame(context.gameplay, presented);
    RecordNativeRasterFrame(context.gameplay, presented);
    if (!presented)
        Fail("presentation failed");
    else
        ++context.presented;
}

rw::bool32 RenderRasterFast(rw::Raster *source, rw::int32 x, rw::int32 y)
{
    auto *destination = rw::Raster::getCurrentContext();
    if (!context.rendering || CameraIsOffscreen(context.camera) ||
        !context.panel->SupportsColorCopy() || !source || source->type != rw::Raster::CAMERA ||
        source->width <= 0 || source->height <= 0 || !destination ||
        destination->type != rw::Raster::CAMERATEXTURE)
        return 0;
    auto *camera = context.camera;
    auto &panel = *context.panel;
    const VkExtent2D extent = panel.Extent();
    if (source->offsetX < 0 || source->offsetY < 0 ||
        uint64_t(source->offsetX) + source->width > extent.width ||
        uint64_t(source->offsetY) + source->height > extent.height)
        return 0;
    EndPass();
    const VkRect2D region{{source->offsetX, source->offsetY},
                          {uint32_t(source->width), uint32_t(source->height)}};
    const VkResult result = CopyNativeCameraRaster(destination, panel.PhysicalDevice(), panel.Device(),
        panel.Commands(), panel.ColorImage(), panel.Format(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        region, {x, y});
    BeginPass(camera, nullptr, 0, true);
    return result == VK_SUCCESS;
}

void SetState(rw::int32 state, void *value)
{
    if (state == rw::TEXTUREADDRESS) {
        context.states[rw::TEXTUREADDRESSU] = value;
        context.states[rw::TEXTUREADDRESSV] = value;
    }
    if (state >= 0 && size_t(state) < context.states.size())
        context.states[size_t(state)] = value;
}

void *GetState(rw::int32 state)
{
    if (state == rw::TEXTUREADDRESS)
        return context.states[rw::TEXTUREADDRESSU] == context.states[rw::TEXTUREADDRESSV] ?
            context.states[rw::TEXTUREADDRESSU] : nullptr;
    return state >= 0 && size_t(state) < context.states.size() ? context.states[size_t(state)] : nullptr;
}

uint32_t Im2DSamplerState()
{
    const auto filter = uint32_t(reinterpret_cast<uintptr_t>(GetState(rw::TEXTUREFILTER))) & 0xff;
    const auto addressU = uint32_t(reinterpret_cast<uintptr_t>(GetState(rw::TEXTUREADDRESSU))) & 0xf;
    const auto addressV = uint32_t(reinterpret_cast<uintptr_t>(GetState(rw::TEXTUREADDRESSV))) & 0xf;
    return filter | (addressU << 8) | (addressV << 12);
}

uint32_t NumericState(rw::int32 state)
{
    return uint32_t(reinterpret_cast<uintptr_t>(GetState(state)));
}

VkBlendFactor Im2DBlendFactor(uint32_t factor, VkBlendFactor fallback)
{
    constexpr VkBlendFactor factors[] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    return factor >= rw::BLENDZERO && factor <= rw::BLENDSRCALPHASAT ? factors[factor - rw::BLENDZERO] : fallback;
}

void DrawIm2D(rw::PrimitiveType primitive, void *vertices, rw::int32 vertexCount,
              const uint16_t *indices, rw::int32 count)
{
    constexpr VkPrimitiveTopology topologies[] = {
        VK_PRIMITIVE_TOPOLOGY_MAX_ENUM,
        VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, VK_PRIMITIVE_TOPOLOGY_POINT_LIST
    };
    constexpr rw::int32 minimumIndices[] = {0, 2, 2, 3, 3, 3, 1};
    static_assert(rw::PRIMTYPELINELIST == 1 && rw::PRIMTYPEPOLYLINE == 2 &&
                  rw::PRIMTYPETRILIST == 3 && rw::PRIMTYPETRISTRIP == 4 &&
                  rw::PRIMTYPETRIFAN == 5 && rw::PRIMTYPEPOINTLIST == 6);
    if (context.failed || !context.rendering ||
        !vertices || vertexCount <= 0 ||
        vertexCount > std::numeric_limits<uint16_t>::max() || primitive < rw::PRIMTYPELINELIST ||
        primitive > rw::PRIMTYPEPOINTLIST) {
        Fail("invalid Im2D draw or camera");
        return;
    }
    if (count < minimumIndices[primitive])
        return;
    if (primitive == rw::PRIMTYPELINELIST)
        count -= count % 2;
    else if (primitive == rw::PRIMTYPETRILIST)
        count -= count % 3;
    if (indices && std::any_of(indices, indices + count, [vertexCount](uint16_t i) { return i >= vertexCount; })) {
        Fail("Im2D index exceeds its vertex range");
        return;
    }
    static_assert(sizeof(ImmediateVertex) == sizeof(rw::gl3::Im2DVertex));
    const auto *gpuVertices = static_cast<const ImmediateVertex *>(vertices);
    const auto verticesToUpload = uint32_t(indices ? vertexCount : count);
    const auto indicesToUpload = uint32_t(indices ? count : 0);
    auto *raster = static_cast<rw::Raster *>(GetState(rw::TEXTURERASTER));
    VkDescriptorImageInfo image{};
    bool textureAlpha = false;
    if (raster && !ResolveNativeRaster(raster, Im2DSamplerState(), image, textureAlpha)) {
        Fail("could not resolve the Im2D raster");
        return;
    }
    ImmediateBlend blend;
    blend.enabled = GetState(rw::VERTEXALPHA) || textureAlpha;
    blend.source = Im2DBlendFactor(NumericState(rw::SRCBLEND), blend.source);
    blend.destination = Im2DBlendFactor(NumericState(rw::DESTBLEND), blend.destination);
    blend.sourceAlpha = blend.source;
    std::array<float, 2> alpha{-1000.0f, 1000.0f};
    if (blend.enabled) {
        const float reference = NumericState(rw::ALPHATESTREF) / 255.0f;
        switch (NumericState(rw::ALPHATESTFUNC)) {
        case rw::ALPHAGREATEREQUAL: alpha[0] = reference; break;
        case rw::ALPHALESS: alpha[1] = reference; break;
        }
    }
    auto &frame = context.immediateFrames[context.panel->FrameSlot()];
    auto &immediate = context.colorEffect ? *context.colorEffect : *frame.immediate;
    // Match the offscreen world pass's bottom-up image for sampling by vehicle shaders.
    if (!immediate.BeginDraws(context.panel->Commands(), topologies[primitive],
                             GetState(rw::ZTESTENABLE), GetState(rw::ZWRITEENABLE), blend, alpha,
                             context.renderExtent, CameraIsOffscreen(context.camera))) {
        Fail("could not bind the Im2D primitive pipeline");
        return;
    }
    InvalidateNativeWorldDrawState();
    if (!raster) {
        if (!immediate.Draw(gpuVertices, verticesToUpload, indices, indicesToUpload))
            Fail("Im2D draw exceeded the frame buffer");
        return;
    }
    if (!immediate.DrawTextured(gpuVertices, verticesToUpload, indices, indicesToUpload, image)) {
        Fail("could not record the textured Im2D draw");
        return;
    }
    ++context.texturedIm2D;
    context.colorEffectDraws += context.colorEffect != nullptr;
}

void DrawIndexed(rw::PrimitiveType primitive, void *vertices, rw::int32 vertexCount,
                 void *indices, rw::int32 indexCount)
{
    if (!indices && indexCount > 0) {
        Fail("Im2D indexed draw requires indices");
        return;
    }
    DrawIm2D(primitive, vertices, vertexCount, static_cast<const uint16_t *>(indices), indexCount);
}

template <size_t N>
void DrawIm2DSelection(rw::PrimitiveType primitive, void *vertices, rw::int32 vertexCount,
                       const std::array<rw::int32, N> &indices)
{
    if (!vertices || std::any_of(indices.begin(), indices.end(),
        [vertexCount](rw::int32 i) { return i < 0 || i >= vertexCount; })) {
        Fail("Im2D helper index exceeds its vertex range");
        return;
    }
    const auto *source = static_cast<const rw::gl3::Im2DVertex *>(vertices);
    std::array<rw::gl3::Im2DVertex, N> selected;
    for (size_t i = 0; i < N; ++i)
        selected[i] = source[indices[i]];
    DrawIm2D(primitive, selected.data(), rw::int32(N), nullptr, rw::int32(N));
}

void DrawLine(void *vertices, rw::int32 vertexCount, rw::int32 a, rw::int32 b)
{
    DrawIm2DSelection(rw::PRIMTYPELINELIST, vertices, vertexCount, std::array{a, b});
}

void DrawTriangle(void *vertices, rw::int32 vertexCount, rw::int32 a, rw::int32 b, rw::int32 c)
{
    DrawIm2DSelection(rw::PRIMTYPETRILIST, vertices, vertexCount, std::array{a, b, c});
}

void DrawPrimitive(rw::PrimitiveType primitive, void *vertices, rw::int32 vertexCount)
{
    DrawIm2D(primitive, vertices, vertexCount, nullptr, vertexCount);
}

void DestroyProbeCamera(rw::Camera *camera)
{
    if (!camera)
        return;
    if (camera->zBuffer)
        camera->zBuffer->destroy();
    if (camera->frameBuffer)
        camera->frameBuffer->destroy();
    camera->destroy();
}

rw::Camera *CreateProbeCamera(rw::Frame *frame, VkExtent2D extent, rw::int32 rasterType)
{
    auto *camera = rw::Camera::create();
    if (!camera)
        return nullptr;
    camera->setFrame(frame);
    camera->frameBuffer = rw::Raster::create(extent.width, extent.height, 32, rasterType);
    camera->zBuffer = rw::Raster::create(extent.width, extent.height, 0, rw::Raster::ZBUFFER);
    if (!camera->frameBuffer || !camera->zBuffer) {
        DestroyProbeCamera(camera);
        return nullptr;
    }
    return camera;
}

rw::Atomic *CreateProbeAtomic(rw::Frame *frame)
{
    auto *atomic = rw::Atomic::create();
    auto *geo = rw::Geometry::create(3, 1,
        rw::Geometry::POSITIONS | rw::Geometry::PRELIT | rw::Geometry::TEXTURED);
    auto *material = rw::Material::create();
    auto *image = rw::Image::create(2, 2, 32);
    rw::Raster *raster = nullptr;
    rw::Texture *texture = nullptr;
    if (image) {
        image->allocate();
        if (image->pixels) {
            const rw::RGBA pixels[] = {{242, 184, 53, 255}, {38, 186, 180, 255},
                                       {68, 104, 172, 255}, {250, 244, 214, 255}};
            for (int y = 0; y < 2; ++y)
                std::memcpy(image->pixels + y * image->stride, pixels + 2 * y, 2 * sizeof(rw::RGBA));
            raster = rw::Raster::createFromImage(image);
            if (raster)
                texture = rw::Texture::create(raster);
        }
        image->destroy();
    }

    if (atomic && geo && material && texture && frame) {
        const rw::V3d points[] = {{-1.5f, -0.9f, 2.0f}, {1.5f, -0.9f, 2.0f}, {0.0f, 0.7f, 2.0f}};
        const rw::TexCoords texCoords[] = {{0.0f, 1.0f}, {1.0f, 1.0f}, {0.5f, 0.0f}};
        std::copy_n(points, 3, geo->morphTargets[0].vertices);
        std::copy_n(texCoords, 3, geo->texCoords[0]);
        std::fill_n(geo->colors, 3, rw::RGBA{255, 255, 255, 255});
        material->setTexture(texture);
        const auto materialIndex = geo->matList.appendMaterial(material);
        geo->triangles[0] = {{0, 1, 2}, uint16_t(materialIndex)};
        geo->calculateBoundingSphere();
        geo->unlock();
        atomic->setGeometry(geo, 0);
        atomic->setFrame(frame);
    } else if (atomic) {
        atomic->destroy();
        atomic = nullptr;
    }
    if (geo)
        geo->destroy();
    if (material)
        material->destroy();
    if (texture)
        texture->destroy();
    else if (raster)
        raster->destroy();
    return atomic;
}

rw::Device nativeDevice = {
    -1.0f, 1.0f,
    BeginCamera,
    EndCamera,
    ClearCamera,
    ShowRaster,
    RenderRasterFast,
    SetState,
    GetState,
    DrawLine,
    DrawTriangle,
    DrawPrimitive,
    DrawIndexed,
    NativeIm3DTransform,
    NativeIm3DRenderPrimitive,
    NativeIm3DRenderIndexedPrimitive,
    NativeIm3DEnd,
    System,
};

}

VkExtent2D NativeRenderExtent()
{
    return context.renderExtent;
}

bool NativeRenderInverted()
{
    return CameraIsOffscreen(context.camera);
}

bool NativeGameRequested()
{
    const char *setting = std::getenv("VICECITYX_VULKAN");
    return setting && std::strcmp(setting, "1") == 0;
}

bool ConfigureNativeDevice()
{
    RegisterNativeRasterPlugin();
    return RegisterNativeWorldGeometryPlugin() && rw::Engine::setDeviceOverride(&nativeDevice);
}

bool StartNativeGraphics()
{
    if (!NativeDeviceActive())
        return false;
    InstallNativeRasterDriver();
    if (!OpenNativeWorld(*context.panel)) {
        Fail("could not initialize native world pipelines");
        return false;
    }
    if (!OpenNativeImmediate3D(*context.panel)) {
        Fail("could not initialize native Im3D pipelines");
        return false;
    }
    const char *shaderOverride = std::getenv("VICECITYX_VK_SHADER_DIR");
    const std::string shaderDir = shaderOverride && *shaderOverride ? shaderOverride : VICECITYX_VK_SHADER_DIR;
    const auto openImmediate = [&](std::unique_ptr<Immediate> &renderer, const char *shader, bool useDepth) {
        renderer = std::make_unique<Immediate>(*context.panel);
        const std::string prefix = shaderDir + "/" + shader;
        return renderer->Open((prefix + ".vert.spv").c_str(), (prefix + ".frag.spv").c_str(),
                              useDepth, {}, false, nullptr, true);
    };
    for (unsigned slot = 0; slot < context.panel->FrameSlotCount() && !context.failed; ++slot) {
        auto &frame = context.immediateFrames[slot];
        frame.immediate = std::make_unique<Immediate>(*context.panel);
        if (!frame.immediate->OpenPrimitives((shaderDir + "/im2d.vert.spv").c_str(),
                                               (shaderDir + "/im2d.frag.spv").c_str()) ||
            (NativeGameRequested() && (!openImmediate(frame.colorEffects[0], "vc-color-filter", false) ||
                                       !openImmediate(frame.colorEffects[1], "vc-contrast", false))))
            Fail("could not load the Im2D or color effect SPIR-V shaders");
        if (NativeGameRequested()) {
            frame.droplets = std::make_unique<Immediate>(*context.panel);
            if (!frame.droplets->OpenUV2((shaderDir + "/vc-drops.vert.spv").c_str(),
                                          (shaderDir + "/vc-drops.frag.spv").c_str()))
                Fail("could not load the screen droplets SPIR-V shaders");
        }
    }
    return !context.failed;
}

bool NativeDeviceActive()
{
    return context.panel && context.panel->Device();
}

bool NativeDeviceFailed()
{
    return context.failed;
}

void SetNativeGameplay(bool gameplay)
{
    SetNativeRasterTraceGameplay(gameplay);
    context.gameplay = gameplay;
    if (context.panel)
        context.panel->SetGameplay(gameplay);
}

void SetNativeColorEffect(NativeColorEffect effect, const float *first, const float *second)
{
    context.colorEffect = nullptr;
    if (effect == NativeColorEffect::None)
        return;
    const size_t index = effect == NativeColorEffect::OriginalFilter ? 0 : 1;
    context.colorEffect = context.immediateFrames[context.panel->FrameSlot()].colorEffects[index].get();
    if (!context.colorEffect || !first) {
        Fail("could not select the Vulkan color effect");
        return;
    }
    context.colorEffect->SetEffectParameters(first, second);
}

void DrawNativeScreenDroplets(const void *vertices, unsigned vertexCount, const unsigned short *indices,
                              unsigned indexCount, rw::Texture *mask, rw::Texture *scene)
{
    if (context.failed || !context.rendering || CameraIsOffscreen(context.camera))
        return;
    auto &droplets = context.immediateFrames[context.panel->FrameSlot()].droplets;
    if (!droplets)
        return;
    VkDescriptorImageInfo first{}, second{};
    bool alpha = false;
    if (!mask || !ResolveNativeRaster(mask->raster, Im2DSamplerState(), first, alpha) ||
        !ResolveNativeRaster(scene, second, alpha)) {
        Fail("could not resolve the screen droplets textures");
        return;
    }
    droplets->BeginDraws(context.panel->Commands());
    InvalidateNativeWorldDrawState();
    if (!droplets->DrawTexturedUV2(vertices, vertexCount, indices, indexCount, first, second)) {
        Fail("could not record the screen droplets");
        return;
    }
    ++context.dropletDraws;
}

int RunNativeDeviceProbe(rw::EngineOpenParams &parameters)
{
    if (!rw::Engine::init())
        return 1;
    rw::registerSkinPlugin();
    rw::registerHAnimPlugin();
    rw::registerMatFXPlugin();
    const bool opened = ConfigureNativeDevice() && rw::Engine::open(&parameters);
    const bool started = opened && rw::Engine::start();
    if (started && StartNativeGraphics()) {
        rw::Frame *frame = rw::Frame::create();
        rw::Atomic *atomic = CreateProbeAtomic(frame);
        rw::Camera *camera = CreateProbeCamera(frame, context.panel->Extent(), rw::Raster::CAMERA);
        rw::Camera *offscreen = CreateProbeCamera(frame, {64, 64}, rw::Raster::CAMERATEXTURE);
        const bool testColorEffects = NativeGameRequested();
        auto *capture = testColorEffects ? rw::Raster::create(1024, 512, 32, rw::Raster::CAMERATEXTURE) : nullptr;
        auto *captureTexture = capture ? rw::Texture::create(capture) : nullptr;
        if (!frame || !atomic || !camera || !offscreen || (testColorEffects && !captureTexture))
            Fail("could not initialize the probe camera rasters");
        rw::gl3::Im2DVertex vertices[3]{};
        constexpr float x[] = {320.0f, 450.0f, 190.0f};
        constexpr float y[] = {100.0f, 360.0f, 360.0f};
        for (unsigned i = 0; i < 3; ++i) {
            vertices[i].x = x[i];
            vertices[i].y = y[i];
            vertices[i].w = 1.0f;
            vertices[i].r = 40;
            vertices[i].g = 195;
            vertices[i].b = 220;
            vertices[i].a = 255;
            vertices[i].u = i == 1 ? 1.0f : 0.0f;
            vertices[i].v = i == 0 ? 0.0f : 1.0f;
        }
        uint16_t indices[] = {0, 1, 2};
        SDL_GameController *controller = nullptr;
        for (int i = 0; i < SDL_NumJoysticks() && !controller; ++i)
            if (SDL_IsGameController(i))
                controller = SDL_GameControllerOpen(i);
        for (unsigned i = 0; i < ProbeFrameCount && !context.failed; ++i) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT)
                    Fail("probe interrupted");
                else if (event.type == SDL_CONTROLLERBUTTONDOWN)
                    std::printf("SDL controller button %u\n", unsigned(event.cbutton.button));
            }
            rw::RGBA offscreenColor{132, 200, 190, 255};
            offscreen->clear(&offscreenColor, rw::Camera::CLEARIMAGE | rw::Camera::CLEARZ);
            offscreen->beginUpdate();
            if (!context.failed)
                atomic->render();
            offscreen->endUpdate();
            rw::RGBA background{uint8_t(i * 2), 38, 56, 255};
            camera->clear(&background, rw::Camera::CLEARIMAGE | rw::Camera::CLEARZ);
            camera->beginUpdate();
            if (!context.failed) {
                atomic->render();
                rw::gl3::Im3DVertex sprite[] = {
                    {{-0.55f, 0.35f, 1.6f}, 210, 96, 10, 255, 0, 0},
                    {{-0.52f, 0.55f, 1.6f}, 210, 96, 10, 255, 0, 0},
                    {{-0.23f, 0.53f, 1.6f}, 210, 96, 10, 255, 0, 0},
                };
                rw::im3d::Transform(sprite, 3, nullptr, rw::im3d::EVERYTHING | rw::im3d::ALLOPAQUE);
                rw::im3d::RenderPrimitive(rw::PRIMTYPETRILIST);
                rw::im3d::End();
            }
            if (i == 0 && !context.failed) {
                rw::im2d::RenderLine(vertices, 3, 0, 1);
                rw::im2d::RenderTriangle(vertices, 3, 0, 1, 2);
                rw::im2d::RenderPrimitive(rw::PRIMTYPELINELIST, vertices, 2);
                rw::im2d::RenderPrimitive(rw::PRIMTYPEPOLYLINE, vertices, 3);
                rw::im2d::RenderPrimitive(rw::PRIMTYPEPOINTLIST, vertices, 3);
                rw::im2d::RenderPrimitive(rw::PRIMTYPETRILIST, vertices, 3);
                rw::im2d::RenderIndexedPrimitive(rw::PRIMTYPETRISTRIP, vertices, 3, indices, 3);
                rw::im2d::RenderIndexedPrimitive(rw::PRIMTYPETRIFAN, vertices, 3, indices, 3);
            }
            if (!context.failed && capture && (i & 1)) {
                rw::Raster::pushContext(capture);
                const bool copied = camera->frameBuffer->renderFast(0, 0);
                rw::Raster::popContext();
                if (!copied) {
                    Fail("could not copy the Vulkan frame for the color effect probe");
                } else {
                    SetState(rw::TEXTURERASTER, capture);
                    const float tint[] = {0.8f, 0.7f, 1.0f, 0.4f};
                    const float add[] = {0.08f, 0.12f, 0.04f, 0.0f};
                    const float mult[] = {1.05f, 0.95f, 1.1f, 0.0f};
                    if (i & 2)
                        SetNativeColorEffect(NativeColorEffect::OriginalFilter, tint);
                    else
                        SetNativeColorEffect(NativeColorEffect::MobileContrast, add, mult);
                }
            } else if (!context.failed && (i & 1)) {
                SetState(rw::TEXTURERASTER, offscreen->frameBuffer);
            }
            rw::im2d::RenderIndexedPrimitive(rw::PRIMTYPETRILIST, vertices, 3, indices, 3);
            SetNativeColorEffect(NativeColorEffect::None);
            if (!context.failed && captureTexture && (i & 1)) {
                const ImmediateVertexUV2 droplets[] = {
                    {{260.0f, 250.0f, 0.0f, 1.0f, 255, 255, 255, 195, 0.0f, 0.0f}, 0.2f, 0.3f},
                    {{300.0f, 320.0f, 0.0f, 1.0f, 255, 255, 255, 195, 0.5f, 1.0f}, 0.4f, 0.5f},
                    {{220.0f, 320.0f, 0.0f, 1.0f, 255, 255, 255, 195, 1.0f, 0.0f}, 0.2f, 0.5f},
                };
                DrawNativeScreenDroplets(droplets, 3, indices, 3,
                    atomic->geometry->matList.materials[0]->texture, captureTexture);
            }
            SetState(rw::TEXTURERASTER, nullptr);
            camera->endUpdate();
            camera->showRaster(0);
        }
        const auto counts = GetNativeWorldProbeStats();
        std::printf("Live RenderWare Vulkan draw counters: mesh=%u textured=%u im2d-textured=%u im3d=%u color-effect=%u drops=%u\n",
                    unsigned(counts.meshDraws), unsigned(counts.texturedDraws), context.texturedIm2D,
                    unsigned(counts.immediate3DDraws), context.colorEffectDraws, context.dropletDraws);
        if (!context.failed && (counts.meshDraws == 0 || counts.texturedDraws == 0 ||
            context.texturedIm2D == 0 || counts.immediate3DDraws == 0 ||
            (testColorEffects && (context.colorEffectDraws != ProbeFrameCount / 2 ||
                                 context.dropletDraws != ProbeFrameCount / 2))))
            Fail("the final frame missed required world or immediate draws");
        vkDeviceWaitIdle(context.panel->Device());
        if (controller)
            SDL_GameControllerClose(controller);
        if (atomic)
            atomic->destroy();
        if (captureTexture)
            captureTexture->destroy();
        else if (capture)
            capture->destroy();
        DestroyProbeCamera(offscreen);
        DestroyProbeCamera(camera);
        if (frame)
            frame->destroy();
    }
    if (started)
        rw::Engine::stop();
    if (opened)
        rw::Engine::close();
    rw::Engine::setDeviceOverride(nullptr);
    rw::Engine::term();
    std::printf("Live RenderWare Vulkan device presented %u frames\n", context.presented);
    return context.presented == ProbeFrameCount && !context.failed ? 0 : 1;
}

}
#endif
