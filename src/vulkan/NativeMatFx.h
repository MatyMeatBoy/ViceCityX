#pragma once

#ifndef RWCORE_H
#include <rw.h>
#endif

#include <array>

namespace re3::vulkan {

inline std::array<float, 16> NativeEnvironmentMatrix(rw::Frame &frame, bool flipU)
{
    rw::Matrix inverse;
    rw::Matrix::invert(&inverse, frame.getLTM());
    rw::RawMatrix normalInFrame{inverse.right, 0.0f, inverse.up, 0.0f, inverse.at, 0.0f,
                                {0.0f, 0.0f, 0.0f}, 1.0f};
    rw::RawMatrix toTexture{{flipU ? -0.5f : 0.5f, 0.0f, 0.0f}, 0.0f, {0.0f, -0.5f, 0.0f}, 0.0f,
                            {0.0f, 0.0f, 1.0f}, 0.0f, {0.5f, 0.5f, 0.0f}, 1.0f};
    rw::RawMatrix matrix;
    rw::RawMatrix::mult(&matrix, &normalInFrame, &toTexture);
    return {matrix.right.x, matrix.right.y, matrix.right.z, matrix.rightw,
            matrix.up.x, matrix.up.y, matrix.up.z, matrix.upw,
            matrix.at.x, matrix.at.y, matrix.at.z, matrix.atw,
            matrix.pos.x, matrix.pos.y, matrix.pos.z, matrix.posw};
}

} // namespace re3::vulkan
