#pragma once

// Skins a mesh on the processor at a test pose: the skeleton's rest pose with one bone turned.

#include "Animation/AnimationPose.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Assets/ModelAsset.h"

#include <gtest/gtest.h>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <vector>

namespace GameEngine::TestPoses
{

// Where each vertex of `mesh` lands when bone `turnedBone` takes the local rotation `turn` and every other bone
// keeps its rest pose: the engine's skin palette applied to the mesh's joints and weights.
inline std::vector<glm::vec3> PosedSkinPositions(const Animation::SkeletonData& skeleton, const Mesh& mesh,
                                                 uint32 turnedBone, const glm::quat& turn)
{
    Animation::AnimationPose pose;
    pose.Resize(skeleton.BoneCount);
    for (uint32 bone = 0; bone < skeleton.BoneCount; ++bone)
    {
        const float* translation = &skeleton.RestTranslation[bone * 3u];
        const float* rotation = &skeleton.RestRotation[bone * 4u];
        const float* scale = &skeleton.RestScale[bone * 3u];
        pose.Positions[bone] = Mathematics::Vector3(translation[0], translation[1], translation[2]);
        pose.Rotations[bone] = Mathematics::Quaternion(rotation[3], rotation[0], rotation[1], rotation[2]);
        pose.Scales[bone] = Mathematics::Vector3(scale[0], scale[1], scale[2]);
    }
    pose.Rotations[turnedBone] = Mathematics::Quaternion(turn);

    std::vector<float> palette;
    Animation::PoseSampleWorkspace workspace;
    Animation::EmitSkinMatricesFromAnimationPose(skeleton, pose, &palette, workspace);

    std::vector<glm::vec3> posed;
    for (size_t vertex = 0; vertex < mesh.Vertices.size(); ++vertex)
    {
        const float* bind = mesh.Vertices[vertex].Position;
        glm::vec4 sum(0.0f);
        const size_t influences = mesh.HasSkinning1() ? 8u : 4u;
        for (size_t influence = 0; influence < influences; ++influence)
        {
            const bool firstSet = influence < 4u;
            const float weight = (firstSet ? mesh.Weights0 : mesh.Weights1)[vertex * 4 + influence % 4u];
            const size_t joint = (firstSet ? mesh.Joints0 : mesh.Joints1)[vertex * 4 + influence % 4u];
            if (weight == 0.0f)
                continue;
            if ((joint + 1u) * 16u > palette.size())
            {
                ADD_FAILURE() << "vertex " << vertex << " names joint " << joint << " past the palette";
                continue;
            }
            sum += weight * (glm::make_mat4(&palette[joint * 16u]) * glm::vec4(bind[0], bind[1], bind[2], 1.0f));
        }
        posed.emplace_back(sum);
    }
    return posed;
}

} // namespace GameEngine::TestPoses
