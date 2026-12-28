// A Scene View viewport bound to a second world edits that world: the measure tool's entity and a drop's
// undo step land in the bound world and the bound undo service, and the primary world stays unchanged.
// A drop's undo step puts back the selection from before the drop, and its redo the selection after it.

#include <gtest/gtest.h>

#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include "Components/HierarchyQueries.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Mathematics/Quaternion.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace
{
using namespace GameEngine;

constexpr std::uint32_t kMeasureColor = 0xFFFFC838u;

std::size_t CountMeasures(ECS::World& world)
{
    std::size_t count = 0;
    world.Query<ECS::Read<Components::MeasureComponent>>().Each(
        [&count](ECS::EntityHandle, const Components::MeasureComponent&) { ++count; });
    return count;
}

TEST(SceneViewportEditsTests, MeasureLandsInTheBoundWorldAndTheBoundUndo)
{
    ECS::World& primary = *EngineCore::GetInstance().EnsurePrimaryWorld();
    const std::size_t primaryMeasures = CountMeasures(primary);

    ECS::World second;
    Editor::UndoRedoService secondUndo;
    int dirtyCount = 0;
    const SceneViewportBinding binding{nullptr, &secondUndo, nullptr, [&dirtyCount]() { ++dirtyCount; }};
    SceneViewportEdits edits(second, binding);

    const ECS::EntityHandle root =
        edits.CreateMeasure(Mathematics::WorldPosition{}, Mathematics::WorldPosition{2.0, 0.0, 0.0}, false, kMeasureColor);

    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(second.IsValid(root));
    const auto* measure = second.GetComponent<Components::MeasureComponent>(root);
    ASSERT_NE(measure, nullptr);
    EXPECT_TRUE(second.IsValid(measure->StartEntity));
    EXPECT_TRUE(second.IsValid(measure->EndEntity));
    EXPECT_EQ(measure->End.X, 2.0);
    EXPECT_EQ(CountMeasures(second), 1u);
    EXPECT_EQ(CountMeasures(primary), primaryMeasures);
    EXPECT_EQ(secondUndo.GetUndoCount(), 1u);
    EXPECT_STREQ(NewestUndoStep(secondUndo).GetName(), "Create Measure");
    EXPECT_EQ(dirtyCount, 1);

    secondUndo.Undo();
    EXPECT_FALSE(second.IsValid(root));
    EXPECT_EQ(CountMeasures(primary), primaryMeasures);
}

// A measure made 300 km from the origin has its saved Start and End at the exact points, and its end entities
// compose to them bit for bit.
TEST(SceneViewportEditsTests, AFarMeasureHasItsEndsAtTheExactPoints)
{
    ECS::World second;
    const SceneViewportBinding binding{nullptr, nullptr, nullptr, {}};
    SceneViewportEdits edits(second, binding);
    const Mathematics::WorldPosition start{300000.012, 2.004, 300000.017};
    const Mathematics::WorldPosition end{300003.511, 2.004, 299998.006};

    const ECS::EntityHandle root = edits.CreateMeasure(start, end, false, kMeasureColor);

    ASSERT_TRUE(root.IsValid());
    const auto* measure = second.GetComponent<Components::MeasureComponent>(root);
    ASSERT_NE(measure, nullptr);
    constexpr double kMillimeter = 1.0e-3;
    EXPECT_NEAR(measure->Start.X, start.X, kMillimeter);
    EXPECT_NEAR(measure->End.Z, end.Z, kMillimeter);
    EXPECT_EQ(Components::ComputeWorldPose(second, measure->StartEntity).GetPosition(), measure->Start);
    EXPECT_EQ(Components::ComputeWorldPose(second, measure->EndEntity).GetPosition(), measure->End);
}

// An end moved under a measure root 300 km out that is turned and scaled lands on the exact point.
TEST(SceneViewportEditsTests, AnEndMovedUnderATurnedAndScaledRootLandsOnThePoint)
{
    ECS::World second;
    const SceneViewportBinding binding{nullptr, nullptr, nullptr, {}};
    SceneViewportEdits edits(second, binding);
    const ECS::EntityHandle root = edits.CreateMeasure(Mathematics::WorldPosition{300000.012, 2.004, 300000.017},
                                                       Mathematics::WorldPosition{300003.511, 2.004, 299998.006}, false,
                                                       kMeasureColor);
    ASSERT_TRUE(root.IsValid());
    const Components::Transform rootPose = *second.GetComponent<Components::Transform>(root);
    second.AddComponentImmediate(
        root, Components::Transform::FromTRS(rootPose.Position,
                                             Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f),
                                                                                    0.6f),
                                             Mathematics::Vector3(2.0f, 2.0f, 2.0f)));
    const Mathematics::WorldPosition target{300001.507, 3.25, 300002.013};

    SceneViewportEdits::MoveMeasureEnd(second, root, 1u, target);

    const auto* measure = second.GetComponent<Components::MeasureComponent>(root);
    ASSERT_NE(measure, nullptr);
    EXPECT_EQ(measure->Start, target);
    constexpr double kMillimeter = 1.0e-3;
    const Mathematics::WorldPosition moved = Components::ComputeWorldPose(second, measure->StartEntity).GetPosition();
    EXPECT_NEAR(moved.X, target.X, kMillimeter);
    EXPECT_NEAR(moved.Y, target.Y, kMillimeter);
    EXPECT_NEAR(moved.Z, target.Z, kMillimeter);
}

TEST(SceneViewportEditsTests, ZeroLengthMeasureCreatesNothing)
{
    ECS::World second;
    Editor::UndoRedoService secondUndo;
    const SceneViewportBinding binding{nullptr, &secondUndo, nullptr, {}};
    SceneViewportEdits edits(second, binding);

    const Mathematics::WorldPosition point{1.0, 2.0, 3.0};
    EXPECT_FALSE(edits.CreateMeasure(point, point, false, kMeasureColor).IsValid());
    EXPECT_EQ(CountMeasures(second), 0u);
    EXPECT_EQ(secondUndo.GetUndoCount(), 0u);
}

TEST(SceneViewportEditsTests, DropRecordsItsUndoStepInTheBoundUndo)
{
    ECS::World second;
    Editor::UndoRedoService secondUndo;
    const SceneViewportBinding binding{nullptr, &secondUndo, nullptr, {}};
    SceneViewportEdits edits(second, binding);

    const ECS::EntityHandle dropped = second.CreateEntity();
    Components::Name name{};
    std::strncpy(name.value, "Duck", sizeof(name.value) - 1);
    second.AddComponentImmediate(dropped, name);

    edits.RecordDrop({dropped}, {}, {}, {});

    EXPECT_EQ(secondUndo.GetUndoCount(), 1u);
    secondUndo.Undo();
    EXPECT_FALSE(second.IsValid(dropped));
}

TEST(SceneViewportEditsTests, UndoOfADropRestoresTheSelectionBeforeItAndRedoTheSelectionAfterIt)
{
    ECS::World second;
    Editor::UndoRedoService secondUndo;
    const SceneViewportBinding binding{nullptr, &secondUndo, nullptr, {}};
    SceneViewportEdits edits(second, binding);
    const ECS::EntityHandle dropped = second.CreateEntity();
    const SceneViewportEdits::DropSelection before{{7u, 9u}, 9u};
    const SceneViewportEdits::DropSelection after{{42u}, 42u};
    SceneViewportEdits::DropSelection applied;

    edits.RecordDrop({dropped}, before, after,
                     [&applied](const std::vector<UI::Interaction::ItemId>& items, UI::Interaction::ItemId anchor)
                     { applied = {items, anchor}; });

    secondUndo.Undo();
    EXPECT_EQ(applied.Items, before.Items);
    EXPECT_EQ(applied.Anchor, before.Anchor);
    secondUndo.Redo();
    EXPECT_EQ(applied.Items, after.Items);
    EXPECT_EQ(applied.Anchor, after.Anchor);
}

} // namespace
