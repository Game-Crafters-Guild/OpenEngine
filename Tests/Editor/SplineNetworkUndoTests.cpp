#include <gtest/gtest.h>

#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/Spline/SplineNetworkRecordCommand.h"
#include "UndoRedo/Spline/SplineUndoHelpers.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include "Components/Name.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Vector3.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/SplineRebuildGate.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using Components::SplineNetworkOverride;
using Components::SplineNetworkOverrides;
using Components::SplineNodeRule;
using Editor::SplineNetworkRecordCommand;
using Editor::UndoRedoService;
using Mathematics::Vector3;
using SplineECS::SplineNetwork;
using SplineECS::SplineNode;

namespace
{

constexpr float32 kHalfWidth = 3.0f;

// The undo steps of the junction records, against the network the editor runs: each step
// changes one record and finds it again by where its junction is.
class SplineNetworkUndoTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        m_OwnsNetwork = !SplineNetwork::IsInitialized();
        if (m_OwnsNetwork)
            SplineNetwork::Initialize();
        m_World = std::make_unique<ECS::World>();
    }

    void TearDown() override
    {
        m_World.reset();
        if (m_OwnsNetwork)
            SplineNetwork::Shutdown();
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    // A Linear Road member through `points`, in world meters.
    ECS::EntityHandle AddRoad(const char* name, const std::vector<Vector3>& points)
    {
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle handle = splines.CreateSpline(Spline::SplineType::Linear, false);
        Spline::SplineData* data = splines.GetSplineData(handle);
        for (const Vector3& point : points)
            data->AddPoint(point, kHalfWidth);
        splines.RebuildCache(handle);
        const ECS::EntityHandle entity = m_World->CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        Components::Name label{};
        std::strncpy(label.value, name, sizeof(label.value) - 1);
        m_World->AddComponentImmediate(entity, spline);
        m_World->AddComponentImmediate(entity, Components::WorldTransform{});
        m_World->AddComponentImmediate(entity, label);
        m_World->AddComponentImmediate(entity, Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Road});
        return entity;
    }

    // The position of `point` along X; no value when the entity has no points.
    std::optional<float32> PointX(ECS::EntityHandle entity, uint32 point) const
    {
        const Spline::SplineData* data = m_World->HasComponent<Components::SplineComponent>(entity)
                                             ? SplineECS::SplineService::Get().GetSplineData(SplineOf(entity))
                                             : nullptr;
        return data && point < data->Points.size() ? std::optional(data->Points[point].Position.x) : std::nullopt;
    }

    SplineECS::SplineHandle SplineOf(ECS::EntityHandle entity) const
    {
        const auto* spline = m_World->GetComponent<Components::SplineComponent>(entity);
        return {spline->SplineDataIndex, spline->SplineDataGeneration};
    }

    // A knot drag as the spline tool commits it: one undo step of the spline's points.
    void Drag(ECS::EntityHandle entity, uint32 point, const Vector3& position)
    {
        Editor::SplineUndo::CommitSplineDataOneShot(&SplineECS::SplineService::Get(), SplineOf(entity), m_World.get(), entity,
                                        nullptr, &m_Undo, "Move Spline Point",
                                        [&](Spline::SplineData* data) { data->SetPointPosition(point, position); });
    }

    // The whole road moves by `offset` in one undo step, so its length stays the same.
    void Shift(ECS::EntityHandle entity, const Vector3& offset)
    {
        Editor::SplineUndo::CommitSplineDataOneShot(
            &SplineECS::SplineService::Get(), SplineOf(entity), m_World.get(), entity, nullptr, &m_Undo, "Move Spline",
            [&](Spline::SplineData* data)
            {
                for (uint32 point = 0; point < data->Points.size(); ++point)
                    data->SetPointPosition(point, data->Points[point].Position + offset);
            });
    }

    // What the gate of each spline recipe compares to see an edit of its spline.
    SplineRecipes::SplineObservedInputs Observe(ECS::EntityHandle entity) const
    {
        const SplineECS::SplineHandle handle = SplineOf(entity);
        return SplineRecipes::ObserveSpline(SplineECS::SplineService::Get(), handle.Index(), handle.Generation(), {}, {});
    }

    // The step just taken moved the only crossing to `crossingX`, and a recipe on `road` that had
    // read `last` sees an edit.
    void ExpectMoveIsSeen(ECS::EntityHandle road, float32 crossingX, SplineRecipes::SplineObservedInputs& last)
    {
        Derive();
        EXPECT_NE(NodeAt(crossingX, 0.0f), nullptr) << "the network kept the crossing of the step before";
        const SplineRecipes::SplineObservedInputs now = Observe(road);
        EXPECT_FALSE(now == last) << "a recipe on the road takes the step for no change";
        last = now;
    }

    void Derive() { SplineNetwork::Get().Update(*m_World); }

    const SplineNode* NodeAt(float32 x, float32 z) const
    {
        for (const SplineNode& node : SplineNetwork::Get().GetNodes(*m_World))
            if (std::hypot(node.Position.X - x, node.Position.Z - z) <= 1.0f)
                return &node;
        return nullptr;
    }

    uint32 RecordCount(ECS::EntityHandle holder) const
    {
        const auto* overrides = m_World->GetComponent<SplineNetworkOverrides>(holder);
        uint32 count = 0;
        if (overrides)
            for (const SplineNetworkOverride& record : overrides->Records)
                count += record.Rule != SplineNodeRule::None ? 1u : 0u;
        return count;
    }

    void Execute(std::unique_ptr<SplineNetworkRecordCommand> command, const char* expectedName)
    {
        ASSERT_NE(command, nullptr);
        m_Undo.Execute(std::move(command));
        EXPECT_STREQ(NewestUndoStep(m_Undo).GetName(), expectedName);
        Derive();
    }

    std::unique_ptr<ECS::World> m_World;
    UndoRedoService m_Undo;

  private:
    bool m_OwnsSplines = false;
    bool m_OwnsNetwork = false;
};

// Two undos in a row, then two redos: the crossing follows each one, and a recipe on the road sees
// each one as an edit. The road keeps its length, so only the version tells the steps apart.
TEST_F(SplineNetworkUndoTest, EachUndoAndRedoOfTwoMovesIsSeenAsAnEdit)
{
    AddRoad("High Street", {{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const ECS::EntityHandle ford = AddRoad("Ford Road", {{10.0f, 0.0f, -50.0f}, {10.0f, 0.0f, 50.0f}});
    Derive();
    Shift(ford, {10.0f, 0.0f, 0.0f});
    Derive();
    Shift(ford, {10.0f, 0.0f, 0.0f});
    Derive();
    ASSERT_NE(NodeAt(30.0f, 0.0f), nullptr);

    SplineRecipes::SplineObservedInputs last = Observe(ford);
    for (const float32 crossingX : {20.0f, 10.0f})
    {
        SCOPED_TRACE(crossingX);
        m_Undo.Undo();
        ExpectMoveIsSeen(ford, crossingX, last);
    }
    for (const float32 crossingX : {20.0f, 30.0f})
    {
        SCOPED_TRACE(crossingX);
        m_Undo.Redo();
        ExpectMoveIsSeen(ford, crossingX, last);
    }
}

// The rule rides on its meeting through a drag that ends it, a clear of the held record, and
// the undo and redo of both.
TEST_F(SplineNetworkUndoTest, AnOverriddenCrossingDraggedApartKeepsItsRuleThroughUndoAndRedo)
{
    const ECS::EntityHandle high = AddRoad("High Street", {{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const ECS::EntityHandle ford = AddRoad("Ford Road", {{10.0f, 0.0f, -50.0f}, {10.0f, 0.0f, 50.0f}});
    Derive();
    ASSERT_NE(NodeAt(10.0f, 0.0f), nullptr);
    Execute(SplineNetworkRecordCommand::JoinAtGrade(*m_World, *NodeAt(10.0f, 0.0f), high), "Join High Street at Grade");
    ASSERT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->RuleHolder, high);

    Drag(ford, 0, {10.0f, 0.0f, 20.0f});
    Derive();
    EXPECT_EQ(NodeAt(10.0f, 0.0f), nullptr);
    ASSERT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World).size(), 1u);
    EXPECT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World)[0].Holder, high);

    m_Undo.Undo();
    Derive();
    ASSERT_NE(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_TRUE(SplineNetwork::Get().GetHeldRecords(*m_World).empty());

    m_Undo.Redo();
    Derive();
    ASSERT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World).size(), 1u);
    const uint32 heldSlot = SplineNetwork::Get().GetHeldRecords(*m_World)[0].Slot;
    Execute(SplineNetworkRecordCommand::Clear(*m_World, high, heldSlot), "Clear Junction Override");
    EXPECT_TRUE(SplineNetwork::Get().GetHeldRecords(*m_World).empty());
    EXPECT_EQ(RecordCount(high), 0u);

    m_Undo.Undo();
    Derive();
    EXPECT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World).size(), 1u);
    m_Undo.Undo();
    Derive();
    ASSERT_NE(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->RuleHolder, high);
    EXPECT_EQ(RecordCount(high), 1u);
}

// Two meetings of one pair, each with a rule: after an upstream drag of 20 m re-keyed both
// records, undoing the second Join at Grade removes that record alone.
TEST_F(SplineNetworkUndoTest, UndoingAJoinAtGradeAfterAnUpstreamDragRemovesThatRecordAlone)
{
    const ECS::EntityHandle high = AddRoad("High Street", {{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const ECS::EntityHandle loop = AddRoad("Mill Loop", {{-10.0f, 0.0f, -30.0f}, {-10.0f, 0.0f, 30.0f},
                                                         {20.0f, 0.0f, 30.0f}, {20.0f, 0.0f, -30.0f}});
    Derive();
    ASSERT_NE(NodeAt(-10.0f, 0.0f), nullptr);
    ASSERT_NE(NodeAt(20.0f, 0.0f), nullptr);
    Execute(SplineNetworkRecordCommand::JoinAtGrade(*m_World, *NodeAt(-10.0f, 0.0f), high), "Join High Street at Grade");

    Drag(high, 0, {-70.0f, 0.0f, 0.0f});
    Derive();
    ASSERT_EQ(NodeAt(-10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    const SplineNetworkOverride first = m_World->GetComponent<SplineNetworkOverrides>(high)->Records[0];
    EXPECT_NEAR(first.ArcLengthMetres, 60.0f, 0.05f);

    Execute(SplineNetworkRecordCommand::JoinAtGrade(*m_World, *NodeAt(20.0f, 0.0f), loop), "Join Mill Loop at Grade");
    ASSERT_EQ(NodeAt(20.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(20.0f, 0.0f)->RuleHolder, loop);

    m_Undo.Undo();
    Derive();
    EXPECT_EQ(NodeAt(20.0f, 0.0f)->Rule, SplineNodeRule::None);
    EXPECT_EQ(RecordCount(loop), 0u);
    ASSERT_EQ(NodeAt(-10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(-10.0f, 0.0f)->RuleHolder, high);
    EXPECT_EQ(m_World->GetComponent<SplineNetworkOverrides>(high)->Records[0], first);

    m_Undo.Redo();
    Derive();
    EXPECT_EQ(NodeAt(20.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(-10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_TRUE(SplineNetwork::Get().GetHeldRecords(*m_World).empty());
}

// Attach makes the T junction an end left short does not; Detach removes it; both undo.
TEST_F(SplineNetworkUndoTest, AttachAndDetachAreUndoSteps)
{
    const ECS::EntityHandle high = AddRoad("High Street", {{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const ECS::EntityHandle church = AddRoad("Church Walk", {{10.0f, 0.0f, 40.0f}, {10.0f, 0.0f, 8.0f}});
    Derive();
    EXPECT_TRUE(SplineNetwork::Get().GetNodes(*m_World).empty());

    Execute(SplineNetworkRecordCommand::Attach(*m_World, church, 32.0f, high, 60.0f, {10.0f, 0.0f, 0.0f}),
            "Attach Church Walk to High Street");
    ASSERT_NE(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Kind, SplineECS::SplineNodeKind::Attachment);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::Attach);

    Execute(SplineNetworkRecordCommand::Detach(*m_World, *NodeAt(10.0f, 0.0f)), "Detach Church Walk");
    EXPECT_EQ(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(RecordCount(church), 0u);

    m_Undo.Undo();
    Derive();
    ASSERT_NE(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::Attach);
    m_Undo.Undo();
    Derive();
    EXPECT_EQ(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(RecordCount(church), 0u);
    m_Undo.Redo();
    Derive();
    ASSERT_NE(NodeAt(10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->RuleHolder, church);
}

// The undo of a delete brings the entity back with its points, and the undo of the drag before the delete finds them.
TEST_F(SplineNetworkUndoTest, UndoOfADeleteAndThenOfADragMovesThePointBack)
{
    // As EditorApplication and EngineCore do.
    SplineECS::SplineService::RegisterWorldHooks(*m_World);
    SplineECS::SplineService::Get().KeepReleasedSplinesOf(m_World->GetWorldId());
    const ECS::EntityHandle road = AddRoad("High Street", {{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    Drag(road, 1, {60.0f, 0.0f, 0.0f});
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete Entity", m_World.get(), nullptr,
                                                                   std::vector<ECS::EntityHandle>{road}));
    ASSERT_FALSE(m_World->IsValid(road));

    m_Undo.Undo();
    EXPECT_EQ(PointX(road, 1), 60.0f) << "undo of the delete";
    m_Undo.Undo();
    EXPECT_EQ(PointX(road, 1), 50.0f) << "undo of the drag";
    m_Undo.Redo();
    EXPECT_EQ(PointX(road, 1), 60.0f) << "redo of the drag";
    m_Undo.Redo();
    EXPECT_FALSE(m_World->IsValid(road));
    m_Undo.Undo();
    EXPECT_EQ(PointX(road, 1), 60.0f) << "undo of the second delete";
}

// A record with two meetings of its pair in reach is held until Keep lands it on one; undo
// holds it again between the two, and redo lands it on the same one.
TEST_F(SplineNetworkUndoTest, KeepLandsAHeldRecordAndUndoHoldsItAgain)
{
    const ECS::EntityHandle high = AddRoad("High Street", {{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const ECS::EntityHandle loop = AddRoad("Mill Loop", {{10.0f, 0.0f, -50.0f}, {10.0f, 0.0f, 50.0f}});
    Derive();
    Execute(SplineNetworkRecordCommand::JoinAtGrade(*m_World, *NodeAt(10.0f, 0.0f), high), "Join High Street at Grade");
    Spline::SplineData* data = SplineECS::SplineService::Get().GetSplineData(SplineOf(loop));
    data->AddPoint({4.0f, 0.0f, 50.0f}, kHalfWidth);
    data->AddPoint({4.0f, 0.0f, -50.0f}, kHalfWidth);
    SplineECS::SplineService::Get().RebuildCache(SplineOf(loop));
    Derive();
    ASSERT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World).size(), 1u);
    ASSERT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World)[0].CandidateNodes.size(), 2u);
    const uint32 slot = SplineNetwork::Get().GetHeldRecords(*m_World)[0].Slot;

    Execute(SplineNetworkRecordCommand::Keep(*m_World, high, slot, NodeAt(4.0f, 0.0f)->Id), "Keep Junction Rule");
    EXPECT_TRUE(SplineNetwork::Get().GetHeldRecords(*m_World).empty());
    EXPECT_EQ(NodeAt(4.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::None);

    m_Undo.Undo();
    Derive();
    ASSERT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World).size(), 1u);
    EXPECT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World)[0].CandidateNodes.size(), 2u);
    EXPECT_EQ(NodeAt(4.0f, 0.0f)->Rule, SplineNodeRule::None);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::None);

    m_Undo.Redo();
    Derive();
    EXPECT_TRUE(SplineNetwork::Get().GetHeldRecords(*m_World).empty());
    EXPECT_EQ(NodeAt(4.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(10.0f, 0.0f)->Rule, SplineNodeRule::None);
    EXPECT_EQ(RecordCount(high), 1u);
}

} // namespace
