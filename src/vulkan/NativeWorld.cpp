#include "NativeWorld.h"

#ifdef RE3_NATIVE_VULKAN
#include "common.h"
#include "Lights.h"
#include "custompipes.h"
#include "NativeMatFx.h"
#include "NativeMeshArena.h"
#include "NativePipelineProfile.h"
#include "NativeRaster.h"
#include "NativeRenderTarget.h"
#include "NativeSkinPose.h"
#include "NativeWorldTrace.h"
#include "Panel.h"
#include "PipelineCache.h"
#include "Texture.h"
#include "WorldPipeline.h"
#include "WorldUniformBuffer.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace re3::vulkan {
namespace {

constexpr uint32_t DrawCapacity = 8192;
constexpr uint32_t SkinDrawCapacity = 1024;
constexpr VkDeviceSize MeshCapacity = 32 * 1024 * 1024;
constexpr size_t PackedCapacity = 16 * 1024 * 1024;
constexpr size_t PackedEntryLimit = 2048;
constexpr size_t PackedGeometryLimit = 1024 * 1024;
constexpr VkDeviceSize ResidentCapacity = 16 * 1024 * 1024;
enum Shader {
    Default, LocalLights, Vehicle, Skin, SkinLocalLights, LightmappedWorld, Rim, RimSkin, Gloss, Immediate3D,
    Environment, EnvironmentLocalLights, BaseShaderCount, ShaderCount = BaseShaderCount * 2
};

Shader ShaderForAlphaTest(Shader shader, WorldAlphaTest test)
{
    return test == WorldAlphaTest::Always ? Shader(shader + BaseShaderCount) : shader;
}

struct MeshDraw {
    VkDeviceSize vertexOffset;
    VkDeviceSize indexOffset;
    uint32_t count;
    rw::Material *material;
    bool alpha;
    std::vector<uint8_t> palette;
};

struct GeometryDraw {
    std::vector<MeshDraw> meshes;
    VkBuffer buffer = VK_NULL_HANDLE;
};

struct PackedGeometry {
    std::vector<unsigned char> bytes;
    std::shared_ptr<const NativeMeshArena::Block> resident;
    GeometryDraw draw;
    std::list<rw::Geometry *>::iterator age;
    unsigned meshSerial;
    size_t accountedBytes;
};

using ImageBinding = std::pair<VkImageView, VkSampler>;
using PipelineKey = std::tuple<Shader, VkFormat, VkFormat, VkFrontFace, VkPrimitiveTopology, VkCullModeFlags,
                               bool, bool, bool, VkBlendFactor, VkBlendFactor>;

struct WorldFrame {
    explicit WorldFrame(VkDevice device) : device(device) {}
    ~WorldFrame();
    bool Open(VkPhysicalDevice physical);

    VkDevice device;
    WorldUniformBuffer uniforms;
    WorldUniformBuffer skinUniforms;
    VkDescriptorPool pool{};
    NativeMeshBuffer mesh;
    VkDeviceSize usedMeshBytes = 0;
    std::unordered_map<rw::Geometry *, GeometryDraw> geometryThisFrame;
    std::vector<std::shared_ptr<const NativeMeshArena::Block>> residentUses;
    std::map<std::tuple<ImageBinding, ImageBinding, bool>, VkDescriptorSet> descriptors;
    std::vector<VkDescriptorSet> descriptorSets;
};

struct NativeWorld {
    explicit NativeWorld(Panel &panel) : panel(panel) {}
    ~NativeWorld();
    bool Open();
    void BeginFrame();
    void SetCamera(rw::Camera *activeCamera);
    void SetCameraUniforms(WorldUniforms &out) const;
    void InvalidateDrawState();
    void ApplyViewport(VkCommandBuffer commands, bool inverted);
    void BindPipeline(VkCommandBuffer commands, VkPipeline pipeline);
    void PrewarmPipelines();
    void StorePipelines() const;
    void Draw(rw::Atomic &atomic);
    bool UploadGeometry(rw::Geometry &geometry, GeometryDraw &output);
    void ForgetGeometry(rw::Geometry *geometry);
    void ForgetPackedGeometry(rw::Geometry *geometry);
    bool Stage(const void *source, VkDeviceSize bytes, VkDeviceSize &offset);
    bool DrawImmediate(rw::Camera &camera, const std::array<float, 16> &transform, VkPrimitiveTopology topology,
                       VkDeviceSize vertexOffset, uint32_t vertexCount, const uint16_t *indices, uint32_t indexCount);
    VkDescriptorSet Descriptor(const VkDescriptorImageInfo &base, const VkDescriptorImageInfo &effect, bool skinned);
    VkPipeline Pipeline(Shader shader, const WorldPipelineState &state);
    template <typename... Args> bool ResolveTexture(Args &&...args)
    {
        NativeWorldTrace::Scope time(trace, NativeWorldTrace::Texture);
        return ResolveNativeRaster(std::forward<Args>(args)...);
    }

    Panel &panel;
    rw::Camera *camera = nullptr;
    std::array<float, 16> cameraView{}, cameraProjection{};
    std::array<float, 4> cameraFog{};
    bool viewportReady = false;
    VkPipeline boundPipeline = VK_NULL_HANDLE;
    NativeWorldProbeStats stats;
    NativeWorldTrace trace;
    Texture white;
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    VkPipelineCache cache{};
    VkShaderModule shaders[ShaderCount][2]{};
    std::unique_ptr<NativeMeshArena> residentArena;
    std::vector<std::unique_ptr<WorldFrame>> frames;
    WorldFrame *frame = nullptr;
    std::map<PipelineKey, VkPipeline> pipelines;
    std::unordered_map<rw::Geometry *, PackedGeometry> packedGeometry;
    std::list<rw::Geometry *> packedAge;
    size_t packedBytes = 0;
    std::string profilePath;
    size_t warmedPipelines = 0;
};

std::unique_ptr<NativeWorld> world;

void *DestroyNativeGeometry(void *object, rw::int32, rw::int32)
{
    if (world)
        world->ForgetGeometry(static_cast<rw::Geometry *>(object));
    return object;
}

std::array<float, 4> Color(const rw::RGBA &color)
{
    constexpr float byte = 1.0f / 255.0f;
    return {color.red * byte, color.green * byte, color.blue * byte, color.alpha * byte};
}

std::array<float, 4> Color(const rw::RGBAf &color)
{
    return {color.red, color.green, color.blue, color.alpha};
}

std::array<float, 4> Vector(const rw::V3d &xyz, float w = 0.0f)
{
    return {xyz.x, xyz.y, xyz.z, w};
}

void NativeWorld::SetCamera(rw::Camera *activeCamera)
{
    InvalidateDrawState();
    camera = activeCamera && activeCamera->getFrame() ? activeCamera : nullptr;
    if (!camera)
        return;
    const auto &rwCamera = *camera;
    rw::Matrix inverse;
    rw::Matrix::invert(&inverse, camera->getFrame()->getLTM());
    cameraView = PackNativeMatrix(inverse, -1.0f);
    auto &projection = cameraProjection;
    projection.fill(0.0f);
    projection[0] = 1.0f / rwCamera.viewWindow.x;
    projection[5] = 1.0f / rwCamera.viewWindow.y;
    projection[8] = rwCamera.viewOffset.x * projection[0];
    projection[9] = rwCamera.viewOffset.y * projection[5];
    projection[12] = -projection[8];
    projection[13] = -projection[9];
    const float depth = 1.0f / (rwCamera.farPlane - rwCamera.nearPlane);
    if (rwCamera.projection == rw::Camera::PERSPECTIVE) {
        projection[10] = (rwCamera.farPlane + rwCamera.nearPlane) * depth;
        projection[11] = 1.0f;
        projection[14] = -2.0f * rwCamera.nearPlane * rwCamera.farPlane * depth;
    } else {
        projection[10] = 2.0f * depth;
        projection[14] = -(rwCamera.farPlane + rwCamera.nearPlane) * depth;
        projection[15] = 1.0f;
    }
    const float fogSpan = rwCamera.fogPlane - rwCamera.farPlane;
    cameraFog = {rwCamera.fogPlane, rwCamera.farPlane, fogSpan == 0.0f ? 0.0f : 1.0f / fogSpan, 0.0f};
}

void NativeWorld::SetCameraUniforms(WorldUniforms &out) const
{
    out.view = cameraView;
    out.projection = cameraProjection;
    out.fog = cameraFog;
    out.fog[3] = rw::GetRenderState(rw::FOGENABLE) ? 0.0f : 1.0f;
    const auto fog = rw::GetRenderState(rw::FOGCOLOR);
    out.fogColor = Color(rw::RGBA{uint8_t(fog), uint8_t(fog >> 8), uint8_t(fog >> 16), uint8_t(fog >> 24)});
}

bool LightUniforms(WorldUniforms &out, rw::Atomic &atomic)
{
    if (!rw::engine->currentWorld || !(atomic.geometry->flags & rw::Geometry::LIGHT))
        return false;
    rw::Light *directionals[8]{}, *locals[8]{};
    rw::WorldLights lighting{0, {}, 8, directionals, 8, locals};
    rw::engine->currentWorld->enumerateLights(&atomic, &lighting);
    out.ambient = Color(lighting.ambient);
    if (!(atomic.geometry->flags & rw::Geometry::NORMALS))
        return false;
    size_t count = 0;
    for (int i = 0; i < lighting.numDirectionals && count < out.lightParams.size(); ++i, ++count) {
        auto &light = *directionals[i];
        out.lightParams[count][0] = 1.0f;
        out.lightDirection[count] = Vector(light.getFrame()->getLTM()->at);
        out.lightColor[count] = Color(light.color);
    }
    bool hasLocal = false;
    for (int i = 0; i < lighting.numLocals && count < out.lightParams.size(); ++i) {
        auto &light = *locals[i];
        const auto type = light.getType();
        if (type != rw::Light::POINT && type != rw::Light::SPOT && type != rw::Light::SOFTSPOT)
            continue;
        const auto &matrix = *light.getFrame()->getLTM();
        out.lightParams[count] = {type == rw::Light::POINT ? 2.0f : 3.0f, light.radius,
                                  light.minusCosAngle, type == rw::Light::SOFTSPOT ? 0.0f : 1.0f};
        out.lightPosition[count] = Vector(matrix.pos);
        out.lightDirection[count] = Vector(matrix.at);
        out.lightColor[count++] = Color(light.color);
        hasLocal = true;
    }
    return hasLocal;
}

VkBlendFactor Blend(uint32_t state, VkBlendFactor fallback)
{
    static constexpr VkBlendFactor factors[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE
    };
    return state >= rw::BLENDZERO && state <= rw::BLENDSRCALPHASAT ? factors[state - rw::BLENDZERO] : fallback;
}

WorldAlphaTest AlphaTest(uint32_t state)
{
    switch (state) {
    case rw::ALPHAGREATEREQUAL: return WorldAlphaTest::GreaterEqual;
    case rw::ALPHALESS: return WorldAlphaTest::Less;
    default: return WorldAlphaTest::Always;
    }
}

VkPipelineVertexInputStateCreateInfo Immediate3DInput()
{
    using Vertex = rw::gl3::Im3DVertex;
    static constexpr VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    static constexpr VkVertexInputAttributeDescription attributes[] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, r)},
        {5, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, u)}
    };
    VkPipelineVertexInputStateCreateInfo state{};
    state.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    state.vertexBindingDescriptionCount = 1;
    state.pVertexBindingDescriptions = &binding;
    state.vertexAttributeDescriptionCount = 3;
    state.pVertexAttributeDescriptions = attributes;
    return state;
}

void NativeWorld::InvalidateDrawState()
{
    viewportReady = false;
    boundPipeline = VK_NULL_HANDLE;
}

void NativeWorld::ApplyViewport(VkCommandBuffer commands, bool inverted)
{
    if (viewportReady)
        return;
    const auto extent = NativeRenderExtent();
    const float height = float(extent.height);
    const VkViewport viewport{0.0f, inverted ? height : 0.0f, float(extent.width),
                              inverted ? -height : height, 0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(commands, 0, 1, &viewport);
    vkCmdSetScissor(commands, 0, 1, &scissor);
    viewportReady = true;
}

void NativeWorld::BindPipeline(VkCommandBuffer commands, VkPipeline pipeline)
{
    if (boundPipeline == pipeline)
        return;
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    boundPipeline = pipeline;
}

VkShaderModule LoadModule(VkDevice device, const std::string &filename)
{
    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size <= 0 || size % sizeof(uint32_t))
        return VK_NULL_HANDLE;
    std::vector<uint32_t> data(size / sizeof(uint32_t));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(data.data()), size))
        return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = size;
    info.pCode = data.data();
    VkShaderModule module{};
    if (vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return module;
}

bool WorldFrame::Open(VkPhysicalDevice physical)
{
    if (uniforms.Open(physical, device, DrawCapacity, sizeof(VehicleUniforms)) != VK_SUCCESS ||
        skinUniforms.Open(physical, device, SkinDrawCapacity, sizeof(RimSkinUniforms)) != VK_SUCCESS)
        return false;
    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, DrawCapacity},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, DrawCapacity * 2}
    };
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = DrawCapacity;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS)
        return false;
    return mesh.Open(physical, device, MeshCapacity);
}

WorldFrame::~WorldFrame()
{
    vkDestroyDescriptorPool(device, pool, nullptr);
}

bool NativeWorld::Open()
{
    const auto device = panel.Device();
    const auto physical = panel.PhysicalDevice();
    if (CreateWorldSetLayout(device, 2, &setLayout) != VK_SUCCESS)
        return false;
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &setLayout;
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout) != VK_SUCCESS)
        return false;
    cache = SharedPipelineCache::Get().Handle(device, physical);
    if (!cache)
        return false;
    const char *directory = std::getenv("VICECITYX_VK_SHADER_DIR");
    const std::string root = directory && *directory ? directory : VICECITYX_VK_SHADER_DIR;
    static constexpr const char *names[] = {"default", "default-local-lights", "vc-vehicle", "skin",
                                            "skin-local-lights", "vc-world", "vc-rim", "vc-rim-skin",
                                            "vc-gloss", "im3d", "material-envmap", "material-envmap-local-lights"};
    static_assert(std::size(names) == BaseShaderCount);
    for (size_t i = 0; i < ShaderCount; ++i) {
        const auto stem = root + "/" + names[i % BaseShaderCount] + (i < BaseShaderCount ? "" : "-no-alpha-test");
        shaders[i][0] = LoadModule(device, stem + ".vert.spv");
        shaders[i][1] = LoadModule(device, stem + ".frag.spv");
        if (!shaders[i][0] || !shaders[i][1])
            return false;
    }
    frames.reserve(panel.FrameSlotCount());
    for (unsigned i = 0; i < panel.FrameSlotCount(); ++i) {
        auto slot = std::make_unique<WorldFrame>(device);
        if (!slot->Open(physical))
            return false;
        frames.push_back(std::move(slot));
    }
    const char *staticGeometry = std::getenv("VICECITYX_VK_STATIC_GEOMETRY");
    if (staticGeometry && std::strcmp(staticGeometry, "1") == 0) {
        auto arena = std::make_unique<NativeMeshArena>();
        if (arena->Open(physical, device, ResidentCapacity))
            residentArena = std::move(arena);
    }

    VkCommandPool commandPool{};
    VkCommandPoolCreateInfo commands{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    commands.queueFamilyIndex = panel.QueueFamily();
    if (vkCreateCommandPool(device, &commands, nullptr, &commandPool) != VK_SUCCESS)
        return false;
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = commandPool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer command{};
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    TextureStaging staging;
    const uint8_t pixel[] = {255, 255, 255, 255};
    TextureSource source;
    source.extent = {1, 1};
    source.levels.push_back({pixel, sizeof(pixel), 0});
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    const bool uploaded = vkAllocateCommandBuffers(device, &allocate, &command) == VK_SUCCESS &&
        vkBeginCommandBuffer(command, &begin) == VK_SUCCESS &&
        white.Upload(physical, device, command, source, staging) == VK_SUCCESS &&
        vkEndCommandBuffer(command) == VK_SUCCESS &&
        vkQueueSubmit(panel.Queue(), 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS &&
        vkQueueWaitIdle(panel.Queue()) == VK_SUCCESS;
    vkDestroyCommandPool(device, commandPool, nullptr);
    if (uploaded) {
        PrewarmPipelines();
        trace.Open();
    }
    return uploaded;
}

NativeWorld::~NativeWorld()
{
    const auto device = panel.Device();
    vkDeviceWaitIdle(device);
    StorePipelines();
    for (const auto &entry : pipelines)
        vkDestroyPipeline(device, entry.second, nullptr);
    for (const auto &pair : shaders)
        for (const auto module : pair)
            vkDestroyShaderModule(device, module, nullptr);
    SharedPipelineCache::Get().Save();
    SharedPipelineCache::Get().Close();
    vkDestroyPipelineLayout(device, layout, nullptr);
    frames.clear();
    vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
}

void NativeWorld::PrewarmPipelines()
{
    const char *path = std::getenv("VICECITYX_VK_WORLD_PIPELINES");
    if (!path || !*path)
        return;
    profilePath = path;
    for (const auto &key : LoadNativePipelineProfile(profilePath)) {
        if (key[0] >= ShaderCount || key[1] != unsigned(panel.Format()) || key[2] != unsigned(panel.DepthFormat()) ||
            key[3] > VK_FRONT_FACE_CLOCKWISE || key[4] > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN ||
            key[5] > VK_CULL_MODE_FRONT_AND_BACK || key[6] > 1 || key[7] > 1 || key[8] > 1 ||
            key[9] > VK_BLEND_FACTOR_SRC_ALPHA_SATURATE || key[10] > VK_BLEND_FACTOR_SRC_ALPHA_SATURATE ||
            !shaders[key[0]][0] || !shaders[key[0]][1])
            continue;
        WorldPipelineState state;
        state.colorFormat = panel.Format();
        state.depthFormat = panel.DepthFormat();
        state.frontFace = VkFrontFace(key[3]);
        state.topology = VkPrimitiveTopology(key[4]);
        state.cullMode = key[5];
        state.depthTest = key[6];
        state.depthWrite = key[7];
        state.blend = key[8];
        state.source = VkBlendFactor(key[9]);
        state.destination = VkBlendFactor(key[10]);
        Pipeline(Shader(key[0]), state);
    }
    warmedPipelines = pipelines.size();
    if (warmedPipelines)
        std::fprintf(stderr, "Native Vulkan world: prewarmed %zu pipelines\n", warmedPipelines);
}

void NativeWorld::StorePipelines() const
{
    if (profilePath.empty() || pipelines.size() == warmedPipelines)
        return;
    std::vector<NativePipelineRecord> profile;
    profile.reserve(std::min(pipelines.size(), NativePipelineRecordLimit));
    for (const auto &entry : pipelines) {
        if (profile.size() == NativePipelineRecordLimit)
            break;
        std::apply([&](auto... state) {
            profile.push_back({unsigned(state)...});
        }, entry.first);
    }
    if (!SaveNativePipelineProfile(profilePath, profile))
        std::fprintf(stderr, "Native Vulkan world: couldn't save pipeline profile '%s'\n", profilePath.c_str());
}

void NativeWorld::BeginFrame()
{
    stats = {};
    trace.BeginFrame();
    InvalidateDrawState();
    frame = frames[panel.FrameSlot()].get();
    frame->uniforms.Reset();
    frame->skinUniforms.Reset();
    frame->geometryThisFrame.clear();
    // A cache eviction or RenderWare destruction can leave this frame as
    // the final owner. Unpin only after Panel has waited this slot's fence.
    frame->residentUses.clear();
    // Panel::BeginFrame has retired this slot. Keep its pool allocations,
    // but rewrite each set on its first use with this frame's resources.
    frame->descriptors.clear();
    frame->usedMeshBytes = 0;
}

bool NativeWorld::Stage(const void *source, VkDeviceSize bytes, VkDeviceSize &offset)
{
    if (!frame)
        return false;
    offset = (frame->usedMeshBytes + 3) & ~VkDeviceSize(3);
    if (offset > MeshCapacity || bytes > MeshCapacity - offset)
        return false;
    std::memcpy(frame->mesh.Data() + offset, source, bytes);
    frame->usedMeshBytes = offset + bytes;
    return true;
}

void NativeWorld::ForgetPackedGeometry(rw::Geometry *geometry)
{
    const auto found = packedGeometry.find(geometry);
    if (found == packedGeometry.end())
        return;
    packedBytes -= found->second.accountedBytes;
    packedAge.erase(found->second.age);
    packedGeometry.erase(found);
}

void NativeWorld::ForgetGeometry(rw::Geometry *geometry)
{
    ForgetPackedGeometry(geometry);
    for (const auto &slot : frames)
        slot->geometryThisFrame.erase(geometry);
}

bool NativeWorld::UploadGeometry(rw::Geometry &geometry, GeometryDraw &output)
{
    NativeWorldTrace::Scope time(trace, NativeWorldTrace::Geometry);
    if (geometry.flags & rw::Geometry::NATIVE || geometry.numVertices <= 0 ||
        !geometry.morphTargets || !geometry.morphTargets[0].vertices)
        return false;
    if (!geometry.meshHeader)
        geometry.buildMeshes();
    if (!geometry.meshHeader)
        return false;
    const auto &header = *geometry.meshHeader;
    const bool dirty = geometry.lockedSinceInst != 0;
    const auto packed = packedGeometry.find(&geometry);
    if (packed != packedGeometry.end()) {
        auto &entry = packed->second;
        if (!dirty && entry.meshSerial == header.serialNum) {
            VkDeviceSize base{};
            if (entry.resident) {
                base = entry.resident->offset;
                frame->residentUses.push_back(entry.resident);
            } else if (!Stage(entry.bytes.data(), entry.bytes.size(), base)) {
                return false;
            }
            packedAge.splice(packedAge.end(), packedAge, entry.age);
            output = entry.draw;
            output.buffer = entry.resident ? residentArena->Handle() : frame->mesh.Handle();
            for (auto &mesh : output.meshes) {
                mesh.vertexOffset += base;
                mesh.indexOffset += base;
            }
            trace.PackedHit(entry.resident != nullptr);
            return true;
        }
        ForgetPackedGeometry(&geometry);
    }
    const auto *skin = rw::Skin::get(&geometry);
    const bool skinned = skin && skin->numBones > 0 && skin->numBones <= 256 && skin->weights && skin->indices;
    const bool split = skinned && skin->numBones > 64;
    auto offset = (frame->usedMeshBytes + 3) & ~VkDeviceSize(3);
    if (offset > MeshCapacity)
        return false;
    const auto base = offset;
    auto *meshData = frame->mesh.Data();
    output.buffer = frame->mesh.Handle();
    const auto &morph = geometry.morphTargets[0];
    const auto baseVertex = [&](uint32_t i) {
        WorldVertex value;
        std::memcpy(value.position, &morph.vertices[i], sizeof(value.position));
        if (morph.normals)
            std::memcpy(value.normal, &morph.normals[i], sizeof(value.normal));
        if (geometry.colors)
            std::memcpy(value.color, &geometry.colors[i], sizeof(value.color));
        if (geometry.numTexCoordSets > 0)
            std::memcpy(value.uv, &geometry.texCoords[0][i], sizeof(value.uv));
        if (geometry.numTexCoordSets > 1)
            std::memcpy(value.secondaryUv, &geometry.texCoords[1][i], sizeof(value.secondaryUv));
        return value;
    };
    const auto skinVertex = [&](uint32_t i, const uint8_t *remap) {
        SkinVertex value;
        value.base = baseVertex(i);
        for (unsigned j = 0; j < 4; ++j) {
            const auto bone = skin->indices[4 * i + j];
            value.weights[j] = bone < skin->numBones ? skin->weights[4 * i + j] : 0.0f;
            value.boneIndices[j] = value.weights[j] == 0.0f ? 0.0f : remap ? remap[bone] : bone;
        }
        return value;
    };
    const auto sharedVertices = offset;
    if (!split) {
        const auto bytes = geometry.numVertices * (skinned ? sizeof(SkinVertex) : sizeof(WorldVertex));
        if (bytes > MeshCapacity - offset)
            return false;
        for (int i = 0; i < geometry.numVertices; ++i) {
            if (skinned) {
                const auto value = skinVertex(i, nullptr);
                std::memcpy(meshData + offset, &value, sizeof(value));
                offset += sizeof(value);
            } else {
                const auto value = baseVertex(i);
                std::memcpy(meshData + offset, &value, sizeof(value));
                offset += sizeof(value);
            }
        }
    }
    const auto *mesh = geometry.meshHeader->getMeshes();
    for (unsigned i = 0; i < header.numMeshes; ++i, ++mesh) {
        if (!mesh->numIndices || !mesh->indices)
            continue;
        const auto bytes = sizeof(uint16_t) * mesh->numIndices;
        bool alpha = false;
        std::array<uint8_t, 256> remap;
        remap.fill(255);
        std::vector<uint8_t> palette;
        for (uint32_t j = 0; j < mesh->numIndices; ++j) {
            const uint16_t index = mesh->indices[j];
            if (index >= geometry.numVertices)
                return false;
            alpha |= geometry.colors && geometry.colors[index].alpha != 255;
            // CPU geometry in librw uses global skin indices, including after
            // native uninstancing. Build the shader's compact palette per mesh.
            if (split) {
                for (unsigned k = 0; k < 4; ++k) {
                    const auto bone = skin->indices[4 * index + k];
                    if (skin->weights[4 * index + k] == 0.0f || bone >= skin->numBones || remap[bone] != 255)
                        continue;
                    remap[bone] = palette.size();
                    palette.push_back(bone);
                }
            }
        }
        if (palette.size() > 64)
            continue;
        auto vertexOffset = sharedVertices;
        if (split) {
            offset = (offset + 3) & ~VkDeviceSize(3);
            const auto vertexBytes = sizeof(SkinVertex) * geometry.numVertices;
            if (offset > MeshCapacity || vertexBytes > MeshCapacity - offset)
                return false;
            vertexOffset = offset;
            for (uint32_t j = 0; j < mesh->numIndices; ++j) {
                const auto index = mesh->indices[j];
                const auto value = skinVertex(index, remap.data());
                std::memcpy(meshData + vertexOffset + index * sizeof(value), &value, sizeof(value));
            }
            offset += vertexBytes;
        }
        if (bytes > MeshCapacity - offset)
            return false;
        std::memcpy(meshData + offset, mesh->indices, bytes);
        output.meshes.push_back({vertexOffset, offset, mesh->numIndices, mesh->material, alpha, std::move(palette)});
        offset += bytes;
    }
    frame->usedMeshBytes = offset;
    geometry.lockedSinceInst = 0;
    // Frequently edited geometry uses the normal frame staging path. Cache
    // only complete, compact layouts and keep residency independent of GPU use.
    const auto bytes = size_t(offset - base);
    const auto cost = bytes + output.meshes.size() * sizeof(MeshDraw);
    if (!dirty && !split && bytes && cost <= PackedGeometryLimit) {
        while (packedBytes > PackedCapacity - cost || packedGeometry.size() >= PackedEntryLimit)
            ForgetPackedGeometry(packedAge.front());
        packedAge.push_back(&geometry);
        PackedGeometry entry;
        entry.age = std::prev(packedAge.end());
        entry.meshSerial = header.serialNum;
        entry.accountedBytes = cost;
        if (residentArena)
            entry.resident = residentArena->Store(meshData + base, bytes);
        if (!entry.resident)
            entry.bytes.assign(meshData + base, meshData + offset);
        entry.draw = output;
        for (auto &mesh : entry.draw.meshes) {
            mesh.vertexOffset -= base;
            mesh.indexOffset -= base;
        }
        packedGeometry.emplace(&geometry, std::move(entry));
        packedBytes += cost;
    }
    return true;
}

VkDescriptorSet NativeWorld::Descriptor(const VkDescriptorImageInfo &base, const VkDescriptorImageInfo &effect, bool skinned)
{
    NativeWorldTrace::Scope time(trace, NativeWorldTrace::Descriptor);
    const auto key = std::make_tuple(ImageBinding{base.imageView, base.sampler},
                                    ImageBinding{effect.imageView, effect.sampler}, skinned);
    auto it = frame->descriptors.find(key);
    if (it != frame->descriptors.end())
        return it->second;
    const auto device = panel.Device();
    const auto slot = frame->descriptors.size();
    if (slot == frame->descriptorSets.size()) {
        VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocation.descriptorPool = frame->pool;
        allocation.descriptorSetCount = 1;
        allocation.pSetLayouts = &setLayout;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(device, &allocation, &set) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        frame->descriptorSets.push_back(set);
    }
    const auto result = frame->descriptorSets[slot];
    auto buffer = (skinned ? frame->skinUniforms : frame->uniforms).Descriptor();
    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = result;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC :
                                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }
    writes[0].pBufferInfo = &buffer;
    writes[1].pImageInfo = &base;
    writes[2].pImageInfo = &effect;
    vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
    frame->descriptors.emplace(key, result);
    return result;
}

VkPipeline NativeWorld::Pipeline(Shader shader, const WorldPipelineState &state)
{
    NativeWorldTrace::Scope time(trace, NativeWorldTrace::Pipeline);
    const PipelineKey key{shader, state.colorFormat, state.depthFormat, state.frontFace, state.topology, state.cullMode,
                          state.depthTest, state.depthWrite, state.blend, state.source, state.destination};
    const auto existing = pipelines.find(key);
    if (existing != pipelines.end())
        return existing->second;
    VkPipeline pipeline{};
    const auto base = Shader(shader % BaseShaderCount);
    const auto input = base == Immediate3D ? Immediate3DInput() :
        WorldVertexInput(base == Skin || base == SkinLocalLights || base == RimSkin);
    if (CreateWorldPipeline(panel.Device(), cache, layout, shaders[shader][0], shaders[shader][1],
                            input, state, &pipeline) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    pipelines.emplace(key, pipeline);
    return pipeline;
}

bool NativeWorld::DrawImmediate(rw::Camera &camera, const std::array<float, 16> &transform,
    VkPrimitiveTopology topology, VkDeviceSize vertexOffset, uint32_t vertexCount,
    const uint16_t *indices, uint32_t indexCount)
{
    if (!frame || this->camera != &camera)
        return false;
    NativeWorldTrace::Scope time(trace, NativeWorldTrace::Immediate);
    auto image = white.Descriptor();
    bool textureAlpha = false;
    auto *texture = static_cast<rw::Raster *>(rw::GetRenderStatePtr(rw::TEXTURERASTER));
    if (texture) {
        const auto filter = rw::GetRenderState(rw::TEXTUREFILTER);
        const auto addressU = rw::GetRenderState(rw::TEXTUREADDRESSU);
        const auto addressV = rw::GetRenderState(rw::TEXTUREADDRESSV);
        ResolveTexture(texture, filter | (addressU << 8) | (addressV << 12), image, textureAlpha);
    }
    const auto set = Descriptor(image, white.Descriptor(), false);
    if (!set)
        return false;
    VkDeviceSize indexOffset{};
    if (indices && !Stage(indices, sizeof(*indices) * indexCount, indexOffset))
        return false;
    WorldUniforms data;
    SetCameraUniforms(data);
    data.world = transform;
    WorldPipelineState state;
    state.colorFormat = panel.Format();
    state.depthFormat = panel.DepthFormat();
    const bool inverted = NativeRenderInverted();
    state.frontFace = inverted ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    state.topology = topology;
    const auto cull = rw::GetRenderState(rw::CULLMODE);
    state.cullMode = cull == rw::CULLBACK ? VK_CULL_MODE_BACK_BIT :
                     cull == rw::CULLFRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    state.depthTest = rw::GetRenderState(rw::ZTESTENABLE);
    state.depthWrite = rw::GetRenderState(rw::ZWRITEENABLE);
    state.blend = rw::GetRenderState(rw::VERTEXALPHA) || textureAlpha;
    state.source = Blend(rw::GetRenderState(rw::SRCBLEND), state.source);
    state.destination = Blend(rw::GetRenderState(rw::DESTBLEND), state.destination);
    // The GLES immediate path calls glDrawArrays/Elements directly without
    // splitting the primitive into the mesh path's GS alpha passes.
    const auto alphaTest = state.blend ? AlphaTest(rw::GetRenderState(rw::ALPHATESTFUNC)) : WorldAlphaTest::Always;
    data.alpha = WorldAlphaRange(alphaTest, rw::GetRenderState(rw::ALPHATESTREF) / 255.0f);
    const auto pipeline = Pipeline(ShaderForAlphaTest(Immediate3D, alphaTest), state);
    uint32_t offset{};
    if (!pipeline)
        return false;
    {
        NativeWorldTrace::Scope write(trace, NativeWorldTrace::Uniform);
        if (!frame->uniforms.Append(data, offset))
            return false;
    }
    NativeWorldTrace::Scope record(trace, NativeWorldTrace::Record);
    const auto commands = panel.Commands();
    ApplyViewport(commands, inverted);
    const auto meshBuffer = frame->mesh.Handle();
    BindPipeline(commands, pipeline);
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
    vkCmdBindVertexBuffers(commands, 0, 1, &meshBuffer, &vertexOffset);
    if (indices) {
        vkCmdBindIndexBuffer(commands, meshBuffer, indexOffset, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(commands, indexCount, 1, 0, 0, 0);
    } else {
        vkCmdDraw(commands, vertexCount, 1, 0, 0);
    }
    ++stats.immediate3DDraws;
    return true;
}

void NativeWorld::Draw(rw::Atomic &atomic)
{
    if (!frame || !camera || !atomic.geometry || !atomic.getFrame())
        return;
    NativeWorldTrace::Scope time(trace, NativeWorldTrace::Atomic);
    auto &geometry = *atomic.geometry;
    auto geometryIt = frame->geometryThisFrame.find(&geometry);
    if (geometryIt != frame->geometryThisFrame.end() && geometry.lockedSinceInst) {
        frame->geometryThisFrame.erase(geometryIt);
        geometryIt = frame->geometryThisFrame.end();
    }
    if (geometryIt == frame->geometryThisFrame.end()) {
        GeometryDraw uploaded;
        if (!UploadGeometry(geometry, uploaded))
            return;
        geometryIt = frame->geometryThisFrame.emplace(&geometry, std::move(uploaded)).first;
    }
    const auto &draw = geometryIt->second;
    VehicleUniforms data;
    auto &common = data.common;
    SetCameraUniforms(common);
    const auto &worldMatrix = *atomic.getFrame()->getLTM();
    common.world = PackNativeMatrix(worldMatrix);
    const bool hasLocalLights = LightUniforms(common, atomic);
    Shader shader = hasLocalLights ? LocalLights : Default;
    const auto *skin = rw::Skin::get(&geometry);
    const bool skinned = skin && skin->numBones > 0 && skin->numBones <= 256 && skin->indices && skin->weights;
    if (skinned)
        shader = shader == LocalLights ? SkinLocalLights : Skin;
    const auto pose = skinned ? BuildNativeSkinPose(worldMatrix, *skin, rw::Skin::getHierarchy(&atomic)) :
                                std::vector<std::array<float, 16>>{};
    auto envmap = white.Descriptor();
    std::optional<RimUniforms> rimData;
    std::optional<RimSkinUniforms> skinnedData;
    if (skinned)
        skinnedData.emplace();
    bool useMatFx = !skinned && atomic.pipeline && atomic.pipeline == rw::matFXGlobals.pipelines[rw::platform];
#if defined(EXTENDED_PIPELINES)
    useMatFx |= !skinned && CustomPipes::vehiclePipe && atomic.pipeline == CustomPipes::vehiclePipe &&
                CustomPipes::VehiclePipeSwitch == CustomPipes::VEHICLEPIPE_MATFX;
    if (!skinned && CustomPipes::vehiclePipe && atomic.pipeline == CustomPipes::vehiclePipe &&
        CustomPipes::VehiclePipeSwitch == CustomPipes::VEHICLEPIPE_NEO) {
        shader = Vehicle;
        data.eye = Vector(camera->getFrame()->getLTM()->pos);
        const auto color = CustomPipes::SpecColor.Get();
        const auto power = CustomPipes::Power.Get();
        data.reflection = {CustomPipes::Fresnel.Get(), color.a, 0.0f, 0.0f};
        data.specularColors[0] = {color.r, color.g, color.b, 0.0f};
        if (pDirect)
            data.specularDirections[0] = Vector(pDirect->getFrame()->getLTM()->at, power);
        for (unsigned i = 0; i < 4; ++i) {
            auto *light = pExtraDirectionals[i];
            if (light && (light->getFlags() & rw::Light::LIGHTATOMICS)) {
                data.specularDirections[i + 1] = Vector(light->getFrame()->getLTM()->at, power * 2);
                data.specularColors[i + 1] = Color(light->color);
            }
        }
        bool alpha = false;
        ResolveTexture(CustomPipes::EnvMapTex, envmap, alpha);
    }
    const bool gloss = !skinned && CustomPipes::glossPipe && atomic.pipeline == CustomPipes::glossPipe;
    const bool lightmap = !skinned && CustomPipes::worldPipe && atomic.pipeline == CustomPipes::worldPipe;
    if ((gloss || lightmap) && CustomPipes::LightmapEnable)
        shader = LightmappedWorld;
    const auto *rimPipe = skinned ? CustomPipes::rimSkinPipe : CustomPipes::rimPipe;
    if (rimPipe && atomic.pipeline == rimPipe && CustomPipes::RimlightEnable) {
        shader = skinned ? RimSkin : Rim;
        const auto rampStart = CustomPipes::RampStart.Get();
        const auto rampEnd = CustomPipes::RampEnd.Get();
        auto &rim = skinned ? skinnedData->rim : rimData.emplace().rim;
        rim.viewDirection = Vector(camera->getFrame()->getLTM()->at);
        rim.rampStart = {rampStart.r, rampStart.g, rampStart.b, rampStart.a};
        rim.rampEnd = {rampEnd.r, rampEnd.g, rampEnd.b, rampEnd.a};
        const auto strength = geometry.flags & rw::Geometry::LIGHT ?
            CustomPipes::Scaling.Get() * CustomPipes::RimlightMult : 0.0f;
        rim.tuning = {CustomPipes::Offset.Get(), CustomPipes::Scale.Get(), strength, 0.0f};
    }
#endif
    WorldPipelineState state;
    state.colorFormat = panel.Format();
    state.depthFormat = panel.DepthFormat();
    const bool inverted = NativeRenderInverted();
    state.frontFace = inverted ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    state.topology = geometry.meshHeader->flags & rw::MeshHeader::TRISTRIP ?
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const auto cull = rw::GetRenderState(rw::CULLMODE);
    state.cullMode = cull == rw::CULLBACK ? VK_CULL_MODE_BACK_BIT :
                     cull == rw::CULLFRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    state.depthTest = rw::GetRenderState(rw::ZTESTENABLE);
    const bool depthWrite = rw::GetRenderState(rw::ZWRITEENABLE);
    const auto sourceBlend = Blend(rw::GetRenderState(rw::SRCBLEND), state.source);
    state.destination = Blend(rw::GetRenderState(rw::DESTBLEND), state.destination);
    const auto alphaTest = AlphaTest(rw::GetRenderState(rw::ALPHATESTFUNC));
    const auto alphaRef = rw::GetRenderState(rw::ALPHATESTREF) / 255.0f;
    const bool emulateGs = rw::GetRenderState(rw::GSALPHATEST);
    const auto gsRef = rw::GetRenderState(rw::GSALPHATESTREF) / 255.0f;
    const auto commands = panel.Commands();
    ApplyViewport(commands, inverted);
    // Meshes of the same geometry usually share their vertex binding.
    VkDeviceSize boundVertices = VK_WHOLE_SIZE;
    const auto bindVertices = [&](VkDeviceSize offset) {
        if (boundVertices != offset) {
            vkCmdBindVertexBuffers(commands, 0, 1, &draw.buffer, &offset);
            boundVertices = offset;
        }
    };
    std::optional<LightmappedWorldUniforms> lightmapData;
    if (shader == LightmappedWorld)
        lightmapData.emplace();
    std::optional<EnvironmentUniforms> environmentData;
    for (const auto &mesh : draw.meshes) {
        if (!mesh.material)
            continue;
        const auto &material = *mesh.material;
        common.material = geometry.flags & rw::Geometry::MODULATE ?
            Color(material.color) : std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f};
        const auto &surface = material.surfaceProps;
        common.surface = {surface.ambient, surface.specular, surface.diffuse, 0.0f};
#if defined(EXTENDED_PIPELINES)
        if (shader == Vehicle) {
            data.reflection[2] = surface.specular * CustomPipes::VehicleShininess;
            data.reflection[3] = surface.specular == 0.0f ? 0.0f : CustomPipes::VehicleSpecularity;
        }
#endif
        auto base = white.Descriptor();
        bool textureAlpha = false;
        const bool textured = ResolveTexture(material.texture, base, textureAlpha);
        auto effect = envmap;
        Shader meshShader = shader;
        if (useMatFx) {
            const auto *matfx = rw::MatFX::get(mesh.material);
            if (matfx && matfx->type == rw::MatFX::ENVMAP) {
                const auto &env = matfx->fx[0].env;
                bool alpha = false;
                if (env.coefficient != 0.0f && ResolveTexture(env.tex, effect, alpha)) {
                    const auto variant = hasLocalLights ? EnvironmentLocalLights : Environment;
                    if (shaders[variant][0] && shaders[variant][1]) {
                        meshShader = variant;
                        if (!environmentData)
                            environmentData.emplace();
                        auto *environmentFrame = env.frame ? env.frame : camera->getFrame();
                        environmentData->textureMatrix = NativeEnvironmentMatrix(*environmentFrame, rw::MatFX::envMapFlipU);
                        const float clamp = rw::MatFX::envMapApplyLight ? 0.0f : 1.0f;
                        environmentData->colorClamp = {clamp, clamp, clamp, clamp};
                        environmentData->environmentColor = Color(rw::MatFX::envMapUseMatColor ?
                                                                 material.color : rw::MatFX::envMapColor);
                        environmentData->effectParams = {env.coefficient, env.fbAlpha ? 0.0f : 1.0f, 0.0f, 0.0f};
                    }
                }
            }
        }
#if defined(EXTENDED_PIPELINES)
        if (shader == LightmappedWorld) {
            float strength = 0.0f;
            if (rw::MatFX::getEffects(mesh.material) == rw::MatFX::DUAL) {
                auto *matfx = rw::MatFX::get(mesh.material);
                bool alpha = false;
                if (ResolveTexture(matfx->getDualTexture(), effect, alpha))
                    strength = CustomPipes::WorldLightmapBlend.Get() * CustomPipes::LightmapMult;
            }
            common.material = {1.0f, 1.0f, 1.0f, material.color.alpha / 255.0f};
            lightmapData->lightmap = {strength, strength, strength, common.material[3]};
        }
#endif
        const bool environment = meshShader == Environment || meshShader == EnvironmentLocalLights;
        state.blend = environment || mesh.alpha || textureAlpha || material.color.alpha != 255;
        state.source = environment || shader == Vehicle ? VK_BLEND_FACTOR_ONE : sourceBlend;
        const auto set = Descriptor(base, effect, skinned);
        if (!set)
            continue;
        {
            NativeWorldTrace::Scope record(trace, NativeWorldTrace::Record);
            bindVertices(mesh.vertexOffset);
            vkCmdBindIndexBuffer(commands, draw.buffer, mesh.indexOffset, VK_INDEX_TYPE_UINT16);
        }
        if (skinned) {
            auto &skinData = skinnedData->skinned;
            for (size_t i = 0; i < std::min(pose.size(), skinData.bones.size()); ++i)
                skinData.bones[i] = pose[i];
            for (size_t i = 0; i < mesh.palette.size(); ++i)
                skinData.bones[i] = pose[mesh.palette[i]];
        }
        std::array<WorldAlphaPass, 2> passes{};
        const auto count = PlanWorldAlphaPasses(emulateGs, state.blend, depthWrite,
            state.blend ? alphaTest : WorldAlphaTest::Always, alphaRef, gsRef, passes);
        for (unsigned i = 0; i < count; ++i) {
            const auto &pass = passes[i];
            common.alpha = WorldAlphaRange(pass.test, pass.reference);
            state.depthWrite = pass.depthWrite;
            const auto pipeline = Pipeline(ShaderForAlphaTest(meshShader, pass.test), state);
            uint32_t offset{};
            if (!pipeline)
                continue;
            bool allocated;
            {
                NativeWorldTrace::Scope write(trace, NativeWorldTrace::Uniform);
                if (skinned) {
                    allocated = shader == RimSkin ? frame->skinUniforms.AppendWithPrefix(common, *skinnedData, offset) :
                                                    frame->skinUniforms.AppendWithPrefix(common, skinnedData->skinned, offset);
                } else if (shader == LightmappedWorld) {
                    allocated = frame->uniforms.AppendWithPrefix(common, *lightmapData, offset);
                } else if (shader == Rim) {
                    allocated = frame->uniforms.AppendWithPrefix(common, *rimData, offset);
                } else if (environment) {
                    allocated = frame->uniforms.AppendWithPrefix(common, *environmentData, offset);
                } else if (shader == Vehicle) {
                    allocated = frame->uniforms.Append(data, offset);
                } else {
                    allocated = frame->uniforms.Append(common, offset);
                }
            }
            if (!allocated)
                continue;
            NativeWorldTrace::Scope record(trace, NativeWorldTrace::Record);
            BindPipeline(commands, pipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
            vkCmdDrawIndexed(commands, mesh.count, 1, 0, 0, 0);
            ++stats.meshDraws;
            stats.texturedDraws += textured;
            stats.skinnedDraws += skinned;
            stats.vehicleDraws += shader == Vehicle;
        }
    }
#if defined(EXTENDED_PIPELINES)
    if (gloss && CustomPipes::GlossEnable) {
        state.depthWrite = false;
        state.blend = true;
        state.source = VK_BLEND_FACTOR_ONE;
        state.destination = VK_BLEND_FACTOR_ONE;
        const auto pipeline = Pipeline(ShaderForAlphaTest(Gloss, WorldAlphaTest::Always), state);
        if (!pipeline)
            return;
        GlossUniforms glossData;
        glossData.common = common;
        glossData.common.alpha = WorldAlphaRange(WorldAlphaTest::Always, 0.0f);
        glossData.eye = Vector(camera->getFrame()->getLTM()->pos);
        glossData.reflection[0] = CustomPipes::GlossMult;
        uint32_t offset{};
        if (!frame->uniforms.Append(glossData, offset))
            return;
        BindPipeline(commands, pipeline);
        for (const auto &mesh : draw.meshes) {
            if (!mesh.material || !mesh.material->texture)
                continue;
            VkDescriptorImageInfo base{};
            bool alpha = false;
            if (!ResolveTexture(CustomPipes::GetGlossTex(mesh.material), base, alpha))
                continue;
            const auto set = Descriptor(base, envmap, false);
            if (!set)
                continue;
            NativeWorldTrace::Scope record(trace, NativeWorldTrace::Record);
            bindVertices(mesh.vertexOffset);
            vkCmdBindIndexBuffer(commands, draw.buffer, mesh.indexOffset, VK_INDEX_TYPE_UINT16);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
            vkCmdDrawIndexed(commands, mesh.count, 1, 0, 0, 0);
            ++stats.meshDraws;
            ++stats.texturedDraws;
        }
    }
#endif
}

void DrawAtomic(rw::Atomic *atomic)
{
    if (world && atomic)
        world->Draw(*atomic);
}

} // namespace

bool OpenNativeWorld(Panel &panel)
{
    auto candidate = std::make_unique<NativeWorld>(panel);
    if (!candidate->Open()) {
        std::fprintf(stderr, "Native Vulkan world: failed to initialize material resources\n");
        return false;
    }
    world = std::move(candidate);
    rw::Atomic::setDefaultRenderOverride(DrawAtomic);
    return true;
}

bool RegisterNativeWorldGeometryPlugin()
{
    constexpr rw::uint32 NativeGeometryPlugin = 0x47333656;
    return rw::Geometry::registerPlugin(0, NativeGeometryPlugin, nullptr, DestroyNativeGeometry, nullptr) >= 0;
}

void CloseNativeWorld()
{
    rw::Atomic::setDefaultRenderOverride(nullptr);
    world.reset();
}

void BeginNativeWorldFrame()
{
    if (world)
        world->BeginFrame();
}

void RecordNativeWorldFrame(bool gameplay, bool presented)
{
    if (world && world->frame)
        world->trace.EndFrame(gameplay, presented, world->frame->usedMeshBytes,
                              world->packedGeometry.size(), world->packedBytes);
}

void SetNativeWorldCamera(rw::Camera *camera)
{
    if (world)
        world->SetCamera(camera);
}

void InvalidateNativeWorldDrawState()
{
    if (world)
        world->InvalidateDrawState();
}

NativeWorldProbeStats GetNativeWorldProbeStats()
{
    return world ? world->stats : NativeWorldProbeStats{};
}

bool StageNativeIm3DVertices(const void *vertices, std::size_t bytes, VkDeviceSize &offset)
{
    return world && world->Stage(vertices, bytes, offset);
}

bool DrawNativeIm3D(rw::Camera &camera, const std::array<float, 16> &transform, VkPrimitiveTopology topology,
    VkDeviceSize vertexOffset, uint32_t vertexCount, const uint16_t *indices, uint32_t indexCount)
{
    return world && world->DrawImmediate(camera, transform, topology, vertexOffset, vertexCount, indices, indexCount);
}

} // namespace re3::vulkan
#endif
