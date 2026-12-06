#include <gtest/gtest.h>

#include "../TerrainZoneTexelTestAccess.h"
#include "Terrain/TerrainBrush/TerrainZoneStrokeCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "EditorChangeNotifications.h"
#include "AssetCore/GUID.h"
#include "Components/Name.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "TerrainECS/ZoneChunkTable.h"
#include "TerrainECS/ZoneTexelWriter.h"

#include <cstddef>
#include <cstring>
#include <optional>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::Editor::TerrainZoneStrokeCommand;
using GameEngine::Editor::ZoneStrokeState;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::TerrainZonePayload;
using GameEngine::TerrainECS::ZonePayloadFormat;

TerrainZonePayload MakePayload(uint32 dim, float32 fill)
{
    TerrainZonePayload p;
    p.Allocate(ZonePayloadFormat::SculptOffsetR32F, dim, dim);
    TestZoneTexels::Fill<float32>(p, fill);
    return p;
}

// Build a live sculpt-zone entity + resident payload, and capture it as the
// stroke's "after" state (mirrors what CaptureZoneState does in the tool).
ZoneStrokeState MakeZone(World& world, TerrainService& svc, ECS::EntityHandle e,
                         const GUID& guid, float32 extent, float32 posX, const TerrainZonePayload& payload)
{
    Components::Transform xf{};
    xf.Position.X = posX;
    Components::WorldTransform wxf{};
    wxf.Position = xf.Position;
    wxf.Basis = xf.Basis;
    Components::Name nm{};
    std::strncpy(nm.value, "SculptZone", sizeof(nm.value) - 1);
    Components::TerrainSculptZone z{};
    z.ExtentX = extent;
    z.ExtentZ = extent;
    z.PayloadRef.Set(guid);

    world.AddComponentImmediate(e, xf);
    world.AddComponentImmediate(e, wxf);
    world.AddComponentImmediate(e, nm);
    world.AddComponentImmediate(e, z);
    svc.SetZonePayload(guid, payload);

    ZoneStrokeState s;
    s.IsPaint = false;
    s.Sculpt = z;
    s.Transform = xf;
    s.WorldTransform = wxf;
    s.Name = nm;
    s.Payload = payload;
    return s;
}

class TerrainZoneStrokeCommandTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        m_World.Clear();
        m_Token = m_Notifications.SubscribeWorldStructureChanged(
            [this](const EditorChangeNotifications::WorldStructureChangedEvent&) { ++m_StructureNotifications; });
    }
    void TearDown() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }

    World m_World;
    EditorChangeNotifications m_Notifications;
    EditorChangeNotifications::SubscriptionToken m_Token{};
    int m_StructureNotifications = 0;
};

// C1(1): an auto-created stroke's undo/redo must PRESERVE the entity handle
// (not free-list-reuse a new one), or stacked commands capturing it break.
TEST_F(TerrainZoneStrokeCommandTests, CreatedStrokePreservesHandleAcrossUndoRedo)
{
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    ECS::EntityHandle e = m_World.CreateEntity();
    ZoneStrokeState after = MakeZone(m_World, svc, e, guid, 16.0f, 0.0f, MakePayload(17, 3.0f));

    TerrainZoneStrokeCommand cmd(&m_World, &m_Notifications, &svc, e, guid, /*created*/ true,
                                 ZoneStrokeState{}, after);

    const ECS::EntityHandle original = e;
    ASSERT_TRUE(m_World.IsValid(e));

    cmd.Undo();
    EXPECT_FALSE(m_World.IsValid(e)) << "created-stroke undo must remove the zone entity";
    EXPECT_EQ(svc.GetZonePayload(guid), nullptr) << "undo must evict the payload";

    cmd.Redo();
    EXPECT_TRUE(m_World.IsValid(e)) << "redo must revive the SAME handle";
    EXPECT_EQ(e, original) << "the handle must be preserved across undo/redo";
    ASSERT_NE(m_World.GetComponent<Components::TerrainSculptZone>(e), nullptr);
    EXPECT_FLOAT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(e)->ExtentX, 16.0f);
    ASSERT_NE(svc.GetZonePayload(guid), nullptr);

    // Structural notification must fire on BOTH paths (event-driven hierarchy).
    EXPECT_EQ(m_StructureNotifications, 2);
}

// C1(1) sibling: a handle captured by a later command still resolves after the
// zone's create-command undo/redo cycle (would break with a re-minted handle).
TEST_F(TerrainZoneStrokeCommandTests, StackedHandleSurvivesCreateUndoRedo)
{
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    ECS::EntityHandle e = m_World.CreateEntity();
    ZoneStrokeState after = MakeZone(m_World, svc, e, guid, 16.0f, 0.0f, MakePayload(17, 3.0f));
    TerrainZoneStrokeCommand cmd(&m_World, &m_Notifications, &svc, e, guid, true, ZoneStrokeState{}, after);

    // Another subsystem captures the handle now.
    ECS::EntityHandle captured = e;

    cmd.Undo();
    cmd.Redo();

    EXPECT_TRUE(m_World.IsValid(captured));
    EXPECT_EQ(captured, e);
}

// C1(2) + M3: a stroke on an EXISTING zone that auto-grew must revert the
// component extent + transform + payload ATOMICALLY (not payload-only), and
// notify both ways.
TEST_F(TerrainZoneStrokeCommandTests, ExistingStrokeRevertsComponentTransformPayloadAtomically)
{
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    ECS::EntityHandle e = m_World.CreateEntity();

    // Pre-stroke: extent 16 at x=-10, small payload filled 1.0.
    ZoneStrokeState before = MakeZone(m_World, svc, e, guid, 16.0f, -10.0f, MakePayload(17, 1.0f));

    // Post-stroke (auto-grown): extent 32 at x=+5, larger payload filled 4.0.
    ZoneStrokeState after = MakeZone(m_World, svc, e, guid, 32.0f, 5.0f, MakePayload(33, 4.0f));
    const std::uint64_t afterVersion = svc.GetZonePayload(guid)->DataVersion;

    TerrainZoneStrokeCommand cmd(&m_World, &m_Notifications, &svc, e, guid, /*created*/ false,
                                 before, after);

    cmd.Undo();
    ASSERT_NE(m_World.GetComponent<Components::TerrainSculptZone>(e), nullptr);
    EXPECT_FLOAT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(e)->ExtentX, 16.0f);
    EXPECT_DOUBLE_EQ(m_World.GetComponent<Components::Transform>(e)->Position.X, -10.0);
    ASSERT_NE(svc.GetZonePayload(guid), nullptr);
    EXPECT_EQ(svc.GetZonePayload(guid)->Width(), 17u);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*svc.GetZonePayload(guid), 0), 1.0f);
    EXPECT_GT(svc.GetZonePayload(guid)->DataVersion, afterVersion) << "restore bumps version monotonically";

    cmd.Redo();
    EXPECT_FLOAT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(e)->ExtentX, 32.0f);
    EXPECT_DOUBLE_EQ(m_World.GetComponent<Components::Transform>(e)->Position.X, 5.0);
    EXPECT_EQ(svc.GetZonePayload(guid)->Width(), 33u);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*svc.GetZonePayload(guid), 0), 4.0f);

    EXPECT_EQ(m_StructureNotifications, 2);
}

// The step of a stroke on a zone keeps the chunks that the stroke wrote, not the whole zone, for the history's
// memory limit. The step of the stroke that made its zone keeps every chunk.
TEST_F(TerrainZoneStrokeCommandTests, AStrokesStepHoldsTheBytesOfTheChunksItWrote)
{
    auto& service = TerrainService::Get();
    const GUID guid = GUID::Generate();
    const ECS::EntityHandle entity = m_World.CreateEntity();
    constexpr uint32 kDim = 65u; // 5 chunks of 16 rows, the last one partial
    const ZoneStrokeState before = MakeZone(m_World, service, entity, guid, 16.0f, 0.0f, MakePayload(kDim, 1.0f));
    {
        std::optional<TerrainECS::ZoneTexelWriter> writer = service.EditZoneTexels(guid);
        ASSERT_TRUE(writer.has_value());
        writer->Offset(3u, 3u) += 1.0f;
    }
    ZoneStrokeState after = before;
    after.Payload = *service.GetZonePayload(guid);

    const std::size_t chunkBytes = static_cast<std::size_t>(TerrainECS::kZoneChunkRows) * kDim * sizeof(float32);
    const TerrainZoneStrokeCommand stroke(&m_World, &m_Notifications, &service, entity, guid, /*created*/ false, before,
                                          after);
    EXPECT_EQ(stroke.EstimateMemoryBytes(), chunkBytes) << "a one-texel stroke keeps more than the chunk it wrote";
    const TerrainZoneStrokeCommand made(&m_World, &m_Notifications, &service, entity, guid, /*created*/ true,
                                        ZoneStrokeState{}, after);
    EXPECT_EQ(made.EstimateMemoryBytes(), 5u * chunkBytes);
}

TEST_F(TerrainZoneStrokeCommandTests, UndoByteBudgetCapsRetainedTerrainZoneStrokes)
{
    constexpr uint32 kZoneDim = 65u;
    constexpr std::size_t kChunkBytes =
        static_cast<std::size_t>(TerrainECS::kZoneChunkRows) * kZoneDim * sizeof(float32);
    constexpr std::size_t kMaxRetainedStrokes = 3u;
    constexpr std::size_t kBudgetBytes = kMaxRetainedStrokes * kChunkBytes;

    auto& service = TerrainService::Get();
    const GUID guid = GUID::Generate();
    const ECS::EntityHandle entity = m_World.CreateEntity();

    GameEngine::Editor::UndoRedoService::Config config{};
    config.maxUndo = 1024u;
    config.maxUndoBytes = kBudgetBytes;
    GameEngine::Editor::UndoRedoService undo(config);

    ZoneStrokeState current = MakeZone(m_World, service, entity, guid, 32.0f, 0.0f, MakePayload(kZoneDim, 0.0f));
    std::vector<GameEngine::Editor::UndoRedoService::NodeId> strokeIds;
    for (int strokeIndex = 1; strokeIndex <= 10; ++strokeIndex)
    {
        {
            std::optional<TerrainECS::ZoneTexelWriter> writer = service.EditZoneTexels(guid);
            ASSERT_TRUE(writer.has_value());
            writer->Offset(3u, 3u) = static_cast<float32>(strokeIndex);
        }
        ZoneStrokeState next = current;
        next.Payload = *service.GetZonePayload(guid);
        undo.CommitAlreadyApplied(std::make_unique<TerrainZoneStrokeCommand>(
            &m_World, &m_Notifications, &service, entity, guid, /*created*/ false, current, next));
        strokeIds.push_back(undo.GetCurrentNodeId());
        current = std::move(next);
    }

    ASSERT_EQ(undo.GetUndoCount(), kMaxRetainedStrokes);
    EXPECT_EQ(undo.GetUndoEntryIdAt(0), strokeIds[7]);
    EXPECT_EQ(undo.GetUndoEntryIdAt(1), strokeIds[8]);
    EXPECT_EQ(undo.GetUndoEntryIdAt(2), strokeIds[9]);

    while (undo.CanUndo())
        undo.Undo();
    ASSERT_NE(service.GetZonePayload(guid), nullptr);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*service.GetZonePayload(guid), 3u + 3u * kZoneDim), 7.0f);
}
} // namespace
