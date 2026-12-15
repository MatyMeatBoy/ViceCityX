#pragma once

#include "Panel.h"
#include "Texture.h"

#include <array>
#include <map>
#include <memory>
#include <tuple>

namespace re3::vulkan {

struct ImmediateVertex {
    float x, y, z, w;
    uint8_t r, g, b, a;
    float u, v;
};
struct ImmediateVertexUV2 {
    ImmediateVertex base;
    float u, v;
};
struct ImmediateTexture {
    const uint8_t *rgba;
    VkExtent2D extent;
    bool linearRepeat;
};
struct ImmediateBlend {
    bool enabled = true;
    VkBlendFactor source = VK_BLEND_FACTOR_SRC_ALPHA;
    VkBlendFactor destination = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    VkBlendFactor sourceAlpha = VK_BLEND_FACTOR_ONE;
};

// The position, color and UV have the same byte layout as librw's Im2DVertex.
class Immediate
{
public:
    struct Range {
        VkDeviceSize vertexOffset, indexOffset;
        uint32_t indexCount, vertexCount;
    };
    explicit Immediate(Panel &panel) : panel(panel) {}
    ~Immediate();
    Immediate(const Immediate &) = delete;
    Immediate &operator=(const Immediate &) = delete;

    bool Open(const char *vertexSpv, const char *fragmentSpv, bool depthTest = false,
              const std::vector<ImmediateTexture> &sources = {},
              bool spatial = false, const float *matrices = nullptr, bool liveTextures = false);
    bool OpenPrimitives(const char *vertexSpv, const char *fragmentSpv);
    bool OpenUV2(const char *vertexSpv, const char *fragmentSpv);
    bool BeginFrame();
    bool BeginDraws(VkCommandBuffer target, VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                    bool depthTest = true, bool depthWrite = true, ImmediateBlend blend = {},
                    std::array<float, 2> alpha = {-1000.0f, 1000.0f},
                    VkExtent2D extent = {}, bool flipped = false);
    void SetCamera(const float *projectionAndView);
    void SetWorld(const float *world);
    void SetEffectParameters(const float *first, const float *second = nullptr);
    bool Upload(const ImmediateVertex *vertices, uint32_t vertexCount, const uint16_t *indices,
                uint32_t indexCount, Range &range);
    bool Draw(const Range &range, size_t material = 0);
    bool Draw(const ImmediateVertex *vertices, uint32_t vertexCount, const uint16_t *indices,
              uint32_t indexCount, size_t material = 0);
    bool DrawTextured(const ImmediateVertex *vertices, uint32_t vertexCount, const uint16_t *indices,
                      uint32_t indexCount, const VkDescriptorImageInfo &image);
    bool DrawTexturedUV2(const void *vertices, uint32_t vertexCount, const uint16_t *indices,
                         uint32_t indexCount, const VkDescriptorImageInfo &first, const VkDescriptorImageInfo &second);
    bool SampleColor(VkOffset2D sample);
    bool PrintColorSamples(VkOffset2D sample) const;

private:
    bool CreateBuffers();
    bool CreateTextures(const std::vector<ImmediateTexture> &sources);
    bool CreateDescriptors(bool spatial, const float *matrices, bool liveTextures);
    void WriteDescriptor(VkDescriptorSet set, const VkDescriptorImageInfo &first, const VkDescriptorImageInfo *second);
    bool UploadVertices(const void *vertices, uint32_t vertexCount, const uint16_t *indices,
                        uint32_t indexCount, Range &range);
    bool DrawLive(const void *vertices, uint32_t vertexCount, const uint16_t *indices,
                  uint32_t indexCount, const VkDescriptorImageInfo &first, const VkDescriptorImageInfo *second);
    bool DrawWithSet(const Range &range, VkDescriptorSet set);
    bool CreatePipeline(const char *vertexSpv, const char *fragmentSpv, bool depthTest, bool spatial);
    VkPipeline Pipeline(VkPrimitiveTopology topology, ImmediateBlend blend);

    Panel &panel;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    std::vector<std::unique_ptr<Texture>> textures;
    std::vector<VkDescriptorSet> materialSets;
    VkDescriptorSetLayout descriptorLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    struct LiveMaterial {
        VkDescriptorImageInfo first, second;
        VkDescriptorSet set;
    };
    std::vector<LiveMaterial> liveMaterials;
    size_t liveMaterialCount = 0;
    VkDescriptorPool livePool = VK_NULL_HANDLE;
    bool dualTextures = false;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    using PipelineKey = std::tuple<VkPrimitiveTopology, bool, VkBlendFactor, VkBlendFactor, VkBlendFactor>;
    std::map<PipelineKey, VkPipeline> pipelines;
    VkShaderModule vertexShader = VK_NULL_HANDLE;
    VkShaderModule fragmentShader = VK_NULL_HANDLE;
    bool pipelineDepth = false;
    bool pipelineSpatial = false;
    bool allPrimitives = false;
    uint32_t usedVertices = 0;
    uint32_t usedIndices = 0;
    VkDescriptorSet boundSet = VK_NULL_HANDLE;
    VkCommandBuffer drawCommands = VK_NULL_HANDLE;
};

} // namespace re3::vulkan
