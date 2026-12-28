// Copy and paste of a Spline component through the clipboard text, as the Inspector does it. The spline service holds
// the points, and the component only names them.

#include "Inspectors/ComponentClipboard/ComponentClipboardText.h"

#include "Components/Spline/SplineComponent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Inspectors/SavedComponentSettings/ComponentSettings.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using Components::SplineComponent;
using Mathematics::Vector3;

class SplinePasteTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        if (!SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Initialize();
    }

    // An object with a spline through `points`.
    ECS::EntityHandle MakeSpline(const std::vector<Vector3>& points, float32 defaultRadius)
    {
        const SplineECS::SplineHandle spline = SplineECS::SplineService::Get().CreateSpline();
        for (const Vector3& point : points)
            SplineECS::SplineService::Get().GetSplineData(spline)->AddPoint(point);
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, SplineComponent{spline.Index(), spline.Generation(), defaultRadius});
        return entity;
    }

    SplineECS::SplineHandle HandleOf(ECS::EntityHandle entity) const
    {
        const SplineComponent& component = *m_World.GetComponent<SplineComponent>(entity);
        return {component.SplineDataIndex, component.SplineDataGeneration};
    }

    Spline::SplineData* DataOf(ECS::EntityHandle entity) const
    {
        return SplineECS::SplineService::Get().GetSplineData(HandleOf(entity));
    }

    // The X of each point of the spline of `entity`.
    std::vector<float32> PointsOf(ECS::EntityHandle entity) const
    {
        std::vector<float32> points;
        if (const Spline::SplineData* spline = DataOf(entity))
            for (const Spline::SplineControlPoint& point : spline->Points)
                points.push_back(point.Position.x);
        return points;
    }

    std::string Copy(ECS::EntityHandle entity) const
    {
        const std::optional<Editor::CopiedComponent> copied =
            Editor::CopyComponent(m_World, entity, ECS::GetComponentTypeId<SplineComponent>());
        return copied ? Editor::EncodeComponentClipboard({&*copied, 1}) : std::string{};
    }

    bool Paste(const std::string& text, ECS::EntityHandle entity)
    {
        const Editor::ComponentClipboardPaste paste = Editor::ResolveComponentPaste(text);
        return Editor::CommitComponentPaste(m_World, &m_Undo, nullptr, entity, "Paste Spline", paste.Components,
                                            nullptr, nullptr)
            .Pasted;
    }

    ECS::World m_World;
    Editor::UndoRedoService m_Undo;
};
} // namespace

TEST_F(SplinePasteTests, APasteOntoASplineCopiesThePointsIntoItsOwnSpline)
{
    const ECS::EntityHandle copied = MakeSpline({{1, 0, 0}, {2, 0, 0}, {3, 0, 0}}, 7.0f);
    DataOf(copied)->Type = Spline::SplineType::CubicBezier;
    DataOf(copied)->Closed = true;
    const ECS::EntityHandle target = MakeSpline({{10, 0, 0}, {20, 0, 0}}, 5.0f);
    const SplineECS::SplineHandle own = HandleOf(target);

    ASSERT_TRUE(Paste(Copy(copied), target));
    EXPECT_EQ(HandleOf(target), own) << "both objects have one spline";
    EXPECT_EQ(PointsOf(target), (std::vector<float32>{1, 2, 3}));
    EXPECT_EQ(DataOf(target)->Type, Spline::SplineType::CubicBezier);
    EXPECT_TRUE(DataOf(target)->Closed);
    EXPECT_EQ(m_World.GetComponent<SplineComponent>(target)->DefaultRadius, 7.0f);
    DataOf(target)->SetPointPosition(0u, Vector3(4, 0, 0));
    EXPECT_EQ(PointsOf(copied), (std::vector<float32>{1, 2, 3})) << "an edit of the pasted spline moves the copied one";
    DataOf(target)->SetPointPosition(0u, Vector3(1, 0, 0));

    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(HandleOf(target), own);
    EXPECT_EQ(PointsOf(target), (std::vector<float32>{10, 20}));
    EXPECT_EQ(DataOf(target)->Type, Spline::SplineType::CatmullRom);
    EXPECT_EQ(m_World.GetComponent<SplineComponent>(target)->DefaultRadius, 5.0f);
    m_Undo.Redo();
    EXPECT_EQ(PointsOf(target), (std::vector<float32>{1, 2, 3}));
    EXPECT_EQ(m_World.GetComponent<SplineComponent>(target)->DefaultRadius, 7.0f);
}

TEST_F(SplinePasteTests, APasteAsANewComponentMakesASplineOfItsOwn)
{
    const ECS::EntityHandle copied = MakeSpline({{1, 0, 0}, {2, 0, 0}}, 7.0f);
    const ECS::EntityHandle target = m_World.CreateEntity();

    ASSERT_TRUE(Paste(Copy(copied), target));
    ASSERT_TRUE(m_World.HasComponent(target, ECS::GetComponentTypeId<SplineComponent>()));
    EXPECT_NE(HandleOf(target), HandleOf(copied)) << "both objects have one spline";
    EXPECT_EQ(PointsOf(target), (std::vector<float32>{1, 2}));

    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_FALSE(m_World.HasComponent(target, ECS::GetComponentTypeId<SplineComponent>()));
    m_Undo.Redo();
    EXPECT_NE(HandleOf(target), HandleOf(copied));
    EXPECT_EQ(PointsOf(target), (std::vector<float32>{1, 2}));
}

TEST_F(SplinePasteTests, APasteBringsThePointsOfTheCopyAfterTheCopiedObjectChangedOrIsDeleted)
{
    const ECS::EntityHandle copied = MakeSpline({{1, 0, 0}, {2, 0, 0}}, 7.0f);
    const std::string text = Copy(copied);
    DataOf(copied)->SetPointPosition(1u, Vector3(5, 0, 0));

    const ECS::EntityHandle afterTheChange = MakeSpline({{10, 0, 0}, {20, 0, 0}, {30, 0, 0}}, 5.0f);
    ASSERT_TRUE(Paste(text, afterTheChange));
    EXPECT_EQ(PointsOf(afterTheChange), (std::vector<float32>{1, 2}));
    EXPECT_EQ(PointsOf(copied), (std::vector<float32>{1, 5}));

    ASSERT_TRUE(Paste(text, copied));
    EXPECT_EQ(PointsOf(copied), (std::vector<float32>{1, 2}));
    m_Undo.Undo();
    EXPECT_EQ(PointsOf(copied), (std::vector<float32>{1, 5}));

    m_World.DestroyEntityImmediate(copied);
    const ECS::EntityHandle afterTheDelete = m_World.CreateEntity();
    ASSERT_TRUE(Paste(text, afterTheDelete));
    EXPECT_EQ(PointsOf(afterTheDelete), (std::vector<float32>{1, 2}));
}

// The objects and the splines of the scene before are gone, as they are in another editor.
TEST_F(SplinePasteTests, APasteIntoAnotherSceneBringsThePoints)
{
    const ECS::EntityHandle copied = MakeSpline({{1, 0, 0}, {2, 0, 0}}, 7.0f);
    const std::string text = Copy(copied);
    SplineECS::SplineService::Get().DestroySpline(HandleOf(copied));
    m_World.Clear();

    const ECS::EntityHandle target = MakeSpline({{10, 0, 0}, {20, 0, 0}, {30, 0, 0}}, 5.0f);
    const ECS::EntityHandle other = MakeSpline({{40, 0, 0}, {50, 0, 0}}, 5.0f);
    ASSERT_TRUE(Paste(text, target));
    EXPECT_EQ(PointsOf(target), (std::vector<float32>{1, 2}));
    EXPECT_EQ(PointsOf(other), (std::vector<float32>{40, 50})) << "the paste changed another object of the open scene";
}

// The object was switched off when the component was added, so nothing gave it a spline.
TEST_F(SplinePasteTests, AComponentThatHasNoSplineYetIsPastedWithItsSettings)
{
    const ECS::EntityHandle copied = m_World.CreateEntity();
    m_World.AddComponentImmediate(copied, SplineComponent{.DefaultRadius = 7.0f});
    const ECS::EntityHandle target = m_World.CreateEntity();

    ASSERT_TRUE(Paste(Copy(copied), target));
    ASSERT_TRUE(m_World.HasComponent(target, ECS::GetComponentTypeId<SplineComponent>()));
    ASSERT_NE(DataOf(target), nullptr);
    EXPECT_TRUE(PointsOf(target).empty());
    EXPECT_EQ(m_World.GetComponent<SplineComponent>(target)->DefaultRadius, 7.0f);
}

// A text without the points would paste the settings alone, and the person would believe that the spline came along.
// A type that no spline has would be saved, and the next load refuses that line.
TEST_F(SplinePasteTests, ASplineWithMissingOrDamagedPointsIsRefusedAndTheNoticeSaysWhy)
{
    const ECS::EntityHandle spline = MakeSpline({{1, 0, 0}, {2, 0, 0}}, 7.0f);
    const std::optional<Editor::CopiedComponent> whole =
        Editor::CopyComponent(m_World, spline, ECS::GetComponentTypeId<SplineComponent>());
    ASSERT_TRUE(whole);
    Editor::CopiedComponent missing = *whole;
    missing.Spline.Config.clear();
    Editor::CopiedComponent part = *whole;
    part.Spline.Config.pop_back();
    Editor::CopiedComponent unknownType = *whole;
    unknownType.Spline.Config[8] = 9;
    for (const Editor::CopiedComponent& copied : {missing, part, unknownType})
    {
        const Editor::ComponentClipboardPaste paste =
            Editor::ResolveComponentPaste(Editor::EncodeComponentClipboard({&copied, 1}));
        EXPECT_TRUE(paste.Components.empty());
        EXPECT_NE(paste.Refusal.find("does not hold the points of the spline"), std::string::npos) << paste.Refusal;
    }
}

// The values of a reset are bytes, and these can name the spline of another object.
TEST_F(SplinePasteTests, AResetKeepsTheSplineAndItsPoints)
{
    const ECS::EntityHandle other = MakeSpline({{1, 0, 0}, {2, 0, 0}}, 7.0f);
    const ECS::EntityHandle spline = MakeSpline({{10, 0, 0}, {20, 0, 0}}, 5.0f);
    const SplineECS::SplineHandle own = HandleOf(spline);
    std::vector<std::uint8_t> values;
    ASSERT_TRUE(m_World.CaptureComponentBytes(other, ECS::GetComponentTypeId<SplineComponent>(), values));

    std::string error;
    ASSERT_TRUE(Editor::ResetComponentValues(m_World, spline, ECS::GetComponentTypeId<SplineComponent>(), values,
                                             nullptr, &m_Undo, nullptr, error))
        << error;
    EXPECT_EQ(HandleOf(spline), own);
    EXPECT_EQ(PointsOf(spline), (std::vector<float32>{10, 20}));
    EXPECT_EQ(m_World.GetComponent<SplineComponent>(spline)->DefaultRadius, 7.0f);
}
