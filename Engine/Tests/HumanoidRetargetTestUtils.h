#pragma once

// Helpers of the retarget suites that load two humanoid models and drive the CPU retarget: the paths of the files a
// rig and a retarget map would take beside a model, and readings of the target's skin matrices.

#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Quaternion.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>

namespace GameEngine::TestUtils
{

// The rig file beside a model: `<model>.humanoidrig.json`.
inline std::filesystem::path SidecarFor(const std::filesystem::path& modelPath)
{
    auto rigPath = modelPath;
    rigPath.replace_extension();
    rigPath += ".humanoidrig.json";
    return rigPath;
}

// The retarget map beside the target: `<source>_to_<target>.retargetmap.json`.
inline std::filesystem::path RetargetMapPath(const std::filesystem::path& targetModelPath,
                                             const std::filesystem::path& sourceModelPath)
{
    return targetModelPath.parent_path() /
        (sourceModelPath.stem().string() + "_to_" + targetModelPath.stem().string() + ".retargetmap.json");
}

// The rotation of a skin matrix: its three axis columns with their lengths divided out.
inline Mathematics::Quaternion ExtractRotation(const Mathematics::Matrix4x4& matrix)
{
    constexpr float kMinColumnLength = 1e-6f;
    glm::vec3 axisX(matrix[0]);
    glm::vec3 axisY(matrix[1]);
    glm::vec3 axisZ(matrix[2]);
    const float lengthX = glm::length(axisX);
    const float lengthY = glm::length(axisY);
    const float lengthZ = glm::length(axisZ);
    if (lengthX > kMinColumnLength) axisX /= lengthX;
    if (lengthY > kMinColumnLength) axisY /= lengthY;
    if (lengthZ > kMinColumnLength) axisZ /= lengthZ;

    const glm::mat3 rotation(axisX, axisY, axisZ);
    return Mathematics::Quaternion(glm::quat_cast(rotation));
}

// Angle (degrees) between two unit quaternions (shortest path).
inline float AngleBetweenDegrees(const Mathematics::Quaternion& first, const Mathematics::Quaternion& second)
{
    const glm::quat firstUnit = first.Normalized().GetGLM();
    const glm::quat secondUnit = second.Normalized().GetGLM();
    float dot = std::fabs(firstUnit.x * secondUnit.x + firstUnit.y * secondUnit.y + firstUnit.z * secondUnit.z +
                          firstUnit.w * secondUnit.w);
    dot = std::clamp(dot, 0.0f, 1.0f);
    return Mathematics::ToDegrees(2.0f * std::acos(dot));
}

inline bool MatrixIsFinite(const Mathematics::Matrix4x4& matrix)
{
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            if (!std::isfinite(matrix[column][row])) return false;
    return true;
}

// Find the target-skeleton bone index for a canonical HumanBone via the
// target rig's BoneMap (live re-resolved against the loaded skeleton).
inline uint32_t ResolveCanonicalToTargetIndex(const Animation::HumanoidRig& rig,
                                              Animation::HumanBone canonical,
                                              const Animation::SkeletonData& skeleton)
{
    for (const auto& mapping : rig.BoneMap())
    {
        if (mapping.Canonical != canonical) continue;
        if (mapping.SourceBoneName.empty()) return mapping.CachedSourceIndex;
        if (skeleton.BoneNameLookup.empty()) return mapping.CachedSourceIndex;
        const StringId nameId = HashStringId(mapping.SourceBoneName);
        const uint32_t live = skeleton.ResolveBoneIndex(nameId, ~0u);
        return (live != ~0u) ? live : mapping.CachedSourceIndex;
    }
    return ~0u;
}

} // namespace GameEngine::TestUtils
