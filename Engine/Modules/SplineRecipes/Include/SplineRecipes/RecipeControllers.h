#pragma once

#include "ECS/Entity.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "Types/Types.h"

#include <memory>
#include <span>

namespace GameEngine::ECS { class World; }
namespace GameEngine::Components { struct SplineExtrude; }
namespace GameEngine::Engine::Renderer { class RenderServices; }

namespace GameEngine::SplineRecipes
{

class SplineExtrudeController;
struct FenceMeshBounds;
class SplineFenceController;
class SplineGroundAuthorityController;
class SplinePlacementController;
class SplineWallController;
class SplinePavingController;
class PavingApproachGround;
class RecipeEditJournal;
struct PavingStatus;

// Owns every spline recipe controller: the generators (tiles, fence pieces, swept paths and
// roads, walls) and the ground authority that keeps the terrain under a run in step with it.
// Runs on the main thread, in SplineRecipeSystem's exclusive update.
class RecipeControllers
{
public:
    RecipeControllers();
    ~RecipeControllers();

    RecipeControllers(const RecipeControllers&) = delete;
    RecipeControllers& operator=(const RecipeControllers&) = delete;

    // `journal` takes the destructive transitions as undo steps, or is null. With no `renderServices`,
    // or with render services that have no device, no generator runs and every recipe is Failed with
    // kNoRenderDeviceReason.
    void Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                RecipeEditJournal* journal, float32 deltaSeconds);

    // Destroys every generated entity and releases every registered mesh. Run it against the
    // OUTGOING world at a scene swap: a cached handle is scoped to the scene it was made in.
    void ReleaseSceneScoped(ECS::World& world, Engine::Renderer::RenderServices* renderServices);

    // The build state of every recipe as the last Update left it.
    const RecipeBuildStates& BuildStates() const { return m_BuildStates; }

    // The fence's last layout's spans per run (SplineFenceController::RunSpanCounts).
    std::span<const uint32> FenceRunSpanCounts(ECS::EntityHandle entity) const;

    // The fence's parts' mesh bounds as its last rebuild resolved them (SplineFenceController::PartBounds).
    std::span<const FenceMeshBounds> FencePartBounds(ECS::EntityHandle entity) const;

    // What the paving on `entity` did at its last rebuild, or null before its first
    // (SplinePavingController::StatusOf).
    const PavingStatus* PavingStatusOf(ECS::EntityHandle entity) const;

    // Fills the empty verge Material of the road `road` with its first paving's curb material
    // (SplinePavingController::PrefillVergeMaterial).
    void PrefillVergeMaterial(const ECS::World& world, ECS::EntityHandle road, Components::SplineExtrude& recipe) const;

private:
    void UpdateGenerators(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                          float32 deltaSeconds);

    std::unique_ptr<SplinePlacementController> m_Placement;
    std::unique_ptr<SplineFenceController> m_Fence;
    // Before the extrude: a road's strip reads the trim its paved region set in the same update.
    std::unique_ptr<SplinePavingController> m_Paving;
    std::unique_ptr<SplineExtrudeController> m_Extrude;
    std::unique_ptr<SplineWallController> m_Wall;
    std::unique_ptr<SplineGroundAuthorityController> m_GroundAuthority;
    // After the ground authority: an approach piece copies the effects that it provisioned.
    std::unique_ptr<PavingApproachGround> m_ApproachGround;
    RecipeBuildStates m_BuildStates;
};

} // namespace GameEngine::SplineRecipes
