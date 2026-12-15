#pragma once

#ifdef RE3_NATIVE_VULKAN
namespace rw {
struct EngineOpenParams;
struct Texture;
}

namespace re3 {
namespace vulkan {

bool NativeGameRequested();
bool ConfigureNativeDevice();
bool StartNativeGraphics();
bool NativeDeviceActive();
bool NativeDeviceFailed();
void SetNativeGameplay(bool gameplay);
enum class NativeColorEffect { None, OriginalFilter, MobileContrast };
void SetNativeColorEffect(NativeColorEffect effect, const float *first = nullptr, const float *second = nullptr);
void DrawNativeScreenDroplets(const void *vertices, unsigned vertexCount, const unsigned short *indices,
                              unsigned indexCount, rw::Texture *mask, rw::Texture *scene);
int RunNativeDeviceProbe(rw::EngineOpenParams &parameters);

}
}
#endif
