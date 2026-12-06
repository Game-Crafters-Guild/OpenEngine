#pragma once

#include "Components/Rendering/LocalBounds.h"
#include "ECS/Systems.h"
#include "Engine/Rendering/ShadowCasterChanges.h"

#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::EZTreeECS
{

class EZTreeExtractionSystem : public ECS::ISystem
{
public:
    explicit EZTreeExtractionSystem(Engine::Renderer::RenderServices* renderServices = nullptr);

    void Update(ECS::World& world, float32 deltaTime) override;

private:
    Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    // Q6 slice 3b: last observed device rebuild generation. A rebuild frees the
    // GPU meshes this system registered but leaves the content-hash gate matching,
    // so it would never regenerate them. When the generation moves, one Update
    // forces regen for every tree (which re-registers the branch/leaf/trellis
    // submeshes from the procedurally regenerated geometry).
    uint64 m_LastDeviceRebuildGeneration = 0;
    // This Update's caster changes: a row added, released, or written with other bounds.
    std::vector<Engine::Renderer::ShadowCasterChangeSphere> m_ChangedCasters;
    // A component add or remove moves the entity and the table's last row, so the pass that
    // holds each tree's component only collects them; after the pass, Update queues them for the
    // world's next command flush.
    std::vector<std::pair<ECS::EntityHandle, Components::LocalBounds>> m_MadeBounds;
    std::vector<ECS::EntityHandle> m_StaleMeshComponents;
    // This system posts from the extraction wave beside the render extraction, so it
    // posts through a stage of its own that the frame thread joins after the wave.
    std::shared_ptr<Engine::Renderer::ShadowCasterChangeStage> m_CasterChangeStage;
};

} // namespace GameEngine::EZTreeECS
