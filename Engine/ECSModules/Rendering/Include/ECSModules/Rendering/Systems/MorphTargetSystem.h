#pragma once

#include "AssetCore/GUID.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "ECS/Systems.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <array>
#include <functional>
#include <memory>
#include <vector>

namespace GameEngine
{
class ModelAsset;
struct MorphedMeshBuffers;

namespace Engine::Renderer
{

class RenderServices;

class MorphTargetSystem : public ECS::ISystem
{
public:
    explicit MorphTargetSystem(RenderServices* renderServices);
    ~MorphTargetSystem() override;

    const char* GetName() const override { return "MorphTargetSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    // Test seam: the production path resolves models through the engine's
    // AssetManager, which standalone test hosts never initialize. Installing
    // a resolver lets the morph deep path (source registration, runtime-mesh
    // re-register, the value-gated write sites) run against an in-memory
    // ModelAsset fixture (fusion T17).
    void SetModelResolverForTest(std::function<ModelAsset*(const GUID&)> resolver)
    {
        m_ModelResolverForTest = std::move(resolver);
    }

    // Test seam: true while the system keeps its morph buffers.
    bool HoldsMorphBuffersForTest() const { return m_MorphBuffers != nullptr; }

private:
    // The morphed copy that this system made for a part. The record stays right when a writer puts back an old
    // component, so it alone tells which copy the part owns and which weights the vertices of the copy show.
    struct RuntimeMeshRecord
    {
        GUID runtimeGuid;
        std::array<float, Components::MorphTargetWeights::kMaxWeights> weights{};
    };

    RenderServices* m_RenderServices = nullptr;
    FlatMap<ECS::EntityHandle, RuntimeMeshRecord> m_RuntimeMeshes;
    std::vector<ECS::EntityHandle> m_SeenEntities;
    std::function<ModelAsset*(const GUID&)> m_ModelResolverForTest;
    // The morphed mesh of each change is made here and then uploaded. They hold the streams of the largest mesh
    // morphed since they were made, so a later change allocates nothing. They go when the world has no mesh with targets.
    std::unique_ptr<MorphedMeshBuffers> m_MorphBuffers;
};

} // namespace Engine::Renderer
} // namespace GameEngine
