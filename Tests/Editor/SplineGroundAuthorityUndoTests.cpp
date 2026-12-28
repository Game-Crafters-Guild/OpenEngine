// The ground authority's edits through the editor's undo journal: what the
// controller adds or removes lands in the journal, and undo reverts the pieces
// with their SplineGroundProvisioned marker. The row that removes a component in the
// Inspector is gray for a piece that the controller adds again. The controller and its
// test world are the module's (SplineRecipesTests); the journal and the row are the editor's.

#include <gtest/gtest.h>

#include "Editor/Entities/ComponentRemoval.h"
#include "Placement/RecipeEditorHooks.h"
#include "RecordingContextMenu.h"
#include "SplineGroundAuthorityTestWorld.h"
#include "SplineRecipes/SplineGroundAuthority.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "SplineRecipes/SplineRecipeSystem.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "ECS/ECSTemplates.h" // World's component templates: definitions, not just declarations
#include "ECS/World.h"
#include "SplineECS/SplineService.h"

#include <memory>
#include <utility>

using namespace GameEngine;
using GameEngine::Components::SplineGroundAuthority;
using namespace GameEngine::SplineGroundAuthorityTestWorld;

TEST(SplineGroundAuthority, RecipeCreatedCleanupIsUndoable)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    Editor::UndoRedoService undo;
    Rendering::MeshGPURegistry meshRegistry;
    SplineRecipes::SplineRecipeSystem recipes(nullptr, meshRegistry);
    Editor::RecipeEditorHooks journal(&undo, recipes);
    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, &journal);
    ASSERT_NE(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);

    auto* live = world.GetComponentForWrite<Components::SplineExtrude>(run);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::None;
    controller.Update(world, &journal);

    EXPECT_EQ(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::SplineGroundProvisioned>(run), nullptr)
        << "the ledger leaves with the pieces it records";
    ASSERT_TRUE(undo.CanUndo()) << "recipe-created cleanup must land in the undo journal";

    undo.Undo();

    const auto* flatten = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(flatten, nullptr) << "undo must restore the removed pieces";
    EXPECT_EQ(flatten->Blend, Components::TerrainModifierBlend::Average);
    EXPECT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);
    EXPECT_NE(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr);
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(marker, nullptr) << "undo must restore the provenance ledger with the pieces";
    EXPECT_TRUE(marker->Flatten && marker->Claim && marker->Volume);
}

TEST(SplineGroundAuthority, TheInspectorGraysOutTheRemovalOfAPieceThatComesBack)
{
    constexpr uint32_t kRemoveCommand = 7;
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    world.AddComponentImmediate(run, Components::SplineExtrude{});
    SplineRecipes::SplineGroundAuthorityController{}.Update(world, nullptr);
    ASSERT_NE(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);

    ContextMenuBuilder builder;
    Editor::AddComponentRemovalItem(builder, world, run, ECS::GetComponentTypeId<Components::TerrainFlattenEffect>(),
                                    "Flatten", kRemoveCommand);
    Editor::AddComponentRemovalItem(builder, world, run, ECS::GetComponentTypeId<Components::SplineExtrude>(),
                                    "Spline Extrude", kRemoveCommand + 1);
    EditorTesting::RecordingContextMenu menu;
    builder.Build(&menu);
    EXPECT_FALSE(menu.IsEnabled("Remove Flatten Component"));
    EXPECT_EQ(menu.TooltipOf("Remove Flatten Component"),
              "Made by the Spline Extrude. Switch it off with the dot in the header instead.");
    EXPECT_TRUE(menu.IsEnabled("Remove Spline Extrude Component"));
    EXPECT_EQ(menu.TooltipOf("Remove Spline Extrude Component"), "");
    EXPECT_EQ(menu.CommandOf("Remove Spline Extrude Component"), kRemoveCommand + 1);
}

TEST(SplineGroundAuthority, OwnsToGradesRemovesOnlyARecipeCreatedClaim)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    Editor::UndoRedoService undo;
    Rendering::MeshGPURegistry meshRegistry;
    SplineRecipes::SplineRecipeSystem recipes(nullptr, meshRegistry);
    Editor::RecipeEditorHooks journal(&undo, recipes);
    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, &journal);
    ASSERT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);

    auto* live = world.GetComponentForWrite<Components::SplineExtrude>(run);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::Grades;
    controller.Update(world, &journal);

    EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr)
        << "the recipe-created claim comes off when the authority stops owning";
    const auto* flatten = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(flatten, nullptr);
    EXPECT_TRUE(flatten->RespectClaims) << "a graded run defers to claims again";
    EXPECT_TRUE(Components::EffectPoolName(*flatten).empty());
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(marker, nullptr);
    EXPECT_FALSE(marker->Claim);
    EXPECT_TRUE(marker->Flatten && marker->Volume);

    ASSERT_TRUE(undo.CanUndo());
    undo.Undo();
    EXPECT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr)
        << "undo must restore the claim";
    const auto* restored = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->Claim);
}

TEST(SplineGroundAuthority, APavedAreaTurnedOffComesBackOnUndoWithItsGrassAndPaint)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    Editor::UndoRedoService undo;
    Rendering::MeshGPURegistry meshRegistry;
    SplineRecipes::SplineRecipeSystem recipes(nullptr, meshRegistry);
    Editor::RecipeEditorHooks journal(&undo, recipes);
    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, &journal);

    auto* live = world.GetComponentForWrite<Components::SplinePaving>(area);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::None;
    controller.Update(world, &journal);
    ASSERT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    ASSERT_EQ(world.GetComponent<Components::TerrainPaintLayerEffect>(area), nullptr);

    ASSERT_TRUE(undo.CanUndo());
    undo.Undo();
    EXPECT_NE(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_NE(world.GetComponent<Components::TerrainPaintLayerEffect>(area), nullptr);
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(area);
    ASSERT_NE(marker, nullptr);
    EXPECT_TRUE(marker->Grass && marker->Paint);
}

namespace
{

// The inspector's edit of a paving's Ground Authority, as one undo entry.
class SetPavingAuthority final : public Editor::IEditorCommand
{
public:
    SetPavingAuthority(ECS::World& world, ECS::EntityHandle area, SplineGroundAuthority value)
        : m_World(world), m_Area(area), m_Value(value)
    {
    }
    const char* GetName() const override { return "Change Spline Paving Ground Authority"; }
    void Do() override { Swap(); }
    void Undo() override { Swap(); }

private:
    void Swap() { std::swap(m_World.GetComponentForWrite<Components::SplinePaving>(m_Area)->GroundAuthority, m_Value); }

    ECS::World& m_World;
    ECS::EntityHandle m_Area;
    SplineGroundAuthority m_Value;
};

} // namespace

TEST(SplineGroundAuthority, PickingNoneIsOneUndoStepWithTheCleanupItCauses)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    Editor::UndoRedoService undo;
    Rendering::MeshGPURegistry meshRegistry;
    SplineRecipes::SplineRecipeSystem recipes(nullptr, meshRegistry);
    Editor::RecipeEditorHooks journal(&undo, recipes);
    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, &journal);

    undo.Execute(std::make_unique<SetPavingAuthority>(world, area, SplineGroundAuthority::None));
    controller.Update(world, &journal);
    ASSERT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "the cleanup joins the edit that caused it";
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Change Spline Paving Ground Authority");

    undo.Undo();
    controller.Update(world, &journal);
    EXPECT_EQ(world.GetComponent<Components::SplinePaving>(area)->GroundAuthority, SplineGroundAuthority::Auto);
    EXPECT_NE(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_NE(world.GetComponent<Components::TerrainModifierVolume>(area), nullptr);
    EXPECT_FALSE(undo.CanUndo());

    undo.Redo();
    controller.Update(world, &journal);
    EXPECT_EQ(world.GetComponent<Components::SplinePaving>(area)->GroundAuthority, SplineGroundAuthority::None);
    EXPECT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(area), nullptr);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

TEST(SplineGroundAuthority, UndoOfPickingOwnsRemovesWhatItProvisionedAndKeepsTheRedo)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    Components::SplinePaving none{};
    none.GroundAuthority = SplineGroundAuthority::None;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), none);

    Editor::UndoRedoService undo;
    Rendering::MeshGPURegistry meshRegistry;
    SplineRecipes::SplineRecipeSystem recipes(nullptr, meshRegistry);
    Editor::RecipeEditorHooks journal(&undo, recipes);
    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, &journal);
    ASSERT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);

    undo.Execute(std::make_unique<SetPavingAuthority>(world, area, SplineGroundAuthority::Owns));
    controller.Update(world, &journal);
    ASSERT_NE(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "the provisioning joins the edit that caused it";

    undo.Undo();
    controller.Update(world, &journal);
    EXPECT_EQ(world.GetComponent<Components::SplinePaving>(area)->GroundAuthority, SplineGroundAuthority::None);
    EXPECT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::SplineGroundProvisioned>(area), nullptr);
    EXPECT_EQ(undo.GetUndoCount(), 0u) << "the undo adds no entry";
    EXPECT_TRUE(undo.CanRedo());

    undo.Redo();
    controller.Update(world, &journal);
    EXPECT_EQ(world.GetComponent<Components::SplinePaving>(area)->GroundAuthority, SplineGroundAuthority::Owns);
    EXPECT_NE(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(area), nullptr);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

namespace
{

// The author's delete of a Flatten in the Inspector, as one undo entry.
class DeleteFlatten final : public Editor::IEditorCommand
{
public:
    DeleteFlatten(ECS::World& world, ECS::EntityHandle recipe)
        : m_World(world), m_Recipe(recipe), m_Deleted(*world.GetComponent<Components::TerrainFlattenEffect>(recipe))
    {
    }
    const char* GetName() const override { return "Remove Terrain Flatten"; }
    void Do() override { m_World.RemoveComponentImmediate<Components::TerrainFlattenEffect>(m_Recipe); }
    void Undo() override { m_World.AddComponentImmediate(m_Recipe, m_Deleted); }

private:
    ECS::World& m_World;
    ECS::EntityHandle m_Recipe;
    Components::TerrainFlattenEffect m_Deleted;
};

} // namespace

TEST(SplineGroundAuthority, UndoOfADeletedFlattenBringsBackTheTunedOne)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    Editor::UndoRedoService undo;
    Rendering::MeshGPURegistry meshRegistry;
    SplineRecipes::SplineRecipeSystem recipes(nullptr, meshRegistry);
    Editor::RecipeEditorHooks journal(&undo, recipes);
    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, &journal);
    world.GetComponentForWrite<Components::TerrainFlattenEffect>(area)->TargetHeight = 2.5f;
    const auto heightOffset = [&world, area]
    {
        const auto* flatten = world.GetComponent<Components::TerrainFlattenEffect>(area);
        return flatten ? flatten->TargetHeight : -1.0f;
    };

    undo.Execute(std::make_unique<DeleteFlatten>(world, area));
    controller.Update(world, &journal);
    EXPECT_EQ(heightOffset(), 0.0f) << "the recipe's own Flatten comes back, not the tuned one";
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "the repair joins the delete";

    undo.Undo();
    controller.Update(world, &journal);
    EXPECT_EQ(heightOffset(), 2.5f);
    EXPECT_FALSE(undo.CanUndo());
    EXPECT_TRUE(undo.CanRedo());

    undo.Redo();
    EXPECT_EQ(heightOffset(), 0.0f) << "the redo brings the repair";
    controller.Update(world, &journal);
    EXPECT_EQ(heightOffset(), 0.0f);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}
