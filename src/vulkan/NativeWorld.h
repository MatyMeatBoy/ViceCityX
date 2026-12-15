#pragma once

#ifdef RE3_NATIVE_VULKAN
#include <vulkan/vulkan.h>
#include <array>
#include <cstddef>

namespace rw { struct Camera; }
namespace re3::vulkan {
class Panel;
struct NativeWorldProbeStats {
    unsigned meshDraws = 0;
    unsigned texturedDraws = 0;
    unsigned skinnedDraws = 0;
    unsigned vehicleDraws = 0;
    unsigned immediate3DDraws = 0;
};
bool OpenNativeWorld(Panel &panel);
bool RegisterNativeWorldGeometryPlugin();
void CloseNativeWorld();
void BeginNativeWorldFrame();
void RecordNativeWorldFrame(bool gameplay, bool presented);
void SetNativeWorldCamera(rw::Camera *camera);
void InvalidateNativeWorldDrawState();
NativeWorldProbeStats GetNativeWorldProbeStats();
bool StageNativeIm3DVertices(const void *vertices, std::size_t bytes, VkDeviceSize &offset);
bool DrawNativeIm3D(rw::Camera &camera, const std::array<float, 16> &transform, VkPrimitiveTopology topology,
                    VkDeviceSize vertexOffset, uint32_t vertexCount, const uint16_t *indices, uint32_t indexCount);
}
#endif
