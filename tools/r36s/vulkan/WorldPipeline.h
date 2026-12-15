#pragma once

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>

namespace re3::vulkan {

enum class WorldAlphaTest { Always, GreaterEqual, Less };

inline std::array<float, 4> WorldAlphaRange(WorldAlphaTest test, float reference)
{
    return {test == WorldAlphaTest::GreaterEqual ? reference : -1000.0f,
            test == WorldAlphaTest::Less ? reference : 1000.0f, 0.0f, 0.0f};
}

// Binding 0 of the translated librw default world shaders. A shader with
// additional uniforms appends its own fields to this common prefix.
struct alignas(16) WorldUniforms {
    std::array<float, 4> alpha = {-1000.0f, 1000.0f, 0.0f, 0.0f};
    std::array<float, 4> fog = {0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 4> fogColor{};
    std::array<float, 16> projection{}, view{}, world{};
    std::array<float, 4> ambient{};
    std::array<std::array<float, 4>, 8> lightParams{}, lightPosition{}, lightDirection{}, lightColor{};
    std::array<float, 4> material = {1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> surface{};

    void SetFog(bool enabled, float start, float end)
    {
        fog = {start, end, start == end ? 0.0f : 1.0f / (start - end), enabled ? 0.0f : 1.0f};
    }
};

static_assert(offsetof(WorldUniforms, projection) == 48);
static_assert(offsetof(WorldUniforms, world) == 176);
static_assert(offsetof(WorldUniforms, lightParams) == 256);
static_assert(offsetof(WorldUniforms, lightColor) == 640);
static_assert(offsetof(WorldUniforms, material) == 768);
static_assert(sizeof(WorldUniforms) == 800);

struct alignas(16) VehicleUniforms {
    WorldUniforms common;
    std::array<float, 4> eye{}; // GLSL vec3 followed by std140 padding
    std::array<float, 4> reflection{};
    std::array<std::array<float, 4>, 5> specularDirections{}, specularColors{};
};

static_assert(offsetof(VehicleUniforms, eye) == 800);
static_assert(offsetof(VehicleUniforms, reflection) == 816);
static_assert(offsetof(VehicleUniforms, specularDirections) == 832);
static_assert(offsetof(VehicleUniforms, specularColors) == 912);
static_assert(sizeof(VehicleUniforms) == 992);

struct alignas(16) LightmappedWorldUniforms {
    WorldUniforms common;
    std::array<float, 4> lightmap{};
};
static_assert(offsetof(LightmappedWorldUniforms, lightmap) == 800);

struct alignas(16) GlossUniforms {
    WorldUniforms common;
    std::array<float, 4> eye{}, reflection{};
};
static_assert(offsetof(GlossUniforms, eye) == 800);
static_assert(offsetof(GlossUniforms, reflection) == 816);

struct alignas(16) SkinUniforms {
    WorldUniforms common;
    std::array<std::array<float, 16>, 64> bones{};
};
static_assert(offsetof(SkinUniforms, bones) == 800);
static_assert(sizeof(SkinUniforms) == 4896);

struct alignas(16) RimParameters {
    std::array<float, 4> viewDirection{}, rampStart{}, rampEnd{}, tuning{};
};

struct alignas(16) RimUniforms {
    WorldUniforms common;
    RimParameters rim;
};
static_assert(offsetof(RimUniforms, rim) == 800);

struct alignas(16) RimSkinUniforms {
    SkinUniforms skinned;
    RimParameters rim;
};
static_assert(offsetof(RimSkinUniforms, rim) == 4896);

struct alignas(16) EnvironmentUniforms {
    WorldUniforms common;
    std::array<float, 16> textureMatrix{};
    std::array<float, 4> colorClamp{}, environmentColor{}, effectParams{};
};
static_assert(offsetof(EnvironmentUniforms, effectParams) == 896);
static_assert(sizeof(EnvironmentUniforms) == 912);

// Missing GLES attributes previously read the generic value (0, 0, 0, 1).
// The engine's instancing step writes explicit values into these layouts.
struct WorldVertex {
    float position[3]{}, normal[3]{};
    uint8_t color[4]{0, 0, 0, 255};
    float uv[2]{}, secondaryUv[2]{};
};

struct SkinVertex {
    WorldVertex base;
    float weights[4]{};
    // The translated GLSL expects vec4, matching the non-normalized
    // GL_UNSIGNED_BYTE conversion in librw's GLES vertex input.
    float boneIndices[4]{};
};

inline VkPipelineVertexInputStateCreateInfo WorldVertexInput(bool skinned)
{
    static constexpr VkVertexInputBindingDescription bindings[] = {
        {0, sizeof(WorldVertex), VK_VERTEX_INPUT_RATE_VERTEX},
        {0, sizeof(SkinVertex), VK_VERTEX_INPUT_RATE_VERTEX},
    };
    static_assert(offsetof(SkinVertex, base) == 0);
    static constexpr VkVertexInputAttributeDescription attributes[] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(WorldVertex, position)},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(WorldVertex, normal)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(WorldVertex, color)},
        {5, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(WorldVertex, uv)},
        {6, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(WorldVertex, secondaryUv)},
        {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(SkinVertex, weights)},
        {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(SkinVertex, boneIndices)},
    };
    VkPipelineVertexInputStateCreateInfo state{};
    state.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    state.vertexBindingDescriptionCount = 1;
    state.pVertexBindingDescriptions = &bindings[skinned];
    state.vertexAttributeDescriptionCount = skinned ? 7 : 5;
    state.pVertexAttributeDescriptions = attributes;
    return state;
}

// The backend binds a separate offset for each draw or instance, so updating
// a new world transform does not overwrite uniforms of queued draws.
inline VkResult CreateWorldSetLayout(VkDevice device, uint32_t textures, VkDescriptorSetLayout *layout)
{
    constexpr uint32_t maxTextures = 4;
    if (textures > maxTextures)
        return VK_ERROR_INITIALIZATION_FAILED;
    std::array<VkDescriptorSetLayoutBinding, maxTextures + 1> bindings{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
                   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    for (uint32_t i = 1; i <= textures; ++i)
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = textures + 1;
    info.pBindings = bindings.data();
    return vkCreateDescriptorSetLayout(device, &info, nullptr, layout);
}

struct WorldPipelineState {
    VkFormat colorFormat = VK_FORMAT_UNDEFINED;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkFormat stencilFormat = VK_FORMAT_UNDEFINED;
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkCullModeFlags cullMode = VK_CULL_MODE_NONE;
    // Matches the librw shader translation's Y flip with a positive viewport.
    VkFrontFace frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkCompareOp depthCompare = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkBool32 depthTest = VK_TRUE;
    VkBool32 depthWrite = VK_TRUE;
    VkBool32 stencilTest = VK_FALSE;
    VkStencilOpState stencilFront{}, stencilBack{};
    VkBool32 blend = VK_FALSE;
    VkBlendFactor source = VK_BLEND_FACTOR_SRC_ALPHA;
    VkBlendFactor destination = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    VkColorComponentFlags colorMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
};

struct WorldAlphaPass {
    WorldAlphaTest test;
    float reference;
    bool depthWrite;
};

// Match drawInst_GSemu in librw. The low-alpha pass draws color without
// occluding later geometry when the game's GSALPHATEST state is enabled.
inline unsigned PlanWorldAlphaPasses(bool emulateGs, bool blended, bool depthWrite,
                                     WorldAlphaTest test, float reference, float gsReference,
                                     std::array<WorldAlphaPass, 2> &passes)
{
    if (!emulateGs || !blended) {
        passes[0] = {test, reference, depthWrite};
        return 1;
    }
    if (!depthWrite) {
        passes[0] = {WorldAlphaTest::Always, 0.0f, false};
        return 1;
    }
    passes[0] = {WorldAlphaTest::GreaterEqual, gsReference, true};
    passes[1] = {WorldAlphaTest::Less, gsReference, false};
    return 2;
}

// Uses dynamic viewport and scissor. The caller sets both before drawing.
// Vertex attributes must match the translated shader's ATTRIB locations.
inline VkResult CreateWorldPipeline(VkDevice device, VkPipelineCache cache, VkPipelineLayout layout,
                                    VkShaderModule vertex, VkShaderModule fragment,
                                    const VkPipelineVertexInputStateCreateInfo &input,
                                    const WorldPipelineState &state, VkPipeline *pipeline)
{
    const VkPipelineShaderStageCreateInfo stages[] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,
         vertex, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
         fragment, "main", nullptr},
    };
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = state.topology;

    VkPipelineViewportStateCreateInfo viewport{};
    viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = viewport.scissorCount = 1;
    const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamics{};
    dynamics.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamics.dynamicStateCount = 2;
    dynamics.pDynamicStates = dynamicStates;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = state.cullMode;
    raster.frontFace = state.frontFace;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{};
    samples.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    samples.rasterizationSamples = state.samples;

    VkPipelineDepthStencilStateCreateInfo depth{};
    depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    // librw can disable comparisons and retain depth writes.
    depth.depthTestEnable = state.depthTest || state.depthWrite;
    depth.depthWriteEnable = state.depthWrite;
    depth.depthCompareOp = state.depthTest ? state.depthCompare : VK_COMPARE_OP_ALWAYS;
    depth.stencilTestEnable = state.stencilTest;
    depth.front = state.stencilFront;
    depth.back = state.stencilBack;

    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = state.blend;
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = state.source;
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = state.destination;
    blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = state.colorMask;
    VkPipelineColorBlendStateCreateInfo blends{};
    blends.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blends.attachmentCount = 1;
    blends.pAttachments = &blend;

    VkPipelineRenderingCreateInfo targets{};
    targets.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    targets.colorAttachmentCount = 1;
    targets.pColorAttachmentFormats = &state.colorFormat;
    targets.depthAttachmentFormat = state.depthFormat;
    targets.stencilAttachmentFormat = state.stencilFormat;

    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &targets;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blends;
    info.pDynamicState = &dynamics;
    info.layout = layout;
    return vkCreateGraphicsPipelines(device, cache, 1, &info, nullptr, pipeline);
}

} // namespace re3::vulkan
