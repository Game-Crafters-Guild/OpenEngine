// What a spline recipe's declared ground authority provisions, and the one thing
// that has to be true of it: a run that says "grade the ground" must bake the
// SAME heightfield as the volume-plus-pooled-flatten an author would have placed
// by hand. Auto-provisioning that produced a nearly-identical region would be
// worse than none — the hand-authored path is the one the terrain modifier tests
// pin, and a second shape reaching the bake by a different route is a second
// thing to keep correct forever.

#include <gtest/gtest.h>

#include "SplineRecipes/RecipeControllers.h"
#include "SplineRecipes/SplineExtrudeSanitize.h"
#include "SplineRecipes/SplineGroundAuthority.h"
#include "SplineRecipes/Wake/RecipeSignals.h"
#include "EngineLogCapture.h"
#include "SplineGroundAuthorityTestWorld.h"

#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h" // World's component templates: definitions, not just declarations
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SplineECS/SplineService.h"
#include "SplineECS/Systems/SplineExtractionSystem.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using GameEngine::Components::SplineGroundAuthority;
using namespace GameEngine::SplineGroundAuthorityTestWorld;

// ---------------------------------------------------- what Auto resolves to --

TEST(SplineGroundAuthority, AutoReadsTheAnswerOffTheCrossSection)
{
    Components::SplineExtrude path{};
    path.Profile = Components::SplineExtrudeProfile::Bevel;
    EXPECT_EQ(Components::ResolveGroundAuthority(path), SplineGroundAuthority::Grades);

    Components::SplineExtrude road{};
    road.Profile = Components::SplineExtrudeProfile::Crown;
    EXPECT_EQ(Components::ResolveGroundAuthority(road), SplineGroundAuthority::Owns);

    // Water is a Bevel too, and the profile ALONE would have it grade the bed to
    // its own waterline — flattening the basin the fill needs in order to find
    // where the water reaches. WidthMode has to win, and this is why.
    Components::SplineExtrude water{};
    water.Profile = Components::SplineExtrudeProfile::Bevel;
    water.WidthMode = Components::SplineExtrudeWidthMode::FitToBanks;
    EXPECT_EQ(Components::ResolveGroundAuthority(water), SplineGroundAuthority::None)
        << "a filled water region READS the ground; grading it would remove the bed";

    // An explicit choice is never overridden, including back to None on a road.
    Components::SplineExtrude explicitNone{};
    explicitNone.Profile = Components::SplineExtrudeProfile::Crown;
    explicitNone.GroundAuthority = SplineGroundAuthority::None;
    EXPECT_EQ(Components::ResolveGroundAuthority(explicitNone), SplineGroundAuthority::None);
}

// A NEW profile must decide what it does to the ground. The switch in
// ResolveGroundAuthority falls through to None, which grades nothing and says
// nothing -- the one outcome an author cannot debug -- so this walks the
// REFLECTED enum table (what the scanner emits from the enum declaration) and
// fails by NAME on any profile the resolver has not been taught.
//
// The table is the forcing function a `Count` enumerator would have been. Count
// cannot be used here: SplineExtrudeProfile is reflected into the inspector's
// dropdown and a sentinel would offer itself there as a profile to pick.
TEST(SplineGroundAuthority, EveryDeclaredProfileDecidesWhatItDoesToTheGround)
{
    const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<Components::SplineExtrude>();
    const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(typeId);
    ASSERT_FALSE(fields.empty()) << "SplineExtrude carries no reflection; this gate is blind";

    const ECS::FieldInfo* profile = nullptr;
    for (const ECS::FieldInfo& f : fields)
        if (f.Name == "Profile")
            profile = &f;
    ASSERT_NE(profile, nullptr) << "SplineExtrude has no reflected Profile field";
    ASSERT_FALSE(profile->EnumNames.empty()) << "Profile carries no enum table to walk";

    EXPECT_EQ(static_cast<int32>(profile->EnumNames.size()),
              Components::kSplineExtrudeProfileCount)
        << "kSplineExtrudeProfileCount is hand-maintained and has drifted from the enum the "
           "build-time scanner actually saw. That drift is expected and is the point: adding an "
           "enumerator does not move the constant, so the static_assert beside it stays green and "
           "THIS is the gate. Bump the constant and teach ResolveGroundAuthority the new profile.";

    for (const ECS::EnumNameValue& entry : profile->EnumNames)
    {
        Components::SplineExtrude recipe{};
        recipe.Profile = static_cast<Components::SplineExtrudeProfile>(entry.Value);
        recipe.WidthMode = Components::SplineExtrudeWidthMode::Channel;
        const SplineGroundAuthority resolved = Components::ResolveGroundAuthority(recipe);

        if (entry.Name == "Bevel")
            EXPECT_EQ(resolved, SplineGroundAuthority::Grades) << "path grades";
        else if (entry.Name == "Crown")
            EXPECT_EQ(resolved, SplineGroundAuthority::Owns) << "road grades and owns";
        else
            ADD_FAILURE() << "SplineExtrudeProfile::" << entry.Name << " has no decided ground "
                             "authority. It currently resolves to " << static_cast<int>(resolved)
                          << " by falling through the switch, which is silent. Teach "
                             "ResolveGroundAuthority what this profile does to the terrain and "
                             "add it here.";
    }
}

// ------------------------------------------------------------- the parity --

TEST(SplineGroundAuthority, AProvisionedPathBakesTheSameGroundAsAHandAuthoredPooledFlatten)
{
    // ARM A: a path recipe and nothing else. Nobody opens the terrain effects.
    std::vector<float32> provisioned;
    {
        ScopedTerrainService terrainScope;
        ScopedSplineService splineScope;
        auto& terrainSvc = TerrainService::Get();
        const TerrainHandle handle = CreateBakedTerrain(terrainSvc);
        ECS::World world;
        CreateTerrainEntity(world, handle);

        const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
        Components::SplineExtrude recipe{};
        recipe.Profile = Components::SplineExtrudeProfile::Bevel;
        world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

        SplineRecipes::SplineGroundAuthorityController controller;
        controller.Update(world, nullptr);
        provisioned = BakeWorld(world, terrainSvc, handle);
    }

    // ARM B: the volume and pooled flatten an author places by hand, at the
    // values the provisioning writes. Written out rather than read back off arm
    // A, so a provisioning that quietly changed a default has to move BOTH arms
    // or fail. RespectClaims is spelled out for that reason: the component
    // defaults it FALSE and a path provisions it TRUE.
    std::vector<float32> handAuthored;
    {
        ScopedTerrainService terrainScope;
        ScopedSplineService splineScope;
        auto& terrainSvc = TerrainService::Get();
        const TerrainHandle handle = CreateBakedTerrain(terrainSvc);
        ECS::World world;
        CreateTerrainEntity(world, handle);

        const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
        Components::TerrainModifierVolume volume{};
        volume.Shape = Components::TerrainVolumeShape::SplinePath;
        volume.Falloff = SplineRecipes::kProvisionedRunFade;
        volume.Priority = SplineRecipes::kGradedRunPriority;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(run, volume);

        Components::TerrainFlattenEffect flatten{};
        flatten.Blend = Components::TerrainModifierBlend::Average;
        flatten.UseVolumeHeight = true;
        flatten.TargetHeight = 0.0f;
        flatten.RespectClaims = true;
        // PoolGroup left blank: a path belongs to the SHARED pool.
        world.AddComponentImmediate<Components::TerrainFlattenEffect>(run, flatten);

        handAuthored = BakeWorld(world, terrainSvc, handle);
    }

    ASSERT_EQ(provisioned.size(), handAuthored.size());
    ASSERT_FALSE(provisioned.empty());
    EXPECT_EQ(0, std::memcmp(provisioned.data(), handAuthored.data(),
                             provisioned.size() * sizeof(float32)))
        << "a provisioned run must be the hand-authored one to the BIT, not merely close";

    // Both actually graded, so the agreement is not two untouched heightfields
    // matching. BaseSource::Flat means the bake refills the base to zero, so a
    // run that did nothing would leave 0 here rather than the run's height.
    const std::size_t centre =
        static_cast<std::size_t>(kHeightmapDim / 2) * kHeightmapDim + kHeightmapDim / 2;
    EXPECT_NEAR(provisioned[centre] * kHeightScale, kRunGrade, 1e-3f)
        << "the run must have graded the ground to its own height";
}

// ------------------------------------------------ what each authority writes --

TEST(SplineGroundAuthority, APathProvisionsAPooledFlattenInTheSharedPoolAndNoClaim)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Bevel;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    const auto* volume = world.GetComponent<Components::TerrainModifierVolume>(run);
    ASSERT_NE(volume, nullptr);
    EXPECT_EQ(volume->Shape, Components::TerrainVolumeShape::SplinePath);
    EXPECT_FLOAT_EQ(volume->Priority, SplineRecipes::kGradedRunPriority);

    const auto* flatten = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(flatten, nullptr);
    EXPECT_EQ(flatten->Blend, Components::TerrainModifierBlend::Average)
        << "the blend is what engages pooling at all: on any other blend the pool group and the "
           "claim flag below are fields nothing reads";
    EXPECT_TRUE(Components::EffectPoolName(*flatten).empty())
        << "a path belongs to the SHARED pool, which is the unnamed one — a generated name here "
           "would put every path in a system of its own and undo the blend-by-default slice";
    EXPECT_TRUE(flatten->UseVolumeHeight);
    EXPECT_TRUE(flatten->RespectClaims);
    EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);
}

// A run saved with the retired Rectangle profile loads as a path (its Profile
// line is kept as text), and Auto on a path grades. What its author drew was a
// wall, so the controller leaves its ground alone: no volume, no flatten. The
// same run without the kept line provisions the path's flatten (the test above).
TEST(SplineGroundAuthority, ARunSavedAsTheRetiredWallProfileIsLeftUngraded)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    world.AddComponentImmediate<Components::SplineExtrude>(run, Components::SplineExtrude{});
    ECS::PreservedField kept;
    kept.Component = "SplineExtrude";
    kept.Field = "Profile";
    kept.RawText = "Rectangle";
    world.GetUnresolvedComponents().AddField(run, std::move(kept));
    ASSERT_TRUE(SplineRecipes::CarriesRetiredWallProfile(world, run));

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
}

TEST(SplineGroundAuthority, ARoadProvisionsAClaimAndAPoolThatDoesNotDeferToIt)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    const auto* flatten = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(flatten, nullptr);
    EXPECT_EQ(flatten->Blend, Components::TerrainModifierBlend::Average);
    EXPECT_EQ(Components::EffectPoolName(*flatten),
              std::string_view(SplineRecipes::kOwnedRunGroupName));
    EXPECT_FALSE(flatten->RespectClaims)
        << "a road's pool reads ownership at its flush, by which time its OWN claim is in place; "
           "a road that deferred would hold itself off its own carriageway";
    EXPECT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);

    const auto* volume = world.GetComponent<Components::TerrainModifierVolume>(run);
    ASSERT_NE(volume, nullptr);
    EXPECT_LT(volume->Priority, SplineRecipes::kGradedRunPriority)
        << "a claim only holds ground against pools that flush AFTER it, so an owning run must "
           "sort below the graded runs that stop at it";
}

TEST(SplineGroundAuthority, ARoadThatOwnsItsGroundClearsItsGrassAndPaintsItDirt)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    const auto* grass = world.GetComponent<Components::TerrainGrassEffect>(run);
    ASSERT_NE(grass, nullptr);
    EXPECT_EQ(grass->DensityScale, 0.0f);
    const auto* paint = world.GetComponent<Components::TerrainPaintLayerEffect>(run);
    ASSERT_NE(paint, nullptr);
    ASSERT_LT(paint->LayerIndex, Terrain::kTerrainLayerRoleCount);
    EXPECT_STREQ(Terrain::kTerrainLayerRoleNames[paint->LayerIndex], "Dirt");
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(marker, nullptr);
    EXPECT_TRUE(marker->Grass && marker->Paint);
}

TEST(SplineGroundAuthority, ARoadMovedToGradesDropsItsGrassAndPaint)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    ASSERT_NE(world.GetComponent<Components::TerrainGrassEffect>(run), nullptr);
    world.GetComponentForWrite<Components::SplineExtrude>(run)->GroundAuthority = SplineGroundAuthority::Grades;
    controller.Update(world, nullptr);

    EXPECT_NE(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGrassEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainPaintLayerEffect>(run), nullptr);
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(marker, nullptr);
    EXPECT_FALSE(marker->Grass || marker->Paint);
}

// ------------------------------------------------------ lifecycle contracts --

TEST(SplineGroundAuthority, SteadyStateWritesNothing)
{
    // The controller ticks every frame. A write it did not need would stamp the
    // effect's column, wake the terrain modifier system's change gate and re-bake
    // the run's region — every frame, forever. So the second sweep must be inert,
    // and the gather counter is the instrument that can tell.
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    auto& terrainSvc = TerrainService::Get();
    const TerrainHandle handle = CreateBakedTerrain(terrainSvc);
    ECS::World world;
    CreateTerrainEntity(world, handle);

    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    TerrainModifierSystem system;
    controller.Update(world, nullptr);
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f); // settle any first-run gather

    const uint64 gathersBefore = TerrainModifierSystem::GetGatherCount();
    for (int i = 0; i < 5; ++i)
    {
        controller.Update(world, nullptr);
        system.Update(world, 1.0f / 60.0f);
    }
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersBefore)
        << "an unchanged recipe must not re-provision; each rewrite is a re-bake of the run";
}

TEST(SplineGroundAuthority, TurningTheAuthorityOffRemovesWhatItProvisioned)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    ASSERT_NE(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);

    auto* live = world.GetComponentForWrite<Components::SplineExtrude>(run);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::None;
    controller.Update(world, nullptr);

    EXPECT_EQ(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr)
        << "a volume with no effect still costs the gather a resolved spline every run";
}

TEST(SplineGroundAuthority, TurningAPathOffRemovesWhatItProvisioned)
{
    // The Grades arm of the same transition, separately, because a path carries
    // NO claim: the teardown asks the world to drop a component the entity never
    // held, and the Owns arm above cannot reach that case.
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Bevel;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    ASSERT_NE(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
    ASSERT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);

    auto* live = world.GetComponentForWrite<Components::SplineExtrude>(run);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::None;
    controller.Update(world, nullptr);

    EXPECT_EQ(world.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr);
}

// ------------------------------------------------------ provenance contracts --

TEST(SplineGroundAuthority, ProvisioningRecordsWhichPiecesTheRecipeCreated)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Crown;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(marker, nullptr) << "creation must leave a provenance ledger, or cleanup cannot "
                                  "tell the recipe's pieces from the author's";
    EXPECT_TRUE(marker->Flatten);
    EXPECT_TRUE(marker->Claim);
    EXPECT_TRUE(marker->Volume);
}

TEST(SplineGroundAuthority, HandAuthoredEffectsSurviveTheAuthorityTurningOff)
{
    // The trio an author placed by hand, adopted on first sight. Toggling the
    // authority off must remove NOTHING: the recipe created none of it, and
    // deleting authored work without undo is the defect this contract closes.
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Bevel;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::SplinePath;
    volume.Falloff = 9.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(run, volume);
    Components::TerrainFlattenEffect flatten{};
    flatten.Blend = Components::TerrainModifierBlend::Average;
    std::memcpy(flatten.PoolGroup, "Aqueduct", 8);
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(run, flatten);
    world.AddComponentImmediate<Components::TerrainGroundClaimEffect>(
        run, Components::TerrainGroundClaimEffect{});

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr); // first sight: adopts

    auto* live = world.GetComponentForWrite<Components::SplineExtrude>(run);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::None;
    controller.Update(world, nullptr);

    const auto* after = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(after, nullptr) << "a hand-authored flatten was deleted by an authority toggle";
    EXPECT_EQ(Components::EffectPoolName(*after), std::string_view("Aqueduct"));
    EXPECT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);
    ASSERT_NE(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::TerrainModifierVolume>(run)->Falloff, 9.0f);
}

TEST(SplineGroundAuthority, GradesDoesNotRewriteAHandAuthoredFlattensBlend)
{
    // A recipe that leaves the ground alone first (authority None), so the
    // controller's record exists and the flatten added afterwards is
    // unambiguously the author's. The authority then moves to Grades: the recipe
    // provisions the volume it is missing, and must leave the author's flatten
    // exactly as written.
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.GroundAuthority = SplineGroundAuthority::None;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr); // records authority None, provisions nothing

    Components::TerrainFlattenEffect flatten{};
    flatten.Blend = Components::TerrainModifierBlend::Set;
    flatten.TargetHeight = 42.0f;
    std::memcpy(flatten.PoolGroup, "Plaza", 5);
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(run, flatten);

    auto* live = world.GetComponentForWrite<Components::SplineExtrude>(run);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::Grades;
    controller.Update(world, nullptr);

    const auto* after = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->Blend, Components::TerrainModifierBlend::Set)
        << "Grades rewrote a hand-authored flatten's blend";
    EXPECT_EQ(Components::EffectPoolName(*after), std::string_view("Plaza"));
    EXPECT_FLOAT_EQ(after->TargetHeight, 42.0f);

    // The recipe still provisions what is missing, and only that.
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(run);
    ASSERT_NE(marker, nullptr);
    EXPECT_FALSE(marker->Flatten) << "the author's flatten must not be adopted into the ledger";
    EXPECT_TRUE(marker->Volume);
    ASSERT_NE(world.GetComponent<Components::TerrainModifierVolume>(run), nullptr);
}

TEST(SplineGroundAuthority, AnExistingSceneIsAdoptedRatherThanRewritten)
{
    // A scene loads with its effects already on disk. The first sweep must record
    // what it finds and write nothing — a rewrite would stamp every run's column
    // on every scene open and re-bake the whole road network for nothing.
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle run = CreateRun(world, SplineECS::SplineService::Get(), 0.0f);
    Components::SplineExtrude recipe{};
    recipe.Profile = Components::SplineExtrudeProfile::Bevel;
    world.AddComponentImmediate<Components::SplineExtrude>(run, recipe);

    // Authored state that does NOT match what provisioning would write: a tuned
    // pool group name and a fade the author widened.
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::SplinePath;
    volume.Falloff = 9.0f;
    volume.Priority = SplineRecipes::kGradedRunPriority;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(run, volume);
    Components::TerrainFlattenEffect flatten{};
    flatten.Blend = Components::TerrainModifierBlend::Average;
    std::memcpy(flatten.PoolGroup, "Aqueduct", 8);
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(run, flatten);

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    const auto* after = world.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(Components::EffectPoolName(*after), std::string_view("Aqueduct"))
        << "adoption keeps what the author tuned; the inspector shows the real field, so what is "
           "displayed is always what is baking";
    EXPECT_FLOAT_EQ(world.GetComponent<Components::TerrainModifierVolume>(run)->Falloff, 9.0f);
}

TEST(SplineGroundAuthority, ASceneSwapAdoptsTheIncomingSceneAfterShutdown)
{
    // A scene swap clears the world and can restart entity versions, so a run in the
    // incoming scene can carry the very handle a run in the outgoing scene had.
    // After Shutdown the controller holds no record for that handle and adopts
    // the incoming run instead of rewriting it with the outgoing run's authority.
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    auto& splines = SplineECS::SplineService::Get();
    SplineRecipes::SplineGroundAuthorityController controller;

    ECS::EntityHandle outgoingRun;
    {
        ECS::World outgoing;
        outgoingRun = CreateRun(outgoing, splines, 0.0f);
        Components::SplineExtrude road{};
        road.GroundAuthority = SplineGroundAuthority::Owns;
        outgoing.AddComponentImmediate<Components::SplineExtrude>(outgoingRun, road);
        controller.Update(outgoing, nullptr);
    }
    controller.Shutdown();

    ECS::World incoming;
    const ECS::EntityHandle run = CreateRun(incoming, splines, 0.0f);
    ASSERT_EQ(run, outgoingRun) << "the swap must recycle the outgoing run's handle for this "
                                   "test to reach the stale-record path";
    Components::SplineExtrude path{};
    path.GroundAuthority = SplineGroundAuthority::Grades;
    incoming.AddComponentImmediate<Components::SplineExtrude>(run, path);

    // The incoming run's saved, recipe-created pieces, with a pool group the
    // recipe would rewrite if it re-provisioned instead of adopting.
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::SplinePath;
    volume.Priority = SplineRecipes::kGradedRunPriority;
    incoming.AddComponentImmediate<Components::TerrainModifierVolume>(run, volume);
    Components::TerrainFlattenEffect flatten{};
    flatten.Blend = Components::TerrainModifierBlend::Average;
    std::memcpy(flatten.PoolGroup, "Aqueduct", 8);
    incoming.AddComponentImmediate<Components::TerrainFlattenEffect>(run, flatten);
    Components::SplineGroundProvisioned owned{};
    owned.Flatten = true;
    owned.Volume = true;
    incoming.AddComponentImmediate<Components::SplineGroundProvisioned>(run, owned);

    controller.Update(incoming, nullptr);

    const auto* after = incoming.GetComponent<Components::TerrainFlattenEffect>(run);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(Components::EffectPoolName(*after), std::string_view("Aqueduct"))
        << "a record surviving the swap made the incoming run look like an authority change "
           "and rewrote it on load";
}

// ------------------------------------------------------------ a paved area --

TEST(SplineGroundAuthority, APavedAreaOnAutoOwnsItsGroundOnASplineAreaVolumeAndClearsAndPaintsIt)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    const auto* volume = world.GetComponent<Components::TerrainModifierVolume>(area);
    ASSERT_NE(volume, nullptr);
    EXPECT_EQ(volume->Shape, Components::TerrainVolumeShape::SplineArea);
    EXPECT_EQ(volume->Priority, SplineRecipes::kOwnedRunPriority);
    const auto* flatten = world.GetComponent<Components::TerrainFlattenEffect>(area);
    ASSERT_NE(flatten, nullptr);
    EXPECT_EQ(flatten->Blend, Components::TerrainModifierBlend::Average);
    EXPECT_EQ(Components::EffectPoolName(*flatten), std::string_view(SplineRecipes::kOwnedRunGroupName));
    EXPECT_FALSE(flatten->RespectClaims);
    EXPECT_NE(world.GetComponent<Components::TerrainGroundClaimEffect>(area), nullptr);
    const auto* grass = world.GetComponent<Components::TerrainGrassEffect>(area);
    ASSERT_NE(grass, nullptr);
    EXPECT_EQ(grass->HeightScale, 0.0f);
    EXPECT_EQ(grass->DensityScale, 0.0f);
    EXPECT_EQ(grass->GroundDarkeningScale, 0.0f);
    const auto* paint = world.GetComponent<Components::TerrainPaintLayerEffect>(area);
    ASSERT_NE(paint, nullptr);
    ASSERT_LT(paint->LayerIndex, Terrain::kTerrainLayerRoleCount);
    EXPECT_STREQ(Terrain::kTerrainLayerRoleNames[paint->LayerIndex], "Dirt");
    EXPECT_TRUE(paint->Replace);
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(area);
    ASSERT_NE(marker, nullptr);
    EXPECT_TRUE(marker->Volume && marker->Flatten && marker->Claim && marker->Grass && marker->Paint);
}

TEST(SplineGroundAuthority, APavedAreaGradesTheGroundInsideItsRimToTheRimsHeight)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    auto& terrainSvc = TerrainService::Get();
    const TerrainHandle handle = CreateBakedTerrain(terrainSvc);
    ECS::World world;
    CreateTerrainEntity(world, handle);
    CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    const std::vector<float32> baked = BakeWorld(world, terrainSvc, handle);

    const std::size_t centre = static_cast<std::size_t>(kHeightmapDim / 2) * kHeightmapDim + kHeightmapDim / 2;
    EXPECT_NEAR(baked[centre] * kHeightScale, kRunGrade, 1e-3f);
}

TEST(SplineGroundAuthority, APavedAreaOnNoneAndAPavingOnARoadProvisionNothing)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    Components::SplinePaving none{};
    none.GroundAuthority = SplineGroundAuthority::None;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), none);
    const ECS::EntityHandle road = CreatePavedArea(world, SplineECS::SplineService::Get(), {});
    world.AddComponentImmediate(road, Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Road});

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);

    for (const ECS::EntityHandle e : {area, road})
    {
        EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(e), nullptr);
        EXPECT_EQ(world.GetComponent<Components::TerrainFlattenEffect>(e), nullptr);
        EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(e), nullptr);
        EXPECT_EQ(world.GetComponent<Components::TerrainGrassEffect>(e), nullptr);
        EXPECT_EQ(world.GetComponent<Components::TerrainPaintLayerEffect>(e), nullptr);
        EXPECT_EQ(world.GetComponent<Components::SplineGroundProvisioned>(e), nullptr);
    }
}

TEST(SplineGroundAuthority, TurningAPavedAreaOffRemovesEveryPieceItProvisioned)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    ASSERT_NE(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);

    auto* live = world.GetComponentForWrite<Components::SplinePaving>(area);
    ASSERT_NE(live, nullptr);
    live->GroundAuthority = SplineGroundAuthority::None;
    controller.Update(world, nullptr);

    EXPECT_EQ(world.GetComponent<Components::TerrainModifierVolume>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainFlattenEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainPaintLayerEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::SplineGroundProvisioned>(area), nullptr);
}

TEST(SplineGroundAuthority, APavedAreaMovedToGradesDropsItsGrassAndPaintAndKeepsItsGrade)
{
    ScopedTerrainService terrainScope;
    ScopedSplineService splineScope;
    ECS::World world;
    const ECS::EntityHandle area = CreatePavedArea(world, SplineECS::SplineService::Get(), {});

    SplineRecipes::SplineGroundAuthorityController controller;
    controller.Update(world, nullptr);
    world.GetComponentForWrite<Components::SplinePaving>(area)->GroundAuthority = SplineGroundAuthority::Grades;
    controller.Update(world, nullptr);

    EXPECT_NE(world.GetComponent<Components::TerrainModifierVolume>(area), nullptr);
    EXPECT_NE(world.GetComponent<Components::TerrainFlattenEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGroundClaimEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainGrassEffect>(area), nullptr);
    EXPECT_EQ(world.GetComponent<Components::TerrainPaintLayerEffect>(area), nullptr);
    const auto* marker = world.GetComponent<Components::SplineGroundProvisioned>(area);
    ASSERT_NE(marker, nullptr);
    EXPECT_TRUE(marker->Volume && marker->Flatten);
    EXPECT_FALSE(marker->Claim || marker->Grass || marker->Paint);
}

// Each case lets the controller come to rest first, so only the named input can say that the recipe changed.
struct GroundAuthorityAtRest : ::testing::Test
{
    void Settle()
    {
        for (int32 update = 0; update < 3; ++update)
            Controller.Update(World, nullptr);
    }
    bool Grades(ECS::EntityHandle recipe) const
    {
        return World.GetComponent<Components::TerrainFlattenEffect>(recipe) != nullptr;
    }
    void RemovePieces(ECS::EntityHandle recipe)
    {
        World.RemoveComponentImmediate<Components::TerrainFlattenEffect>(recipe);
        World.RemoveComponentImmediate<Components::TerrainModifierVolume>(recipe);
        World.RemoveComponentImmediate<Components::SplineGroundProvisioned>(recipe);
    }
    ECS::EntityHandle CreateGradedRun()
    {
        const ECS::EntityHandle run = CreateRun(World, SplineECS::SplineService::Get(), 0.0f);
        World.AddComponentImmediate(run, Components::SplineExtrude{});
        Settle();
        return run;
    }
    // A road owns its ground, with a Ground Claim.
    ECS::EntityHandle CreateRoad()
    {
        const ECS::EntityHandle road = CreateRun(World, SplineECS::SplineService::Get(), 0.0f);
        Components::SplineExtrude crown{};
        crown.Profile = Components::SplineExtrudeProfile::Crown;
        World.AddComponentImmediate(road, crown);
        Settle();
        return road;
    }

    ScopedTerrainService Terrain;
    ScopedSplineService Splines;
    ECS::World World;
    SplineRecipes::SplineGroundAuthorityController Controller;
};

TEST_F(GroundAuthorityAtRest, APavingThatIsTurnedOffLeavesItsGround)
{
    const ECS::EntityHandle area = CreatePavedArea(World, SplineECS::SplineService::Get(), {});
    Settle();
    ASSERT_TRUE(Grades(area));
    World.GetComponentForWrite<Components::SplinePaving>(area)->GroundAuthority = SplineGroundAuthority::None;
    Controller.Update(World, nullptr);
    EXPECT_FALSE(Grades(area));
}

TEST_F(GroundAuthorityAtRest, AMemberThatBecomesAnAreaGetsItsGround)
{
    const ECS::EntityHandle area = CreatePavedArea(World, SplineECS::SplineService::Get(), {});
    World.GetComponentForWrite<Components::SplineNetworkMember>(area)->Kind = Components::SplineNetworkMemberKind::Road;
    Settle();
    ASSERT_FALSE(Grades(area));
    World.GetComponentForWrite<Components::SplineNetworkMember>(area)->Kind = Components::SplineNetworkMemberKind::Area;
    Controller.Update(World, nullptr);
    EXPECT_TRUE(Grades(area));
}

// A recipe that leaves writes no column that a sweep reads: without a sweep its record stays, and the recipe that comes
// back gets no ground.
TEST_F(GroundAuthorityAtRest, ARunThatLeavesAndComesBackGetsItsGround)
{
    const ECS::EntityHandle run = CreateGradedRun();
    ASSERT_TRUE(Grades(run));
    World.RemoveComponentImmediate<Components::SplineExtrude>(run);
    RemovePieces(run);
    Controller.Update(World, nullptr);
    World.AddComponentImmediate(run, Components::SplineExtrude{});
    Controller.Update(World, nullptr);
    EXPECT_TRUE(Grades(run));
}

TEST_F(GroundAuthorityAtRest, APavingThatLeavesAndComesBackGetsItsGround)
{
    const ECS::EntityHandle area = CreatePavedArea(World, SplineECS::SplineService::Get(), {});
    Settle();
    ASSERT_TRUE(Grades(area));
    World.RemoveComponentImmediate<Components::SplinePaving>(area);
    RemovePieces(area);
    Controller.Update(World, nullptr);
    World.AddComponentImmediate(area, Components::SplinePaving{});
    Controller.Update(World, nullptr);
    EXPECT_TRUE(Grades(area));
}

// Shutdown forgets the records. The update after it takes them again from the ground that stands.
TEST_F(GroundAuthorityAtRest, ARunFollowsItsAuthorityAfterAShutdown)
{
    const ECS::EntityHandle run = CreateGradedRun();
    Controller.Shutdown();
    Controller.Update(World, nullptr);
    World.GetComponentForWrite<Components::SplineExtrude>(run)->GroundAuthority = SplineGroundAuthority::None;
    Controller.Update(World, nullptr);
    EXPECT_FALSE(Grades(run));
}

constexpr const char* kRoadPieceAdvice =
    "Made by the Spline Extrude. Switch it off with the dot in the header instead.";

TEST_F(GroundAuthorityAtRest, OnlyAPieceThatAnUpdateAddsAgainHasARemovalAdvice)
{
    constexpr ECS::ComponentTypeId kFlatten = ECS::GetComponentTypeId<Components::TerrainFlattenEffect>();
    constexpr ECS::ComponentTypeId kClaim = ECS::GetComponentTypeId<Components::TerrainGroundClaimEffect>();
    const auto adviceOf = [this](ECS::EntityHandle entity, ECS::ComponentTypeId piece)
    { return SplineRecipes::SplineGroundAuthorityController::RemovalAdvice(World, entity, piece); };

    const ECS::EntityHandle road = CreateRoad();
    EXPECT_EQ(adviceOf(road, kFlatten), kRoadPieceAdvice);
    EXPECT_EQ(adviceOf(road, kClaim), kRoadPieceAdvice);
    EXPECT_EQ(adviceOf(road, ECS::GetComponentTypeId<Components::TerrainGrassEffect>()), "")
        << "a deleted grass piece stays away";

    // The marker of a road whose author added the claim by hand.
    World.GetComponentForWrite<Components::SplineGroundProvisioned>(road)->Claim = false;
    EXPECT_EQ(adviceOf(road, kClaim), "");
    EXPECT_EQ(adviceOf(road, kFlatten), kRoadPieceAdvice);

    const ECS::EntityHandle area = CreatePavedArea(World, SplineECS::SplineService::Get(), {});
    Settle();
    EXPECT_EQ(adviceOf(area, kClaim), "Made by the Spline Paving. Switch it off with the dot in the header instead.");
    World.GetComponentForWrite<Components::SplinePaving>(area)->GroundAuthority = SplineGroundAuthority::None;
    EXPECT_EQ(adviceOf(area, kClaim), "") << "None wants no claim";

    World.RemoveComponentImmediate<Components::SplineComponent>(road);
    EXPECT_EQ(adviceOf(road, kFlatten), "") << "no update visits a recipe without its spline";
}

TEST_F(GroundAuthorityAtRest, TheRemovalAdviceOfAPieceThatIsOffDoesNotAskToSwitchItOff)
{
    constexpr const char* kOffAdvice = "Made by the Spline Extrude. It is off, so it has no effect.";
    const auto adviceOf = [this](ECS::EntityHandle entity, ECS::ComponentTypeId piece)
    { return SplineRecipes::SplineGroundAuthorityController::RemovalAdvice(World, entity, piece); };
    const ECS::EntityHandle road = CreateRoad();

    World.GetComponentForWrite<Components::TerrainFlattenEffect>(road)->Enabled = false;
    EXPECT_EQ(adviceOf(road, ECS::GetComponentTypeId<Components::TerrainFlattenEffect>()), kOffAdvice);
    EXPECT_EQ(adviceOf(road, ECS::GetComponentTypeId<Components::TerrainGroundClaimEffect>()), kRoadPieceAdvice)
        << "the claim is on";
    World.GetComponentForWrite<Components::TerrainGroundClaimEffect>(road)->Enabled = false;
    EXPECT_EQ(adviceOf(road, ECS::GetComponentTypeId<Components::TerrainGroundClaimEffect>()), kOffAdvice);
}

// A Flatten or a Ground Claim that a recipe made and the author deletes.
enum class DeletedPiece
{
    Flatten,
    GroundClaim
};

struct DeletedPieceTests : GroundAuthorityAtRest, ::testing::WithParamInterface<DeletedPiece>
{
    static constexpr float32 kPathAboveRoad = 4.0f;

    // A road that owns its ground. A path beside it reaches into that ground from above, and stops at the claim.
    ECS::EntityHandle CreateRoadAndPath()
    {
        const ECS::EntityHandle road = CreateRoad();
        World.AddComponentImmediate(road, Components::MakeSceneEntityTag("road"));
        World.AddComponentImmediate(road, Components::Transform{});
        const ECS::EntityHandle path = CreateRun(World, SplineECS::SplineService::Get(), 5.0f);
        World.GetComponentForWrite<Components::WorldTransform>(path)->Position.Y = kPathAboveRoad;
        World.AddComponentImmediate(path, Components::SplineExtrude{});
        World.AddComponentImmediate(path, Components::MakeSceneEntityTag("path"));
        World.AddComponentImmediate(path, Components::Transform{});
        Settle();
        return road;
    }

    void Delete(ECS::EntityHandle recipe)
    {
        if (GetParam() == DeletedPiece::Flatten)
            World.RemoveComponentImmediate<Components::TerrainFlattenEffect>(recipe);
        else
            World.RemoveComponentImmediate<Components::TerrainGroundClaimEffect>(recipe);
    }
    bool HasPiece(const ECS::World& world, ECS::EntityHandle recipe) const
    {
        return GetParam() == DeletedPiece::Flatten
                   ? world.GetComponent<Components::TerrainFlattenEffect>(recipe) != nullptr
                   : world.GetComponent<Components::TerrainGroundClaimEffect>(recipe) != nullptr;
    }
    // What the dot in the header of the effect's section writes.
    void SwitchOff(ECS::EntityHandle recipe)
    {
        if (GetParam() == DeletedPiece::Flatten)
            World.GetComponentForWrite<Components::TerrainFlattenEffect>(recipe)->Enabled = false;
        else
            World.GetComponentForWrite<Components::TerrainGroundClaimEffect>(recipe)->Enabled = false;
    }
    bool IsThereAndOff(const ECS::World& world, ECS::EntityHandle recipe) const
    {
        return HasPiece(world, recipe) &&
               !(GetParam() == DeletedPiece::Flatten
                     ? world.GetComponent<Components::TerrainFlattenEffect>(recipe)->Enabled
                     : world.GetComponent<Components::TerrainGroundClaimEffect>(recipe)->Enabled);
    }

    // Saves the scene, opens the file in `opened` and updates it there. Returns the road of `opened`.
    ECS::EntityHandle SaveAndOpen(ECS::World& opened)
    {
        Scene::EnsureBuiltInSchemasRegistered();
        const std::filesystem::path file =
            std::filesystem::path(::testing::TempDir()) /
            ("DeletedGroundPiece" + std::to_string(static_cast<int>(GetParam())) + ".scene");
        EXPECT_TRUE(Scene::WriteSceneFile(World, file));
        EXPECT_TRUE(Scene::ReadSceneInto(opened, file, {}));
        std::filesystem::remove(file);
        SplineECS::SplineExtractionSystem{}.Update(opened, 0.0f);
        ECS::EntityHandle road;
        ECS::EntityHandle path;
        opened.Query<ECS::Read<Components::SceneEntityTag>>().Each(
            [&road, &path](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
            { (tag.View() == "road" ? road : path) = entity; });
        // No transform system runs here.
        opened.AddComponentImmediate(road, IdentityAt(0.0f, 0.0f, 0.0f));
        opened.AddComponentImmediate(path, IdentityAt(0.0f, kPathAboveRoad, 0.0f));
        SplineRecipes::SplineGroundAuthorityController controller;
        for (int32 update = 0; update < 3; ++update)
            controller.Update(opened, nullptr);
        return road;
    }

    // The ground that the pieces of `world` bake into a flat terrain.
    static std::vector<float32> GroundOf(ECS::World& world)
    {
        TerrainService& terrains = TerrainService::Get();
        const TerrainHandle terrain = CreateBakedTerrain(terrains);
        CreateTerrainEntity(world, terrain);
        std::vector<float32> ground = BakeWorld(world, terrains, terrain);
        std::vector<ECS::EntityHandle> entities;
        world.Query<ECS::Read<Components::Terrain>>().Each(
            [&entities](ECS::EntityHandle entity, const Components::Terrain&) { entities.push_back(entity); });
        for (const ECS::EntityHandle entity : entities)
            world.DestroyEntityImmediate(entity);
        terrains.DestroyTerrain(terrain);
        return ground;
    }
};

TEST_P(DeletedPieceTests, ComesBackInTheNextUpdateWithItsDefaultFields)
{
    const ECS::EntityHandle road = CreateRoadAndPath();
    const auto marker = *World.GetComponent<Components::SplineGroundProvisioned>(road);
    ASSERT_TRUE(HasPiece(World, road));
    World.GetComponentForWrite<Components::TerrainFlattenEffect>(road)->TargetHeight = 3.0f;
    World.RemoveComponentImmediate<Components::TerrainGrassEffect>(road);
    Settle();
    ASSERT_EQ(World.GetComponent<Components::TerrainGrassEffect>(road), nullptr) << "a deleted grass piece came back";

    Delete(road);
    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log);
        Controller.Update(World, nullptr);
        Logger::Log::Flush();
    }
    ASSERT_TRUE(HasPiece(World, road));
    EXPECT_EQ(std::ranges::count_if(log, [](const std::string& line)
                                    { return line.find(kRoadPieceAdvice) != std::string::npos; }),
              1);
    const auto* flatten = World.GetComponent<Components::TerrainFlattenEffect>(road);
    EXPECT_EQ(flatten->TargetHeight, GetParam() == DeletedPiece::Flatten ? 0.0f : 3.0f);
    EXPECT_EQ(flatten->Blend, Components::TerrainModifierBlend::Average);
    EXPECT_EQ(Components::EffectPoolName(*flatten), SplineRecipes::kOwnedRunGroupName);
    EXPECT_FALSE(flatten->RespectClaims);
    EXPECT_EQ(*World.GetComponent<Components::SplineGroundProvisioned>(road), marker);
    EXPECT_EQ(World.GetComponent<Components::TerrainGrassEffect>(road), nullptr) << "the author's other delete stands";
}

TEST_P(DeletedPieceTests, StaysAwayAfterTheAuthorityIsSetToNone)
{
    const ECS::EntityHandle road = CreateRoadAndPath();
    Delete(road);
    World.GetComponentForWrite<Components::SplineExtrude>(road)->GroundAuthority = SplineGroundAuthority::None;
    Settle();
    EXPECT_FALSE(HasPiece(World, road));
    EXPECT_FALSE(Grades(road));
}

TEST_P(DeletedPieceTests, TheSavedSceneOpensWithTheGroundOfTheSession)
{
    const ECS::EntityHandle road = CreateRoadAndPath();
    const std::vector<float32> untouched = GroundOf(World);
    Delete(road);
    EXPECT_NE(GroundOf(World), untouched) << "the piece shapes no ground: the case is void";
    Settle();
    const std::vector<float32> session = GroundOf(World);
    EXPECT_EQ(session, untouched);

    ECS::World opened;
    const ECS::EntityHandle openedRoad = SaveAndOpen(opened);
    EXPECT_TRUE(HasPiece(opened, openedRoad));
    EXPECT_EQ(GroundOf(opened), session);
}

// The switch does what a delete did: the ground is the ground without the piece, and it stays so.
TEST_P(DeletedPieceTests, APieceThatIsSwitchedOffStaysOffInTheSavedScene)
{
    const ECS::EntityHandle road = CreateRoadAndPath();
    const std::vector<float32> untouched = GroundOf(World);
    SwitchOff(road);
    Settle();
    EXPECT_TRUE(IsThereAndOff(World, road));
    const std::vector<float32> session = GroundOf(World);
    EXPECT_NE(session, untouched);

    ECS::World opened;
    const ECS::EntityHandle openedRoad = SaveAndOpen(opened);
    EXPECT_TRUE(IsThereAndOff(opened, openedRoad));
    EXPECT_EQ(GroundOf(opened), session);

    Delete(road);
    EXPECT_EQ(GroundOf(World), session);
}

INSTANTIATE_TEST_SUITE_P(Pieces, DeletedPieceTests,
                         ::testing::Values(DeletedPiece::Flatten, DeletedPiece::GroundClaim),
                         [](const auto& info)
                         { return info.param == DeletedPiece::Flatten ? "Flatten" : "GroundClaim"; });

// Grades wants no claim. A road that defers to claims would stop its own grade at one.
TEST_F(GroundAuthorityAtRest, ADeletedClaimStaysAwayFromARoadThatMovesToGrades)
{
    const ECS::EntityHandle road = CreateRoad();
    ASSERT_NE(World.GetComponent<Components::TerrainGroundClaimEffect>(road), nullptr);

    World.RemoveComponentImmediate<Components::TerrainGroundClaimEffect>(road);
    World.GetComponentForWrite<Components::SplineExtrude>(road)->GroundAuthority = SplineGroundAuthority::Grades;
    Settle();
    EXPECT_TRUE(Grades(road));
    EXPECT_EQ(World.GetComponent<Components::TerrainGroundClaimEffect>(road), nullptr);
    EXPECT_FALSE(World.GetComponent<Components::SplineGroundProvisioned>(road)->Claim);
}

// A scene can hold the marker of a claim that was deleted before the road moved to Grades.
TEST_F(GroundAuthorityAtRest, ARunOnGradesGetsNoClaimFromTheMarkerOfItsScene)
{
    const ECS::EntityHandle run = CreateGradedRun();
    World.GetComponentForWrite<Components::SplineGroundProvisioned>(run)->Claim = true;
    Controller.Shutdown();
    Settle();
    EXPECT_TRUE(Grades(run));
    EXPECT_EQ(World.GetComponent<Components::TerrainGroundClaimEffect>(run), nullptr);
}

TEST_F(GroundAuthorityAtRest, AnAuditFindsAPieceThatIsGone)
{
    const ECS::EntityHandle run = CreateGradedRun();
    World.RemoveComponentImmediate<Components::TerrainFlattenEffect>(run);
    SplineRecipes::RecipeSignals signals;
    signals.BeginUpdate(World, Controller.RecipeCount());
    Controller.Audit(World, signals);
    EXPECT_EQ(signals.Counts().Missed, 1u);
    Controller.Update(World, nullptr);
    EXPECT_TRUE(Grades(run));
}
