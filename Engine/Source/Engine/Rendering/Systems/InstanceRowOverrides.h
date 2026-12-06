#pragma once

// What extraction gives an entity's GPUScene row beside its own data: another mesh row of its own geometry and a far
// sphere (GPUFarSphere) that only the far decision reads. The row keeps its own sphere and bias. One system per world
// writes them through InstanceRowOverridesState before extraction.

#include "ECS/ECS.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

namespace GameEngine::Engine::Renderer
{

/// The mesh row and the far sphere of the GPUScene row of `Entity`.
struct InstanceRowOverride
{
    ECS::EntityHandle Entity;
    /// The mesh row the row draws: a row of the entity's own geometry (MeshGPURegistry::AcquireDerivedRow).
    Rendering::MeshGPUHandle Mesh;
    /// The far sphere in the entity's local frame and the level bias (log2 coverage scale) of the far decision.
    Mathematics::Vector3 FarCenter;
    float FarRadius = 0.0f;
    float FarLodBias = 0.0f;

    bool operator==(const InstanceRowOverride& other) const
    {
        return Entity == other.Entity && Mesh == other.Mesh && FarCenter.x == other.FarCenter.x &&
               FarCenter.y == other.FarCenter.y && FarCenter.z == other.FarCenter.z && FarRadius == other.FarRadius &&
               FarLodBias == other.FarLodBias;
    }
};

/// The overrides of one world, sorted by entity.
class InstanceRowOverrides
{
  public:
    /// The override of `entity`; null for an entity whose row draws its own mesh row and no far sphere.
    const InstanceRowOverride* Find(ECS::EntityHandle entity) const;

    /// Moves each time the overrides change. No two objects of the process give out the same version, so a reader
    /// that keeps the last version sees a new object as a change.
    uint64 GetVersion() const { return m_Version; }

    /// Replaces the overrides. The version moves only when they differ.
    void Assign(Vector<InstanceRowOverride> overrides);

  private:
    Vector<InstanceRowOverride> m_Overrides;
    uint64 m_Version = 0;
};

/// The world singleton through which the one writer of a world's overrides shares them with extraction. Null when no
/// system writes overrides for the world.
struct InstanceRowOverridesState
{
    const InstanceRowOverrides* Overrides = nullptr;
};

} // namespace GameEngine::Engine::Renderer
