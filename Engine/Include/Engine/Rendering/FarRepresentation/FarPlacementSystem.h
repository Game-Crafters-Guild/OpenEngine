#pragma once

// Keeps the placement results of the world that the schedule runs (designs/rendering/far-representation.md, 3i), and
// shares them through the world singleton FarPlacementResultsState. It makes the named far forms resident, writes the
// far rows of the placements whose far form is resident, and shares the row overrides of their parts through the
// world singleton InstanceRowOverridesState. It runs on the thread that runs the schedule, with no other system
// running, before extraction.

#include "ECS/Systems.h"
#include "Types/Types.h"

#include <atomic>
#include <memory>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Engine::Renderer
{

class FarDrawGroups;
class FarPlacementResults;
class PackagedFarForms;
class RenderServices;

class FarPlacementSystem : public ECS::ISystem
{
  public:
    explicit FarPlacementSystem(RenderServices* renderServices);
    ~FarPlacementSystem() override;

    const char* GetName() const override { return "FarPlacement"; }
    // The gather walks the hierarchy across archetypes, so no other system may write the world meanwhile.
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World& world, float32 deltaTime) override;

  private:
    // Takes the far forms and the far rows of the followed world out, and clears the singletons of that world when it
    // is alive and still names this system's results and bindings.
    void ReleaseState();

    RenderServices* m_RenderServices = nullptr;
    std::weak_ptr<std::atomic<bool>> m_ServicesAlive;
    std::unique_ptr<FarPlacementResults> m_Results;
    // The far rows and the part bindings of the followed world; made with the far form feature.
    std::unique_ptr<FarDrawGroups> m_Groups;
    // The packaged game's far forms; it gives no ranks and checks nothing where the asset root holds no built list.
    std::unique_ptr<PackagedFarForms> m_Packaged;
    bool m_GaveBuildRanks = false;
    uint64 m_CheckedVersion = 0;
    // The asset manager whose jobs read far form files; null where it has no job system, which then reads none.
    AssetManager* m_FarFormAssets = nullptr;
    // The results version whose far forms the far form feature holds for this world.
    uint64 m_NamedVersion = 0;
    ECS::World* m_World = nullptr;
    uint64 m_WorldId = 0;
};

} // namespace GameEngine::Engine::Renderer
