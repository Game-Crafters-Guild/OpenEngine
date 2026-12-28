#pragma once

#include "ECS/ECS.h"
#include "SplineRecipes/SplineRecipesScriptApi.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS { class World; }

namespace GameEngine::SplineRecipes
{

// The reasons the recipe controllers give for a Held or Failed recipe, and for a Built recipe
// that made nothing.
inline constexpr std::string_view kHeldForTerrainReason =
    "A terrain near it is still loading. It builds when the terrain loads.";
inline constexpr std::string_view kHeldForGroundHeightsReason =
    "The heights of the terrain under it are still loading. It builds when they are loaded.";
inline constexpr std::string_view kHeldForPickingDataReason =
    "A mesh under it is still being prepared. It builds when the mesh is ready.";
inline constexpr std::string_view kHeldForSceneMeshesReason =
    "The meshes under it moved or loaded just now. It builds in one of the next frames.";
inline constexpr std::string_view kNoRenderDeviceReason =
    "The editor has no render device, so it cannot build the mesh.";
inline constexpr std::string_view kSplineTooShortReason =
    "The spline has fewer than 2 points. Add points to build it.";
inline constexpr std::string_view kNoFencePartReason =
    "The fence has no Span or Post part. Add a Span part with Add Part.";
inline constexpr std::string_view kNoFencePartMeshReason =
    "No Span or Post part of the fence has a mesh. Give one of them a mesh.";
inline constexpr std::string_view kNoTileReason =
    "There is no tile to place. Add a mesh to Straight 1.";
inline constexpr std::string_view kNothingToPaveReason =
    "It meets no other road, so there is nothing to pave. Draw a road across or into it.";
inline constexpr std::string_view kPavedByAnotherReason =
    "Another Spline Paving builds the surface where they meet.";
inline constexpr std::string_view kBuiltNothingReason =
    "It made no surface: the spline and these settings give nothing to build.";
inline constexpr std::string_view kBuildStepFailedReason =
    "The last build stopped with an error, and the log says why. Change the spline or a field to build it again.";
inline constexpr std::string_view kNoTerrainToFillReason =
    "It made no water: Fit To Banks fills against a flat terrain, and there is none under the spline.";
inline constexpr std::string_view kNoWaterToFillReason =
    "It made no water: the spline found no water its banks can hold. Carve the bed deeper or give it banks.";
inline constexpr std::string_view kFillWindowTooLargeReason =
    "It made no water: the spline is too long for one fill. Split it into shorter splines.";
inline constexpr std::string_view kFillOverBudgetReason =
    "It made no water: the water spread past the fill's limit. Reduce Max Half Width or raise the bed.";

// The recipe kinds, in the order their controllers update. An entity with recipes of two kinds has the state of the
// later one.
enum class RecipeKind : uint8
{
    Placement,
    Fence,
    Paving,
    Extrude,
    Wall,
};
inline constexpr size_t kRecipeKindCount = 5;

// The build state of every spline recipe in one world, as the recipe controllers last set it. A state stands until
// its controller sets another one or erases it. A recipe that no controller has seen reads Pending.
class RecipeBuildStates
{
public:
    // Starts an update of `world`. A controller then calls Set for each recipe that it observes.
    void BeginUpdate(const ECS::World& world);
    void Set(RecipeKind kind, ECS::EntityHandle recipe, BuildState state, std::string_view reason = {});
    // Drops the state of a recipe that left the world or lost its component.
    void Erase(RecipeKind kind, ECS::EntityHandle recipe);
    // Drops the states of one kind whose recipe is not in `recipes` (sorted handles).
    void KeepOnly(RecipeKind kind, std::span<const ECS::EntityHandle> recipes);
    // Sets every recipe of `world` Failed with `reason`, for an update in which no controller can build.
    void FailEveryRecipe(ECS::World& world, std::string_view reason);
    // Collects the failures and records whether the scene is settled. `recipesWait` says that a recipe waits which has
    // no state, because no controller ran.
    void EndUpdate(bool recipesWait);

    [[nodiscard]] RecipeStatus StateOf(ECS::World& world, ECS::EntityHandle recipe) const;
    [[nodiscard]] std::string_view ReasonOf(ECS::World& world, ECS::EntityHandle recipe) const;
    // Reads the recipe components of `world`, so a recipe that no update has seen keeps the
    // scene unsettled.
    [[nodiscard]] bool IsSceneSettled(ECS::World& world) const;
    [[nodiscard]] std::span<const RecipeStatus> Failures(ECS::World& world) const;
    // IsSceneSettled as EndUpdate found it. When no update of `world` ended since its reset, it is
    // IsSceneSettled: false while `world` has a recipe, true when it has none.
    [[nodiscard]] bool IsSceneSettledAtLastUpdate(ECS::World& world) const;

private:
    struct Entry
    {
        BuildState State = BuildState::Pending;
        std::string Reason;
    };
    // Keyed by the handle, so a recycled index with a new version is a new key.
    using KindEntries = FlatMap<ECS::EntityHandle, Entry>;

    // Whether the entry of `kind` is the state of `recipe`: no later kind has one.
    bool Counts(size_t kind, ECS::EntityHandle recipe) const;
    const Entry* Find(const ECS::World& world, ECS::EntityHandle recipe) const;

    std::array<KindEntries, kRecipeKindCount> m_Entries; // by RecipeKind
    std::vector<RecipeStatus> m_Failures;
    const ECS::World* m_World = nullptr;
    uint64 m_WorldResetGeneration = 0;
    // A state was set or erased since m_Failures and m_AnyWaits were collected.
    bool m_Changed = false;
    bool m_AnyWaits = false; // a recipe is Pending or Held
    bool m_SettledAtLastUpdate = false;
};

} // namespace GameEngine::SplineRecipes
