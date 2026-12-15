#pragma once

#ifndef RWCORE_H
#include <rw.h>
#endif

#include <algorithm>
#include <array>
#include <vector>

namespace re3::vulkan {

inline std::array<float, 16> PackNativeMatrix(const rw::Matrix &mat, float x = 1.0f)
{
    return {x * mat.right.x, mat.right.y, mat.right.z, 0.0f,
            x * mat.up.x, mat.up.y, mat.up.z, 0.0f,
            x * mat.at.x, mat.at.y, mat.at.z, 0.0f,
            x * mat.pos.x, mat.pos.y, mat.pos.z, 1.0f};
}

inline std::vector<std::array<float, 16>> BuildNativeSkinPose(
    const rw::Matrix &world, const rw::Skin &skin, const rw::HAnimHierarchy *hierarchy)
{
    rw::Matrix identity;
    identity.setIdentity();
    std::vector<std::array<float, 16>> pose(skin.numBones, PackNativeMatrix(identity));
    if (!hierarchy || !hierarchy->matrices || !skin.inverseMatrices)
        return pose;
    const bool local = (hierarchy->flags & rw::HAnimHierarchy::LOCALSPACEMATRICES) != 0;
    rw::Matrix inverseWorld;
    if (!local)
        rw::Matrix::invert(&inverseWorld, &world);
    for (int i = 0; i < std::min(skin.numBones, hierarchy->numNodes); ++i) {
        const float *bind = skin.inverseMatrices + i * 16;
        const rw::Matrix inverseBone{{bind[0], bind[1], bind[2]}, 0,
                                     {bind[4], bind[5], bind[6]}, 0,
                                     {bind[8], bind[9], bind[10]}, 0,
                                     {bind[12], bind[13], bind[14]}, 0};
        rw::Matrix localBone, combined;
        const auto *bone = &hierarchy->matrices[i];
        if (!local) {
            rw::Matrix::mult(&localBone, bone, &inverseWorld);
            bone = &localBone;
        }
        rw::Matrix::mult(&combined, &inverseBone, bone);
        pose[i] = PackNativeMatrix(combined);
    }
    return pose;
}

} // namespace re3::vulkan
