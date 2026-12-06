#pragma once

#include "Mathematics/Vector3.h"

namespace GameEngine::ModelImport
{

// Bake Euler + engine-axis mirrors applied after a format's source conversion.
// Shared by FBX, glTF/GLB, and Blend. kv keys stay assets.fbx.* and are
// resolved through FbxLoaderOptions::Axis.
struct AxisOptions
{
    Mathematics::Vector3 BakeRotationDeg{};
    bool BakeRotationAxisEnabled[3] = {false, false, false};
    // Default X on: FBX is right-handed, this engine is left-handed, so the bake mirrors X.
    bool MirrorAxis[3] = {true, false, false};

    // The bake rotation in degrees per axis, 0 on an axis that is not enabled.
    Mathematics::Vector3 EffectiveBakeRotationDeg() const
    {
        Mathematics::Vector3 degrees;
        for (int i = 0; i < 3; ++i)
            degrees[i] = BakeRotationAxisEnabled[i] ? BakeRotationDeg[i] : 0.0f;
        return degrees;
    }

    bool AnyBakeRotationEnabled() const
    {
        return BakeRotationAxisEnabled[0] || BakeRotationAxisEnabled[1] || BakeRotationAxisEnabled[2];
    }
};

} // namespace GameEngine::ModelImport
