#pragma once

#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Types/Types.h"

#include <atomic>
#include <cassert>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

/// The caster changes of one producer that posts from the extraction wave, beside
/// other producers. Only its producer writes it; the frame thread joins it into the
/// store after the wave (RenderServices::CreateShadowCasterChangeStage).
class ShadowCasterChangeStage
{
  public:
    /// Adds bounded changes of `worldId` to this producer's list.
    void Post(uint64 worldId, std::span<const ShadowCasterChangeSphere> changedCasterSpheres)
    {
        [[maybe_unused]] const bool wasPosting = m_Posting.exchange(true, std::memory_order_acquire);
        assert(!wasPosting && "one producer posts to its stage from one thread at a time");
        for (const ShadowCasterChangeSphere& sphere : changedCasterSpheres)
            m_Spheres.push_back({worldId, sphere});
        m_Posting.store(false, std::memory_order_release);
    }

  private:
    friend class ShadowCasterChanges;

    struct StagedSphere
    {
        uint64 WorldId = 0;
        ShadowCasterChangeSphere Sphere{};
    };
    std::vector<StagedSphere> m_Spheres;
    // True while Post runs: a join at that time would read a list that grows.
    std::atomic<bool> m_Posting{false};
};

} // namespace GameEngine::Engine::Renderer
