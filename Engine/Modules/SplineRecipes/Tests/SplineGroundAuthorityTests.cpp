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
#include "SplineGroundAuthorityTestWorld.h"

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
#include "SplineECS/SplineService.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

#include <cstring>
#include <span>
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
    // A scene swap clears the world and restarts entity versions, so a run in the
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
