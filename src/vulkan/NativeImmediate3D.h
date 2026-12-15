#pragma once

#ifdef RE3_NATIVE_VULKAN

// Include after the game's RenderWare headers for the device callback types.
namespace re3::vulkan {
class Panel;
bool OpenNativeImmediate3D(Panel &panel);
void CloseNativeImmediate3D();
void BeginNativeImmediate3DFrame();
void SetNativeImmediate3DCamera(rw::Camera *camera);
void NativeIm3DTransform(void *vertices, rw::int32 count, rw::Matrix *matrix, rw::uint32 flags);
void NativeIm3DRenderPrimitive(rw::PrimitiveType primitive);
void NativeIm3DRenderIndexedPrimitive(rw::PrimitiveType primitive, void *indices, rw::int32 count);
void NativeIm3DEnd();
}
#endif
