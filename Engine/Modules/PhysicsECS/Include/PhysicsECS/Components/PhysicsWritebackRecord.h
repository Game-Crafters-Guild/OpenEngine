#pragma once

#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsTypes.h"
#include "Types/Types.h"

namespace GameEngine::Components
{
/// What the physics writeback last put on an entity, so it can skip an entity whose inputs have not
/// changed instead of composing a pose only to find the bytes equal. Runtime state: never serialized.
///
/// Valid only when the last composition did not depend on the interpolation alpha (no interpolation,
/// or the previous and current backend poses were bit-identical); see WritePhysicsPose.
struct PhysicsWritebackRecord
{
    /// The backend pose (current, not interpolated) the writeback composed from.
    Physics::Transform AppliedPose{};
    /// The local position and basis bytes last written to Transform.
    Mathematics::WorldPosition WrittenPosition{};
    Mathematics::Matrix3x3 WrittenBasis;
    /// The world position and basis bytes last written to WorldTransform.
    Mathematics::WorldPosition WrittenWorldPosition{};
    Mathematics::Matrix3x3 WrittenWorldBasis;
    /// Parent WorldTransform bytes when composed under a parent, so parent motion invalidates the cache.
    Mathematics::WorldPosition ParentWorldPosition{};
    Mathematics::Matrix3x3 ParentWorldBasis;
    /// Un-sheared world scale preserved across parent rotations under non-uniformly scaled ancestors.
    Mathematics::Vector3 CachedWorldScale{1.0f, 1.0f, 1.0f};
    bool HasCachedWorldScale = false;
    bool HasParent = false;
    bool Valid = false;
    /// The index of the parent entity, while HasParent is true. A game can give an entity another parent and another scale
    /// in one frame.
    uint32 ParentIndex = 0u;
};

} // namespace GameEngine::Components
