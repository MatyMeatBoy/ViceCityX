#include "Immediate.h"

#include <algorithm>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace re3::vulkan {
namespace {

constexpr uint32_t MaxVertices = 16384;
constexpr uint32_t MaxIndices = 32768;
constexpr VkDeviceSize IndexStart = MaxVertices * sizeof(ImmediateVertexUV2);
constexpr VkDeviceSize UniformStart = IndexStart + MaxIndices * sizeof(uint16_t);
static_assert(sizeof(ImmediateVertex) == 28 && offsetof(ImmediateVertex, r) == 16);
static_assert(sizeof(ImmediateVertexUV2) == 36 && offsetof(ImmediateVertexUV2, u) == 28);

struct alignas(16) ImmediateUniforms {
    float alpha[4], fog[4], fogColor[4];
    float projection[16], view[16], world[16];
    float ambient[4], lights[4][8][4], material[4], surface[4], transform[4];
    float effectFirst[4], effectSecond[4];
};
static_assert(offsetof(ImmediateUniforms, transform) == 800 &&
              offsetof(ImmediateUniforms, effectFirst) == 816 && sizeof(ImmediateUniforms) == 848);
constexpr VkDeviceSize SampleStart = UniformStart + sizeof(ImmediateUniforms);

bool Check(VkResult result, const char *operation)
{
    if (result == VK_SUCCESS)
        return true;
    std::fprintf(stderr, "%s failed (VkResult %d)\n", operation, int(result));
    return false;
}

VkShaderModule ReadShader(VkDevice device, const char *path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto bytes = file.tellg();
    if (bytes <= 0 || bytes % sizeof(uint32_t) || bytes > 1024 * 1024) {
        std::fprintf(stderr, "Invalid SPIR-V module: %s\n", path);
        return VK_NULL_HANDLE;
    }
    std::vector<uint32_t> code(size_t(bytes) / sizeof(uint32_t));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(code.data()), bytes) || code.front() != 0x07230203) {
        std::fprintf(stderr, "Cannot read SPIR-V module: %s\n", path);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = size_t(bytes);
    info.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    Check(vkCreateShaderModule(device, &info, nullptr, &module), "vkCreateShaderModule");
    return module;
}

} // namespace

Immediate::~Immediate()
{
    const auto device = panel.Device();
    if (!device)
        return;
    vkDeviceWaitIdle(device);
    for (const auto &pipeline : pipelines)
        vkDestroyPipeline(device, pipeline.second, nullptr);
    if (vertexShader)
        vkDestroyShaderModule(device, vertexShader, nullptr);
    if (fragmentShader)
        vkDestroyShaderModule(device, fragmentShader, nullptr);
    if (layout)
        vkDestroyPipelineLayout(device, layout, nullptr);
    if (livePool)
        vkDestroyDescriptorPool(device, livePool, nullptr);
    if (descriptorPool)
        vkDestroyDescriptorPool(device, descriptorPool, nullptr);
    if (descriptorLayout)
        vkDestroyDescriptorSetLayout(device, descriptorLayout, nullptr);
    if (mapped)
        vkUnmapMemory(device, memory);
    if (buffer)
        vkDestroyBuffer(device, buffer, nullptr);
    if (memory)
        vkFreeMemory(device, memory, nullptr);
}

bool Immediate::Open(const char *vertexSpv, const char *fragmentSpv, bool depthTest,
                     const std::vector<ImmediateTexture> &sources, bool spatial, const float *matrices,
                     bool liveTextures)
{
    return sources.size() <= 64 && CreateBuffers() && CreateTextures(sources) &&
           CreateDescriptors(spatial, matrices, liveTextures) && CreatePipeline(vertexSpv, fragmentSpv, depthTest, spatial);
}

bool Immediate::OpenPrimitives(const char *vertexSpv, const char *fragmentSpv)
{
    allPrimitives = true;
    return Open(vertexSpv, fragmentSpv, true, {}, false, nullptr, true);
}

bool Immediate::OpenUV2(const char *vertexSpv, const char *fragmentSpv)
{
    dualTextures = true;
    return Open(vertexSpv, fragmentSpv, false, {}, false, nullptr, true);
}

bool Immediate::CreateBuffers()
{
    const auto device = panel.Device();
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = SampleStart + 8;
    info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!Check(vkCreateBuffer(device, &info, nullptr, &buffer), "immediate buffer"))
        return false;
    VkMemoryRequirements required{};
    vkGetBufferMemoryRequirements(device, buffer, &required);
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(panel.PhysicalDevice(), &properties);
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if (!(required.memoryTypeBits & (1u << i)) || (properties.memoryTypes[i].propertyFlags & flags) != flags)
            continue;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = required.size;
        allocation.memoryTypeIndex = i;
        return Check(vkAllocateMemory(device, &allocation, nullptr, &memory), "immediate buffer memory") &&
               Check(vkBindBufferMemory(device, buffer, memory, 0), "immediate buffer binding") &&
               Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "immediate buffer map");
    }
    std::fputs("No host-coherent memory for immediate vertices\n", stderr);
    return false;
}

bool Immediate::CreateTextures(const std::vector<ImmediateTexture> &sources)
{
    const auto device = panel.Device();
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = panel.QueueFamily();
    VkCommandPool pool = VK_NULL_HANDLE;
    if (!Check(vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "texture upload command pool"))
        return false;
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bool success = Check(vkAllocateCommandBuffers(device, &allocate, &commands), "texture upload commands") &&
                   Check(vkBeginCommandBuffer(commands, &begin), "texture upload begin");

    constexpr uint8_t white[] = {255, 255, 255, 255};
    const size_t count = sources.empty() ? 1 : sources.size();
    textures.reserve(count);
    std::vector<std::unique_ptr<TextureStaging>> staging;
    staging.reserve(count);
    for (size_t i = 0; success && i < count; ++i) {
        const auto source = sources.empty() ? ImmediateTexture{white, {1, 1}, false} : sources[i];
        TextureSource upload;
        upload.extent = source.extent;
        upload.levels.push_back({source.rgba, size_t(source.extent.width) * source.extent.height * 4, 0});
        upload.filterAddressing = source.linearRepeat ? 0x1102 : 0x3301;
        textures.push_back(std::make_unique<Texture>());
        staging.push_back(std::make_unique<TextureStaging>());
        success = Check(textures.back()->Upload(panel.PhysicalDevice(), device, commands, upload, *staging.back()),
                        "texture resource upload");
    }
    VkFence fence = VK_NULL_HANDLE;
    if (success) {
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        success = Check(vkEndCommandBuffer(commands), "texture upload end") &&
                  Check(vkCreateFence(device, &fenceInfo, nullptr, &fence), "texture upload fence") &&
                  Check(vkQueueSubmit(panel.Queue(), 1, &submit, fence), "texture upload submit") &&
                  Check(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "texture upload wait");
    }
    if (fence)
        vkDestroyFence(device, fence, nullptr);
    vkDestroyCommandPool(device, pool, nullptr);
    return success;
}

bool Immediate::CreateDescriptors(bool spatial, const float *matrices, bool liveTextures)
{
    const auto device = panel.Device();
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = dualTextures ? 3 : 2;
    layoutInfo.pBindings = bindings;
    if (!Check(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &descriptorLayout), "immediate descriptors"))
        return false;
    const auto count = uint32_t(textures.size());
    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, count},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count * (dualTextures ? 2 : 1)},
    };
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = count;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    if (!Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool), "immediate descriptor pool"))
        return false;
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = descriptorPool;
    const std::vector<VkDescriptorSetLayout> layouts(count, descriptorLayout);
    materialSets.resize(count);
    allocate.descriptorSetCount = count;
    allocate.pSetLayouts = layouts.data();
    if (!Check(vkAllocateDescriptorSets(device, &allocate, materialSets.data()), "immediate descriptor sets"))
        return false;
    VkPhysicalDeviceProperties gpu{};
    vkGetPhysicalDeviceProperties(panel.PhysicalDevice(), &gpu);
    if (UniformStart % gpu.limits.minUniformBufferOffsetAlignment != 0)
        return false;
    for (size_t i = 0; i < textures.size(); ++i) {
        const auto image = textures[i]->Descriptor();
        WriteDescriptor(materialSets[i], image, dualTextures ? &image : nullptr);
    }

    if (liveTextures) {
        constexpr uint32_t capacity = 1024;
        const VkDescriptorPoolSize liveSizes[] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, capacity},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, capacity * (dualTextures ? 2u : 1u)}
        };
        poolInfo.maxSets = capacity;
        poolInfo.pPoolSizes = liveSizes;
        if (!Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &livePool), "live Im2D descriptor pool"))
            return false;
        liveMaterials.reserve(capacity);
    }
    const auto extent = panel.Extent();
    ImmediateUniforms uniforms{};
    uniforms.alpha[1] = 2.0f;
    uniforms.fog[3] = 1.0f;
    if (matrices) {
        std::memcpy(uniforms.projection, matrices, sizeof(uniforms.projection));
        std::memcpy(uniforms.view, matrices + 16, sizeof(uniforms.view));
        std::memcpy(uniforms.world, matrices + 32, sizeof(uniforms.world));
    } else if (spatial)
        for (unsigned axis = 0; axis < 4; ++axis)
            uniforms.projection[axis * 5] = uniforms.view[axis * 5] = uniforms.world[axis * 5] = 1.0f;
    uniforms.transform[0] = 2.0f / extent.width;
    uniforms.transform[1] = -2.0f / extent.height;
    uniforms.transform[2] = -1.0f;
    uniforms.transform[3] = 1.0f;
    std::memcpy(static_cast<unsigned char *>(mapped) + UniformStart, &uniforms, sizeof(uniforms));
    return true;
}

void Immediate::WriteDescriptor(VkDescriptorSet set, const VkDescriptorImageInfo &first,
                                const VkDescriptorImageInfo *second)
{
    const VkDescriptorBufferInfo uniformInfo{buffer, UniformStart, sizeof(ImmediateUniforms)};
    const VkWriteDescriptorSet writes[] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uniformInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &first, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, second, nullptr, nullptr},
    };
    vkUpdateDescriptorSets(panel.Device(), second ? 3 : 2, writes, 0, nullptr);
}

bool Immediate::CreatePipeline(const char *vertexSpv, const char *fragmentSpv, bool depthTest, bool spatial)
{
    const auto device = panel.Device();
    const VkPushConstantRange ranges[] = {
        {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(float) * 2},
        {VK_SHADER_STAGE_VERTEX_BIT, 16, sizeof(float) * 4},
    };
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &descriptorLayout;
    layoutInfo.pushConstantRangeCount = 2;
    layoutInfo.pPushConstantRanges = ranges;
    if (!Check(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout), "immediate pipeline layout"))
        return false;
    vertexShader = ReadShader(device, vertexSpv);
    fragmentShader = ReadShader(device, fragmentSpv);
    if (!vertexShader || !fragmentShader)
        return false;
    pipelineDepth = depthTest;
    pipelineSpatial = spatial;
    for (unsigned i = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; i <= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; ++i) {
        if ((allPrimitives || i == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) && !Pipeline(VkPrimitiveTopology(i), {}))
            return false;
    }
    return true;
}

VkPipeline Immediate::Pipeline(VkPrimitiveTopology topology, ImmediateBlend state)
{
    if (topology > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN ||
        (!allPrimitives && topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST))
        return VK_NULL_HANDLE;
    if (!state.enabled)
        state = {false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE};
    const PipelineKey key{topology, state.enabled, state.source, state.destination, state.sourceAlpha};
    const auto found = pipelines.find(key);
    if (found != pipelines.end())
        return found->second;
    const auto device = panel.Device();
    VkPipelineShaderStageCreateInfo stages[] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,
         vertexShader, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
         fragmentShader, "main", nullptr},
    };
    const uint32_t vertexSize = dualTextures ? sizeof(ImmediateVertexUV2) : sizeof(ImmediateVertex);
    const VkVertexInputBindingDescription binding{0, vertexSize, VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[] = {
        {0, 0, pipelineSpatial ? VK_FORMAT_R32G32B32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT,
         offsetof(ImmediateVertex, x)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(ImmediateVertex, r)},
        {5, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(ImmediateVertex, u)},
        {6, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(ImmediateVertexUV2, u)},
    };
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    input.vertexBindingDescriptionCount = 1;
    input.pVertexBindingDescriptions = &binding;
    input.vertexAttributeDescriptionCount = dualTextures ? 4 : 3;
    input.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = topology;
    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = viewportState.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = state.enabled;
    blend.srcColorBlendFactor = state.source;
    blend.dstColorBlendFactor = state.destination;
    blend.colorBlendOp = VK_BLEND_OP_ADD;
    blend.srcAlphaBlendFactor = state.sourceAlpha;
    blend.dstAlphaBlendFactor = state.destination;
    blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blends{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blends.attachmentCount = 1;
    blends.pAttachments = &blend;
    const auto format = panel.Format();
    VkPipelineRenderingCreateInfo target{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    target.colorAttachmentCount = 1;
    target.pColorAttachmentFormats = &format;
    target.depthAttachmentFormat = panel.DepthFormat();
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = pipelineDepth;
    depth.depthWriteEnable = pipelineDepth;
    depth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &target;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewportState;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pColorBlendState = &blends;
    info.pDepthStencilState = &depth;
    info.layout = layout;
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = allPrimitives ? sizeof(states) / sizeof(states[0]) : 2;
    dynamic.pDynamicStates = states;
    info.pDynamicState = &dynamic;
    VkPipeline pipeline{};
    if (!Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "immediate pipeline"))
        return VK_NULL_HANDLE;
    pipelines.emplace(key, pipeline);
    return pipeline;
}

bool Immediate::BeginFrame()
{
    usedVertices = 0;
    usedIndices = 0;
    // The frame fence has retired previous descriptor use. The active prefix
    // tracks only descriptors already rewritten for this frame.
    liveMaterialCount = 0;
    return true;
}

void Immediate::SetCamera(const float *projectionAndView)
{
    static_assert(offsetof(ImmediateUniforms, view) ==
                  offsetof(ImmediateUniforms, projection) + sizeof(ImmediateUniforms::projection));
    auto *destination = static_cast<uint8_t *>(mapped) + UniformStart + offsetof(ImmediateUniforms, projection);
    std::memcpy(destination, projectionAndView, sizeof(float) * 32);
}

void Immediate::SetWorld(const float *world)
{
    auto *destination = static_cast<uint8_t *>(mapped) + UniformStart + offsetof(ImmediateUniforms, world);
    std::memcpy(destination, world, sizeof(ImmediateUniforms::world));
}

void Immediate::SetEffectParameters(const float *first, const float *second)
{
    auto *base = static_cast<uint8_t *>(mapped) + UniformStart;
    std::memcpy(base + offsetof(ImmediateUniforms, effectFirst), first, sizeof(ImmediateUniforms::effectFirst));
    if (second)
        std::memcpy(base + offsetof(ImmediateUniforms, effectSecond), second, sizeof(ImmediateUniforms::effectSecond));
}

bool Immediate::BeginDraws(VkCommandBuffer target, VkPrimitiveTopology topology, bool depthTest, bool depthWrite,
                           ImmediateBlend blend, std::array<float, 2> alpha, VkExtent2D extent, bool flipped)
{
    const auto pipeline = Pipeline(topology, blend);
    if (!pipeline)
        return false;
    drawCommands = target;
    const VkDeviceSize vertexOffset = 0;
    vkCmdBindPipeline(target, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdPushConstants(target, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(alpha), alpha.data());
    if (!extent.width || !extent.height)
        extent = panel.Extent();
    const float width = float(extent.width);
    const float height = float(extent.height);
    const VkViewport viewport{0, flipped ? height : 0.0f, width, flipped ? -height : height, 0, 1};
    const VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(target, 0, 1, &viewport);
    vkCmdSetScissor(target, 0, 1, &scissor);
    if (!pipelineSpatial) {
        const float transform[] = {2.0f / width, -2.0f / height, -1.0f, 1.0f};
        vkCmdPushConstants(target, layout, VK_SHADER_STAGE_VERTEX_BIT, 16, sizeof(transform), transform);
    }
    if (allPrimitives) {
        vkCmdSetDepthTestEnable(target, depthTest || depthWrite);
        vkCmdSetDepthWriteEnable(target, depthWrite);
        vkCmdSetDepthCompareOp(target, depthTest ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_ALWAYS);
    }
    vkCmdBindVertexBuffers(target, 0, 1, &buffer, &vertexOffset);
    vkCmdBindIndexBuffer(target, buffer, IndexStart, VK_INDEX_TYPE_UINT16);
    boundSet = VK_NULL_HANDLE;
    return true;
}

bool Immediate::SampleColor(VkOffset2D sample)
{
    return panel.CopyColorSamples(buffer, SampleStart, sample);
}

bool Immediate::PrintColorSamples(VkOffset2D sample) const
{
    if (!Check(vkQueueWaitIdle(panel.Queue()), "color sample wait"))
        return false;
    const auto *bytes = static_cast<const uint8_t *>(mapped) + SampleStart;
    const unsigned red = panel.Format() == VK_FORMAT_B8G8R8A8_UNORM ? 2 : 0;
    const unsigned blue = 2 - red;
    std::printf("Vulkan color samples: corner=%u,%u,%u pixel(%d,%d)=%u,%u,%u\n",
                unsigned(bytes[red]), unsigned(bytes[1]), unsigned(bytes[blue]),
                int(sample.x), int(sample.y),
                unsigned(bytes[4 + red]), unsigned(bytes[5]), unsigned(bytes[4 + blue]));
    return true;
}

bool Immediate::Draw(const ImmediateVertex *vertices, uint32_t vertexCount,
                     const uint16_t *indices, uint32_t indexCount, size_t material)
{
    Range range{};
    return Upload(vertices, vertexCount, indices, indexCount, range) && Draw(range, material);
}

bool Immediate::Upload(const ImmediateVertex *vertices, uint32_t vertexCount, const uint16_t *indices,
                       uint32_t indexCount, Range &range)
{
    return !dualTextures && UploadVertices(vertices, vertexCount, indices, indexCount, range);
}

bool Immediate::UploadVertices(const void *vertices, uint32_t vertexCount, const uint16_t *indices,
                               uint32_t indexCount, Range &range)
{
    if (!vertexCount || (indexCount && !indices) ||
        vertexCount > MaxVertices - usedVertices || indexCount > MaxIndices - usedIndices)
        return false;
    const auto vertexSize = dualTextures ? sizeof(ImmediateVertexUV2) : sizeof(ImmediateVertex);
    range = {usedVertices * vertexSize, IndexStart + usedIndices * sizeof(*indices), indexCount, vertexCount};
    auto *base = static_cast<unsigned char *>(mapped);
    std::memcpy(base + range.vertexOffset, vertices, vertexCount * vertexSize);
    if (indexCount)
        std::memcpy(base + range.indexOffset, indices, indexCount * sizeof(*indices));
    usedVertices += vertexCount;
    usedIndices += indexCount;
    return true;
}

bool Immediate::Draw(const Range &range, size_t material)
{
    return material < materialSets.size() && DrawWithSet(range, materialSets[material]);
}

bool Immediate::DrawTextured(const ImmediateVertex *vertices, uint32_t vertexCount, const uint16_t *indices,
                             uint32_t indexCount, const VkDescriptorImageInfo &image)
{
    return DrawLive(vertices, vertexCount, indices, indexCount, image, nullptr);
}

bool Immediate::DrawTexturedUV2(const void *vertices, uint32_t vertexCount, const uint16_t *indices,
                                uint32_t indexCount, const VkDescriptorImageInfo &first,
                                const VkDescriptorImageInfo &second)
{
    return DrawLive(vertices, vertexCount, indices, indexCount, first, &second);
}

bool Immediate::DrawLive(const void *vertices, uint32_t vertexCount, const uint16_t *indices,
                         uint32_t indexCount, const VkDescriptorImageInfo &first,
                         const VkDescriptorImageInfo *second)
{
    if (!livePool || !first.imageView || !first.sampler || dualTextures != (second != nullptr) ||
        (second && (!second->imageView || !second->sampler)))
        return false;
    Range range{};
    if (!UploadVertices(vertices, vertexCount, indices, indexCount, range))
        return false;
    const auto equal = [](const auto &a, const auto &b) {
        return a.imageView == b.imageView && a.sampler == b.sampler && a.imageLayout == b.imageLayout;
    };
    const auto activeEnd = liveMaterials.begin() + liveMaterialCount;
    const auto existing = std::find_if(liveMaterials.begin(), activeEnd, [&](const LiveMaterial &entry) {
        return equal(entry.first, first) && (!second || equal(entry.second, *second));
    });
    if (existing != activeEnd)
        return DrawWithSet(range, existing->set);
    if (liveMaterialCount == liveMaterials.size()) {
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = livePool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &descriptorLayout;
        VkDescriptorSet set;
        if (!Check(vkAllocateDescriptorSets(panel.Device(), &info, &set), "allocate live Im2D descriptor"))
            return false;
        liveMaterials.push_back({{}, {}, set});
    }
    auto &material = liveMaterials[liveMaterialCount++];
    const auto set = material.set;
    WriteDescriptor(set, first, second);
    material.first = first;
    material.second = second ? *second : VkDescriptorImageInfo{};
    return DrawWithSet(range, set);
}

bool Immediate::DrawWithSet(const Range &range, VkDescriptorSet set)
{
    if (boundSet != set) {
        vkCmdBindDescriptorSets(drawCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        boundSet = set;
    }
    const uint32_t firstVertex = uint32_t(range.vertexOffset /
        (dualTextures ? sizeof(ImmediateVertexUV2) : sizeof(ImmediateVertex)));
    if (range.indexCount)
        vkCmdDrawIndexed(drawCommands, range.indexCount, 1,
                         uint32_t((range.indexOffset - IndexStart) / sizeof(uint16_t)), int32_t(firstVertex), 0);
    else
        vkCmdDraw(drawCommands, range.vertexCount, 1, firstVertex, 0);
    return true;
}

} // namespace re3::vulkan
