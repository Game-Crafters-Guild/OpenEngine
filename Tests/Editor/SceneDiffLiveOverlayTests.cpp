// The live overlay of the scene diff: a field that another component drives shows no live value as a change, and a
// component whose name in the file changed is one component.

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Scene/DrivenFieldListerLedger.h"
#include "Scene/DrivenFields.h"
#include "ScopedGameModule.h"
#include "VersionControl/SceneDiff/SceneDiffLiveOverlay.h"

#include <gtest/gtest.h>

#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
// A driver component of a test: it drives Name.value of the entity that it names.
struct OverlayDriverProbe
{
    ECS::EntityHandle Target;
};

void ListOverlayDriverProbes(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    world.Query<ECS::Read<OverlayDriverProbe>>().Each(
        [&out](ECS::EntityHandle driver, const OverlayDriverProbe& probe)
        { out.push_back({probe.Target, ECS::GetComponentTypeId<Components::Name>(), "value", driver}); });
}

// The lister of OverlayDriverProbe, registered as a game module's for one test.
class OverlayDriverLister
{
  public:
    OverlayDriverLister()
    {
        ECS::SetActiveRegistrationModule(kModule, 1);
        Scene::RegisterDrivenFieldLister(ECS::GetComponentTypeId<OverlayDriverProbe>(), &ListOverlayDriverProbes);
        ECS::ClearActiveRegistrationModule();
    }
    ~OverlayDriverLister() { Scene::PurgeModuleDrivenFieldListers(kModule, 1); }
    OverlayDriverLister(const OverlayDriverLister&) = delete;
    OverlayDriverLister& operator=(const OverlayDriverLister&) = delete;

  private:
    static constexpr std::string_view kModule = "SceneDiffLiveOverlayTests";
};

// The diff of an entity whose saved file and baseline both hold Name.value = "Saved".
Editor::SceneObjectDiff SavedNameDiff()
{
    Editor::SceneObjectDiff object;
    object.StableKey = "entity:sun";
    object.Properties.push_back({"Name.value", "\"Saved\"", "\"Saved\"", Editor::SceneDiffState::Unchanged});
    object.State = Editor::SceneDiffState::Unchanged;
    return object;
}
} // namespace

// Design driven fields 3c: the live value of a driven field leaves the overlay, so the property keeps the state that
// the two files give it. The same live value with no driver is a change.
TEST(SceneDiffLiveOverlayTests, TheLiveValueOfAFieldThatADriverSetsIsNoChange)
{
    const OverlayDriverLister lister;
    ECS::World world;
    const ECS::EntityHandle sun = world.CreateEntity();
    Components::Name live{};
    std::string_view("Live").copy(live.value, sizeof(live.value) - 1);
    world.AddComponentImmediate(sun, live);
    const ECS::EntityHandle driver = world.CreateEntity();
    world.AddComponentImmediate(driver, OverlayDriverProbe{sun});

    const Editor::SceneObjectDiff driven = Editor::OverlaySceneDiffWithLiveValues(SavedNameDiff(), world, sun);
    EXPECT_EQ(driven.State, Editor::SceneDiffState::Unchanged);
    ASSERT_EQ(driven.Properties.size(), 1u);
    EXPECT_EQ(driven.Properties[0].CurrentValue, "\"Saved\"");

    world.DestroyEntityImmediate(driver);
    const Editor::SceneObjectDiff edited = Editor::OverlaySceneDiffWithLiveValues(SavedNameDiff(), world, sun);
    EXPECT_EQ(edited.State, Editor::SceneDiffState::Modified);
}

// A file has the place of an entity only where the order of its sections does not tell it. An entity that nobody edited
// has a place in the world and no line, and a revert of that would take the place away.
TEST(SceneDiffLiveOverlayTests, ThePlaceOfAnEntityAmongItsSiblingsIsNoChangeOfTheEntity)
{
    ECS::World world;
    const ECS::EntityHandle sun = world.CreateEntity();
    world.AddComponentImmediate(sun, Components::MakeName("Saved"));
    world.AddComponentImmediate(sun, Components::HierarchyOrder{10});

    const Editor::SceneObjectDiff unedited = Editor::OverlaySceneDiffWithLiveValues(SavedNameDiff(), world, sun);
    EXPECT_EQ(unedited.State, Editor::SceneDiffState::Unchanged);
    EXPECT_EQ(unedited.Properties.size(), 1u);

    Editor::SceneObjectDiff moved = SavedNameDiff();
    moved.State = Editor::SceneDiffState::Modified;
    moved.Properties.push_back({"HierarchyOrder.order", "", "0", Editor::SceneDiffState::Added});
    const Editor::SceneObjectDiff withLine = Editor::OverlaySceneDiffWithLiveValues(moved, world, sun);
    EXPECT_EQ(withLine.State, Editor::SceneDiffState::Unchanged);
    EXPECT_EQ(withLine.Properties.size(), 1u) << "a revert would remove the place";
}

// The committed file names the component in full: another component of the game had its short name then.
TEST(SceneDiffLiveOverlayTests, AComponentWithAnotherNameInTheBaselineIsTheSameComponent)
{
    using enum Editor::SceneDiffState;
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent health = game.AddComponent("OverlayCombat::OverlayHealth");
    ECS::World world;
    const ECS::EntityHandle orc = world.CreateEntity();
    ASSERT_TRUE(health.Set(world, orc, {80.0f}));

    Editor::SceneObjectDiff object;
    object.StableKey = "entity:orc";
    object.Properties = {{"OverlayCombat::OverlayHealth.Value", "80", "80", Unchanged}};
    const Editor::SceneObjectDiff unedited = Editor::OverlaySceneDiffWithLiveValues(object, world, orc);
    EXPECT_EQ(unedited.State, Unchanged);
    ASSERT_EQ(unedited.Properties.size(), 1u);
    EXPECT_EQ(unedited.Properties[0].Key, "OverlayHealth.Value");

    // A save since then wrote the short name.
    object.State = Modified;
    object.Properties = {{"OverlayCombat::OverlayHealth.Value", "80", "", Removed},
                         {"OverlayHealth.Value", "", "80", Added}};
    EXPECT_EQ(Editor::OverlaySceneDiffWithLiveValues(object, world, orc).State, Unchanged);

    ASSERT_TRUE(health.Set(world, orc, {75.0f}));
    const Editor::SceneObjectDiff edited = Editor::OverlaySceneDiffWithLiveValues(object, world, orc);
    EXPECT_EQ(edited.State, Modified);
    ASSERT_EQ(edited.Properties.size(), 1u);
    EXPECT_EQ(edited.Properties[0].OriginalValue, "80");
    EXPECT_EQ(edited.Properties[0].CurrentValue, "75");
}
