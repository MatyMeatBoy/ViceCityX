#ifdef RE3_NATIVE_VULKAN
#include "common.h"
#include "NativeImmediate3D.h"
#include "NativeSkinPose.h"
#include "NativeWorld.h"

namespace re3::vulkan {
namespace {

struct ImmediateState {
    rw::Camera *camera = nullptr;
    VkDeviceSize vertexOffset = 0;
    uint32_t vertexCount = 0;
    std::array<float, 16> transform{};
};

ImmediateState state;

void Render(rw::PrimitiveType primitive, const uint16_t *indices, uint32_t indexCount)
{
    if (!state.camera || !state.vertexCount)
        return;
    VkPrimitiveTopology topology;
    switch (primitive) {
    case rw::PRIMTYPELINELIST: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case rw::PRIMTYPEPOLYLINE: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case rw::PRIMTYPETRILIST: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case rw::PRIMTYPETRISTRIP: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case rw::PRIMTYPETRIFAN: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
    case rw::PRIMTYPEPOINTLIST: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    default: return;
    }
    for (uint32_t i = 0; i < indexCount; ++i)
        if (indices[i] >= state.vertexCount)
            return;
    DrawNativeIm3D(*state.camera, state.transform, topology, state.vertexOffset, state.vertexCount, indices, indexCount);
}

} // namespace

bool OpenNativeImmediate3D(Panel &)
{
    state = {};
    return true;
}

void CloseNativeImmediate3D()
{
    state = {};
}

void BeginNativeImmediate3DFrame()
{
    state.vertexCount = 0;
}

void SetNativeImmediate3DCamera(rw::Camera *camera)
{
    state.camera = camera;
    state.vertexCount = 0;
}

void NativeIm3DTransform(void *vertices, rw::int32 count, rw::Matrix *matrix, rw::uint32 flags)
{
    state.vertexCount = 0;
    if (!state.camera || !vertices || count <= 0 ||
        !StageNativeIm3DVertices(vertices, size_t(count) * sizeof(rw::gl3::Im3DVertex), state.vertexOffset))
        return;
    if (!(flags & rw::im3d::VERTEXUV))
        rw::SetRenderStatePtr(rw::TEXTURERASTER, nullptr);
    rw::Matrix identity;
    identity.setIdentity();
    state.transform = PackNativeMatrix(matrix ? *matrix : identity);
    state.vertexCount = count;
}

void NativeIm3DRenderPrimitive(rw::PrimitiveType primitive)
{
    Render(primitive, nullptr, 0);
}

void NativeIm3DRenderIndexedPrimitive(rw::PrimitiveType primitive, void *indices, rw::int32 count)
{
    if (indices && count > 0)
        Render(primitive, static_cast<const uint16_t *>(indices), count);
}

void NativeIm3DEnd()
{
    state.vertexCount = 0;
}

} // namespace re3::vulkan
#endif
