// The Terrain Brush's hand zones: which zone takes each dab, the bound and the next zone, the selected zone, a pinned
// zone and a stroke out of its reach, turned zones and terrains under the stroke, a zone at its bound saved and loaded,
// the undo of a stroke that made a zone, a stroke on the zone of a prefab instance, a stroke on a zone whose data file
// does not read, and strokes on the terrain of a subscene, which no save of the open scene writes.

#include "../TerrainZoneTexelTestAccess.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedUnreadableFile.h"
#include "SharedEditorEngineTest.h"
#include "Editor/Entities/EntityDuplicate.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Registries/EditorSceneCommands.h"
#include "SceneView/SceneViewController.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainBrush/TerrainHandZoneStroke.h"
#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "Terrain/TerrainBrush/TerrainZoneStrokeCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "EditorChangeNotifications.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Core/Engine.h"
#include "Scene/PrefabAuthoring.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/YawRotation.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZoneAuthoring.h"
#include "TerrainECS/TerrainZonePayload.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::TerrainZoneStrokeCommand;
using GameEngine::Editor::UndoRedoService;
using GameEngine::Editor::ZoneStrokeState;
using GameEngine::Editor::SceneTools::HandZoneDab;
using GameEngine::Editor::SceneTools::HandZoneKind;
using GameEngine::Editor::SceneTools::HandZoneRect;
using GameEngine::Editor::SceneTools::TerrainBrushMode;
using GameEngine::Editor::SceneTools::TerrainBrushPointerHold;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainBrushTool;
using GameEngine::Editor::SceneTools::TerrainHandZones;
using GameEngine::Editor::SceneTools::TerrainHandZoneStroke;
using GameEngine::Editor::SceneTools::TerrainStrokePhase;
using GameEngine::Editor::SceneTools::TerrainStrokeSurface;
using GameEngine::Editor::SceneTools::TerrainStrokeTarget;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::ZoneFootprint;

constexpr ZoneFootprint kFootprint{10.0f, -4.0f, 12.0f, 12.0f};
constexpr uint32_t kDirt = 2;
constexpr uint32_t kGrass = 0;
// A brush held for this long at each dab of a test stroke: a quarter of the strength in meters.
constexpr float kDabSeconds = 0.25f;
// Far past the reach of a zone that a stroke at the origin made: the zone cannot grow this far inside its bound.
constexpr float kOutOfReachX = 200.0f;
// The names of the two terrains of each test, which the notices name.
constexpr const char* kTerrainName = "Terrain 1";
constexpr const char* kOtherTerrainName = "Terrain 2";

// A duplicate and a prefab need the engine.
class TerrainHandZonesTests : public GameEngine::EditorTesting::SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        m_World.Clear();
        m_Terrain = MakeTerrain(kTerrainName);
        m_OtherTerrain = MakeTerrain(kOtherTerrainName);
        m_Settings = TerrainBrushSettings{};
    }

    void TearDown() override
    {
        m_Settings = TerrainBrushSettings{};
        TerrainService::Shutdown();
    }

    ECS::EntityHandle MakeTerrain(std::string_view name)
    {
        const ECS::EntityHandle terrain = m_World.CreateEntity();
        m_World.AddComponentImmediate(terrain, Components::MakeName(name));
        m_World.AddComponentImmediate(terrain, Components::Terrain{});
        m_World.AddComponentImmediate(terrain, Components::Transform{});
        m_World.AddComponentImmediate(terrain, Components::WorldTransform{});
        return terrain;
    }

    // One stroke of the brush on `terrain` through the points `path` (world meters, on the plane y = 0).
    void Stroke(ECS::EntityHandle terrain, const std::vector<Mathematics::Vector3>& path,
                const std::vector<ECS::EntityHandle>& selection = {})
    {
        TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
        ASSERT_TRUE(stroke.Begin(terrain, selection, Mathematics::WorldPosition::FromVector3(path.front()), m_Settings,
                                 kDabSeconds));
        for (std::size_t i = 1; i < path.size(); ++i)
            stroke.Dab(terrain, Mathematics::WorldPosition::FromVector3(path[i]), m_Settings, kDabSeconds);
        stroke.End(m_Settings);
    }

    void StrokeAt(ECS::EntityHandle terrain, float x, float z, const std::vector<ECS::EntityHandle>& selection = {})
    {
        Stroke(terrain, {Mathematics::Vector3(x, 0.0f, z), Mathematics::Vector3(x + 1.0f, 0.0f, z)}, selection);
    }

    ECS::EntityHandleRun Run() const { return m_World.GetEntityHandleRun(); }

    std::vector<ECS::EntityHandle> Zones(ECS::EntityHandle terrain, HandZoneKind kind)
    {
        std::vector<ECS::EntityHandle> zones = TerrainHandZones(m_World).ZonesOf(terrain, kind);
        std::sort(zones.begin(), zones.end());
        return zones;
    }

    std::string NameOf(ECS::EntityHandle entity)
    {
        const auto* name = m_World.GetComponent<Components::Name>(entity);
        return name ? std::string(name->View()) : std::string();
    }

    // The Scene View notice of a stroke outside the area of the pinned zone `name`, on the zone's terrain.
    static std::string OutsideAreaNotice(const std::string& name)
    {
        return "The brush is outside the area of " + name + ". To paint here, switch to Auto.";
    }

    // The Scene View notice of a stroke on another terrain than the terrain of the pinned zone `name`.
    static std::string OtherTerrainNotice(const std::string& name)
    {
        return name + " belongs to " + kTerrainName + ". To paint here, switch to Auto.";
    }

    template <typename Zone>
    const TerrainECS::TerrainZonePayload& PayloadOf(ECS::EntityHandle zone)
    {
        const TerrainECS::TerrainZonePayload* payload =
            TerrainService::Get().GetZonePayload(m_World.GetComponent<Zone>(zone)->PayloadRef.ToGuid());
        EXPECT_NE(payload, nullptr);
        return *payload;
    }

    // The height offsets of the Hand Sculpt `zone`, row by row.
    std::vector<float> SculptHeights(ECS::EntityHandle zone)
    {
        return TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(zone));
    }

    // The value the zone's payload holds at the world point (x, z): its height offset, or its paint weight.
    template <typename Zone>
    float PayloadAt(ECS::EntityHandle zone, float x, float z)
    {
        const Zone& component = *m_World.GetComponent<Zone>(zone);
        const auto& placement = *m_World.GetComponent<Components::WorldTransform>(zone);
        const Vector3 center = placement.GetPosition() - Mathematics::WorldPosition{};
        const ZoneFootprint footprint{center.x, center.z, component.ExtentX, component.ExtentZ};
        const TerrainECS::TerrainZonePayload& payload = PayloadOf<Zone>(zone);
        float tx = 0.0f;
        float tz = 0.0f;
        TerrainECS::WorldToPayloadTexel(footprint, payload.Width(), payload.Height(), x, z, tx, tz);
        const auto index = static_cast<std::size_t>(std::lround(tz)) * payload.Width() + std::lround(tx);
        return payload.IsSculpt() ? TestZoneTexels::Offset(payload, index)
                                  : static_cast<float>(TestZoneTexels::Mask(payload, index));
    }

    // What the transform hierarchy makes of `zone` on the next frame, the terrain's pose times the zone's local
    // transform, is the zone's world transform now: along the world axes, unscaled.
    void ExpectWorldAlignedUnder(ECS::EntityHandle zone, const Components::WorldTransform& terrainWorld)
    {
        const auto& zoneWorld = *m_World.GetComponent<Components::WorldTransform>(zone);
        Components::WorldTransform composed{};
        Components::ComposeWorldPose(terrainWorld, *m_World.GetComponent<Components::Transform>(zone), composed);
        EXPECT_NEAR(composed.Position.X, zoneWorld.Position.X, 1e-3);
        EXPECT_NEAR(composed.Position.Z, zoneWorld.Position.Z, 1e-3);
        const float* basis = composed.Basis.Data();
        for (int column = 0; column < 3; ++column)
            for (int row = 0; row < 3; ++row)
                EXPECT_NEAR(basis[column * 3 + row], column == row ? 1.0f : 0.0f, 1e-4f)
                    << "the zone turned or scaled with its terrain (column " << column << ", row " << row << ")";
    }

    ECS::World m_World;
    UndoRedoService m_Undo;
    EditorChangeNotifications m_Notifications;
    // The brush tool's settings: the notice's Switch to Auto ends their pin. Reset before and after each test.
    TerrainBrushSettings& m_Settings = TerrainBrushTool::GetSettings();
    ECS::EntityHandle m_Terrain;
    ECS::EntityHandle m_OtherTerrain;
};

TEST_F(TerrainHandZonesTests, FourStrokesInOnePlaceBuildTheTerrainsOneHandSculpt)
{
    for (int stroke = 0; stroke < 4; ++stroke)
        StrokeAt(m_Terrain, 2.0f * static_cast<float>(stroke), 0.0f);

    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 1u);
    EXPECT_EQ(NameOf(zones[0]), TerrainHandZones::kSculptName);
    EXPECT_EQ(m_World.GetComponent<Components::Parent>(zones[0])->Entity, m_Terrain);
}

TEST_F(TerrainHandZonesTests, AStroke300KmOutMakesTheZoneOfTheSameStrokeNearTheOriginMovedByTheExactDistance)
{
    // 293 sectors of 1,024 m: the far stroke has the same offsets from its sector as the near stroke from the origin.
    constexpr double kShift = 300032.0;
    const Mathematics::WorldPosition nearStart{6.012, 0.0, -2.007};
    const Mathematics::WorldPosition farStart{nearStart.X + kShift, 0.0, nearStart.Z + kShift};
    const Mathematics::Vector3 step(1.0f, 0.0f, 0.0f);
    for (const auto& [terrain, start] : {std::pair{m_Terrain, nearStart}, std::pair{m_OtherTerrain, farStart}})
    {
        TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
        ASSERT_TRUE(stroke.Begin(terrain, {}, start, m_Settings, kDabSeconds));
        stroke.Dab(terrain, start + step, m_Settings, kDabSeconds);
        stroke.End(m_Settings);
    }

    const std::vector<ECS::EntityHandle> nearZones = Zones(m_Terrain, HandZoneKind::Sculpt);
    const std::vector<ECS::EntityHandle> farZones = Zones(m_OtherTerrain, HandZoneKind::Sculpt);
    ASSERT_EQ(nearZones.size(), 1u);
    ASSERT_EQ(farZones.size(), 1u);
    const Mathematics::WorldPosition nearCenter = m_World.GetComponent<Components::Transform>(nearZones[0])->GetPosition();
    const Mathematics::WorldPosition farCenter = m_World.GetComponent<Components::Transform>(farZones[0])->GetPosition();
    EXPECT_EQ(farCenter.X, nearCenter.X + kShift) << "the far zone is not centered where the far stroke was";
    EXPECT_EQ(farCenter.Z, nearCenter.Z + kShift) << "the far zone is not centered where the far stroke was";
    EXPECT_EQ(SculptHeights(farZones[0]), SculptHeights(nearZones[0]))
        << "the far stroke did not write the heights of the same stroke near the origin";
}

TEST_F(TerrainHandZonesTests, ChoosingAnotherMaterialAndPaintingAgainPaintsThatMaterialInItsOwnHandPaint)
{
    m_Settings.SetMode(TerrainBrushMode::Paint);
    m_Settings.SetPaintLayer(kDirt);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.SetPaintLayer(kGrass);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.SetPaintLayer(kDirt);
    StrokeAt(m_Terrain, 2.0f, 0.0f);

    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Paint);
    ASSERT_EQ(zones.size(), 2u) << "one Hand Paint per material";
    EXPECT_EQ(m_World.GetComponent<Components::TerrainPaintZone>(zones[0])->LayerIndex, kDirt);
    EXPECT_EQ(m_World.GetComponent<Components::TerrainPaintZone>(zones[1])->LayerIndex, kGrass);
    EXPECT_EQ(NameOf(zones[0]), "Hand Paint (Dirt)");
    EXPECT_EQ(NameOf(zones[1]), "Hand Paint (Grass)");
    EXPECT_GT(PayloadAt<Components::TerrainPaintZone>(zones[1], 0.0f, 0.0f), 0.0f) << "the Grass stroke painted nothing";
}

TEST_F(TerrainHandZonesTests, ASecondHandPaintOfOneMaterialTakesTheNextNumber)
{
    m_Settings.SetMode(TerrainBrushMode::Paint);
    m_Settings.SetPaintLayer(kDirt);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    StrokeAt(m_Terrain, 1000.0f, 0.0f);

    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Paint);
    ASSERT_EQ(zones.size(), 2u);
    EXPECT_EQ(NameOf(zones[0]), "Hand Paint (Dirt)");
    EXPECT_EQ(NameOf(zones[1]), "Hand Paint (Dirt) (1)");
}

TEST_F(TerrainHandZonesTests, AHandPaintOfAMaterialNamedWithDigitsKeepsTheMaterialInItsNumberedName)
{
    const ECS::EntityHandle first = m_World.CreateEntity();
    m_World.AddComponentImmediate(first, Components::MakeName("Hand Paint (2)"));
    m_World.AddComponentImmediate(first, Components::Parent{m_Terrain});

    EXPECT_EQ(TerrainHandZones(m_World).NewZoneName(m_Terrain, HandZoneKind::Paint, "2"), "Hand Paint (2) (1)");
}

TEST_F(TerrainHandZonesTests, ASecondHandPaintOfAMaterialWithALongNameTakesTheNextNumber)
{
    const std::string material(51, 'm');
    const TerrainHandZones zones(m_World);
    const ECS::EntityHandle first = m_World.CreateEntity();
    m_World.AddComponentImmediate(first,
                                  Components::MakeName(zones.NewZoneName(m_Terrain, HandZoneKind::Paint, material)));
    m_World.AddComponentImmediate(first, Components::Parent{m_Terrain});
    ASSERT_EQ(NameOf(first), "Hand Paint (" + material);

    EXPECT_EQ(zones.NewZoneName(m_Terrain, HandZoneKind::Paint, material),
              "Hand Paint (" + material.substr(4) + " (1)");
}

TEST_F(TerrainHandZonesTests, ABrushHeldStillForOneSecondRaisesItsZoneAtTheCenterByTheStrength)
{
    // The tool's pointer path: the press opens the stroke with no height, then each frame of the hold dabs.
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start{};
    const Mathematics::Vector3 center(6.0f, 0.0f, -2.0f);
    TerrainBrushPointerHold hold;
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition::FromVector3(center), m_Settings, 0.0f));
    hold.Press(Mathematics::WorldPosition::FromVector3(center), m_Terrain);
    const float spacing = m_Settings.GetRadius();
    std::vector<GameEngine::Editor::SceneTools::HeldDab> dabs;
    hold.FrameDabs(start, spacing, dabs);
    EXPECT_TRUE(dabs.empty());
    for (int frame = 1; frame <= 60; ++frame)
    {
        const auto now = start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(frame / 60.0));
        hold.FrameDabs(now, spacing, dabs);
        ASSERT_EQ(dabs.size(), 1u);
        stroke.Dab(dabs.front().Terrain, dabs.front().Point, m_Settings, dabs.front().Seconds);
    }
    hold.Release();
    stroke.End(m_Settings);

    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 1u);
    EXPECT_NEAR(PayloadAt<Components::TerrainSculptZone>(zones[0], center.x, center.z),
                TerrainBrushSettings::kDefaultSculptStrength, 0.01f)
        << "a one-second hold at the default strength does not make a hill as high as the strength";
}

TEST_F(TerrainHandZonesTests, TwoStrokesFarApartMakeTwoZonesEachInsideTheBound)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    StrokeAt(m_Terrain, 1000.0f, 0.0f);

    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 2u);
    EXPECT_EQ(NameOf(zones[0]), "Hand Sculpt");
    EXPECT_EQ(NameOf(zones[1]), "Hand Sculpt (1)");
    const TerrainECS::ZoneAuthoringSettings bound = TerrainHandZones::Bound(m_Settings.GetRadius());
    for (const ECS::EntityHandle zone : zones)
    {
        EXPECT_LE(m_World.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX, bound.MaxExtent);
        EXPECT_LE(PayloadOf<Components::TerrainSculptZone>(zone).Width(), bound.MaxDim);
    }
}

TEST_F(TerrainHandZonesTests, AStrokeThatWalksPastTheBoundGoesOnInTheNextZoneWithNoCutDabAndOneUndoEntry)
{
    std::vector<Mathematics::Vector3> path;
    for (float x = 0.0f; x <= 300.0f; x += 4.0f)
        path.emplace_back(x, 0.0f, 0.0f);
    Stroke(m_Terrain, path);

    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_GE(zones.size(), 2u);
    const float maxExtent = TerrainHandZones::Bound(m_Settings.GetRadius()).MaxExtent;
    for (const ECS::EntityHandle zone : zones)
        EXPECT_LE(m_World.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX, maxExtent);
    for (const Mathematics::Vector3& point : path)
    {
        float height = 0.0f;
        for (const ECS::EntityHandle zone : zones)
        {
            HandZoneDab dab;
            dab.X = point.x;
            dab.Z = point.z;
            if (TerrainHandZones(m_World).CanTake(m_Terrain, zone, dab))
                height += PayloadAt<Components::TerrainSculptZone>(zone, point.x, point.z);
        }
        EXPECT_GT(height, 0.0f) << "the dab at x = " << point.x << " was cut";
    }

    m_Undo.Undo();
    EXPECT_TRUE(Zones(m_Terrain, HandZoneKind::Sculpt).empty()) << "one undo removes every zone of the stroke";
}

// A fast stroke makes a zone and leaves it for the next one within one frame, before the editor gives the places.
TEST_F(TerrainHandZonesTests, TheZonesOfAFastStrokeKeepTheirOrderThroughUndoAndRedo)
{
    const Mathematics::WorldPosition start{};
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, start, m_Settings, kDabSeconds));
    stroke.Dab(m_Terrain, start + Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f), m_Settings, kDabSeconds);
    Editor::GivePlacesToNewRows(m_World);
    stroke.End(m_Settings);
    const std::vector<ECS::EntityHandle> rows = Editor::ChildrenInHierarchyOrder(m_World, m_Terrain);
    ASSERT_EQ(rows.size(), 2u);

    m_Undo.Undo();
    ASSERT_TRUE(Editor::ChildrenInHierarchyOrder(m_World, m_Terrain).empty());
    m_Undo.Redo();
    Editor::GivePlacesToNewRows(m_World);
    EXPECT_EQ(Editor::ChildrenInHierarchyOrder(m_World, m_Terrain), rows);
}

TEST_F(TerrainHandZonesTests, ADabOverTheEdgeOfAZoneAtItsBoundGoesWholeIntoTheNextZone)
{
    const TerrainECS::ZoneAuthoringSettings defaults{};
    const float radius = m_Settings.GetRadius();
    const float corner = defaults.MaxExtent - radius - defaults.Padding;
    Stroke(m_Terrain, {Mathematics::Vector3(-corner, 0.0f, -corner), Mathematics::Vector3(corner, 0.0f, -corner),
                       Mathematics::Vector3(-corner, 0.0f, corner), Mathematics::Vector3(corner, 0.0f, corner)});
    // The dab's center is inside the zone at its bound, and its rim is past the zone's edge.
    const float dabX = defaults.MaxExtent - 0.5f * radius;
    Stroke(m_Terrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(dabX, 0.0f, 0.0f)});
    HandZoneDab rim;
    rim.X = dabX + 0.75f * radius;
    float height = 0.0f;
    for (const ECS::EntityHandle zone : Zones(m_Terrain, HandZoneKind::Sculpt))
        if (TerrainHandZones(m_World).CanTake(m_Terrain, zone, rim))
            height += PayloadAt<Components::TerrainSculptZone>(zone, static_cast<float>(rim.X), static_cast<float>(rim.Z));
    EXPECT_GT(height, 0.0f) << "the dab was cut at the edge of the zone at its bound";
}

TEST_F(TerrainHandZonesTests, ASelectedZoneWinsOnlyOnItsTerrainForItsKindAndMaterial)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.RequestNewZone();
    StrokeAt(m_Terrain, 2.0f, 0.0f);
    m_Settings.SetMode(TerrainBrushMode::Paint);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    StrokeAt(m_OtherTerrain, 0.0f, 0.0f);
    const std::vector<ECS::EntityHandle> sculpts = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(sculpts.size(), 2u);
    const ECS::EntityHandle paint = Zones(m_Terrain, HandZoneKind::Paint).front();
    const ECS::EntityHandle otherTerrainsPaint = Zones(m_OtherTerrain, HandZoneKind::Paint).front();

    TerrainHandZones zones(m_World);
    HandZoneDab sculptDab;
    const std::vector<ECS::EntityHandle> terrainSculpts = zones.ZonesOf(m_Terrain, HandZoneKind::Sculpt);
    EXPECT_EQ(zones.StrokeTarget(m_Terrain, terrainSculpts, /*pinned=*/{}, {}, sculptDab, false), sculpts[1])
        << "of two zones that hold the dab, the one listed last";
    const std::vector<ECS::EntityHandle> selectFirst{sculpts[0]};
    EXPECT_EQ(zones.StrokeTarget(m_Terrain, terrainSculpts, /*pinned=*/{}, selectFirst, sculptDab, false), sculpts[0]);
    const std::vector<ECS::EntityHandle> selectPaint{paint};
    EXPECT_EQ(zones.StrokeTarget(m_Terrain, terrainSculpts, /*pinned=*/{}, selectPaint, sculptDab, false), sculpts[1])
        << "a selected zone of the other kind took a sculpt stroke";

    HandZoneDab grassDab;
    grassDab.Kind = HandZoneKind::Paint;
    grassDab.PaintLayer = kGrass;
    const std::vector<ECS::EntityHandle> terrainPaints = zones.ZonesOf(m_Terrain, HandZoneKind::Paint);
    EXPECT_FALSE(zones.StrokeTarget(m_Terrain, terrainPaints, /*pinned=*/{}, selectPaint, grassDab, false).IsValid())
        << "a selected Hand Paint of another material took a Grass stroke";
    const std::vector<ECS::EntityHandle> selectOtherTerrains{otherTerrainsPaint};
    HandZoneDab dirtDab = grassDab;
    dirtDab.PaintLayer = kDirt;
    EXPECT_EQ(zones.StrokeTarget(m_Terrain, terrainPaints, /*pinned=*/{}, selectOtherTerrains, dirtDab, false), paint)
        << "a selected zone of another terrain took the stroke";
    EXPECT_FALSE(
        zones.StrokeTarget(m_Terrain, terrainPaints, /*pinned=*/{}, {}, dirtDab, /*newZoneRequested=*/true).IsValid());
}

TEST_F(TerrainHandZonesTests, APinnedZoneTakesTheStrokeOverTheZoneUnderTheRingWhileItCanTakeTheDab)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.RequestNewZone();
    StrokeAt(m_Terrain, 2.0f, 0.0f);
    const std::vector<ECS::EntityHandle> sculpts = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(sculpts.size(), 2u);

    TerrainHandZones zones(m_World);
    const std::vector<ECS::EntityHandle> terrainSculpts = zones.ZonesOf(m_Terrain, HandZoneKind::Sculpt);
    HandZoneDab dab;
    const std::vector<ECS::EntityHandle> selectSecond{sculpts[1]};
    EXPECT_EQ(zones.StrokeTarget(m_Terrain, terrainSculpts, sculpts[0], selectSecond, dab, false), sculpts[0])
        << "the zone the Hierarchy selects took a stroke the pin names";
    EXPECT_FALSE(
        zones.StrokeTarget(m_Terrain, terrainSculpts, sculpts[0], {}, dab, /*newZoneRequested=*/true).IsValid())
        << "New is the first rule";

    // Far past the bound of every zone: the pin cannot take the dab, so the rules after it choose.
    HandZoneDab far;
    far.X = 1000.0f;
    EXPECT_FALSE(zones.StrokeTarget(m_Terrain, terrainSculpts, sculpts[0], {}, far, false).IsValid());
}

TEST_F(TerrainHandZonesTests, APinnedStrokeThatLeavesReachPaintsNothingThereAndPaintsThePinAgainOnItsWayBack)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.RequestNewZone();
    StrokeAt(m_Terrain, kOutOfReachX, 0.0f);
    const ECS::EntityHandle other = Zones(m_Terrain, HandZoneKind::Sculpt).back();
    ASSERT_NE(other, pinned);
    const float otherBefore = PayloadAt<Components::TerrainSculptZone>(other, kOutOfReachX, 0.0f);
    m_Settings.PinZone(pinned, Run());
    const std::size_t undoBefore = m_Undo.GetUndoCount();
    std::string& notice = GameEngine::Editor::TestStubs::LastSceneViewNotice();
    notice.clear();

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{20.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_TRUE(notice.empty()) << "a dab in reach showed the notice";
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{kOutOfReachX, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_EQ(notice, OutsideAreaNotice("Hand Sculpt"));
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{kOutOfReachX + 10.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    // Back in reach, at a point no earlier dab covered.
    notice.clear();
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{10.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_TRUE(notice.empty()) << "a dab back in reach showed the notice";
    stroke.End(m_Settings);

    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u) << "the stroke made a modifier out of the pin's reach";
    EXPECT_EQ(PayloadAt<Components::TerrainSculptZone>(other, kOutOfReachX, 0.0f), otherBefore)
        << "the stroke wrote a modifier that is not pinned";
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(pinned, 10.0f, 0.0f), 0.0f)
        << "the stroke did not paint the pinned modifier on its way back into reach";
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "the stroke out of reach ended the pin";
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore + 1u) << "the stroke is not one undo entry";
}

TEST_F(TerrainHandZonesTests, APinnedPressOutOfReachPaintsNothingAndMakesNoModifierAndADragIntoReachPaints)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    const std::size_t undoBefore = m_Undo.GetUndoCount();
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();

    Stroke(m_Terrain, {Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f),
                       Mathematics::Vector3(kOutOfReachX + 10.0f, 0.0f, 0.0f)});
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u) << "a press out of the pin's reach made a modifier";
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "a press out of reach ended the pin";
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutsideAreaNotice("Hand Sculpt"));
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNoticeAction().Label, "Switch to Auto");
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNoticeAction().Tooltip,
              "End the pin. Auto paints the modifier under the brush, or makes a new one.");
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore) << "a stroke that painted nothing made an undo entry";

    // A press out of reach, then a drag to a point in reach that no earlier dab covered.
    Stroke(m_Terrain, {Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f), Mathematics::Vector3(10.0f, 0.0f, 0.0f)});
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u);
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(pinned, 10.0f, 0.0f), 0.0f)
        << "a drag from a press out of reach did not paint the pin when it came into reach";
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore + 1u) << "the stroke that painted is not one undo entry";
}

TEST_F(TerrainHandZonesTests, SwitchToAutoInTheOutOfReachNoticeEndsThePinAndTheNextStrokeGoesWhereAutoPicks)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    StrokeAt(m_Terrain, kOutOfReachX, 0.0f);
    const GameEngine::Editor::TestStubs::RecordedNoticeAction useAuto =
        GameEngine::Editor::TestStubs::LastSceneViewNoticeAction();
    ASSERT_TRUE(useAuto.OnInvoke) << "the out-of-reach notice has no Switch to Auto button";
    const std::vector<float> heightsBefore = SculptHeights(pinned);

    useAuto.OnInvoke();
    EXPECT_FALSE(m_Settings.HasPin()) << "Switch to Auto did not end the pin";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u) << "Switch to Auto made a modifier";
    EXPECT_EQ(SculptHeights(pinned), heightsBefore) << "Switch to Auto painted the dabs the stroke missed";
    StrokeAt(m_Terrain, kOutOfReachX, 0.0f);
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u) << "the next stroke did not go by Auto";
}

TEST_F(TerrainHandZonesTests, APinnedTurnedZoneReachesOnlyItsBoundsAndAStrokePastThemPaintsNothingThere)
{
    constexpr float kTurnRadians = Mathematics::ToRadians(30.0f);
    const ZoneFootprint footprint{40.0f, 20.0f, 32.0f, 32.0f};
    const ECS::EntityHandle zone =
        TerrainHandZones(m_World).Create(m_Terrain, HandZoneKind::Sculpt, footprint, Mathematics::WorldPosition{}, 0.0,
                                         GUID::Generate(), 0, {});
    const Components::Transform turned = Components::Transform::FromTRS(
        Mathematics::WorldPosition{footprint.CenterX, 0.0, footprint.CenterZ},
        Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), kTurnRadians), Vector3(1.0f, 1.0f, 1.0f));
    m_World.AddComponentImmediate(zone, turned);
    Components::WorldTransform zoneWorld{};
    zoneWorld.Position = turned.Position;
    zoneWorld.Basis = turned.Basis;
    m_World.AddComponentImmediate(zone, zoneWorld);
    m_Settings.PinZone(zone, Run());
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();

    // 60 m from the center: past the turned zone's edge, where a zone along the world axes could grow to.
    Stroke(m_Terrain, {Mathematics::Vector3(footprint.CenterX, 0.0f, footprint.CenterZ),
                       Mathematics::Vector3(footprint.CenterX + 60.0f, 0.0f, footprint.CenterZ),
                       Mathematics::Vector3(footprint.CenterX, 0.0f, footprint.CenterZ)});
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt), std::vector<ECS::EntityHandle>{zone})
        << "a stroke past the bounds of a turned pinned zone made a modifier";
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutsideAreaNotice(NameOf(zone)));
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), zone);
}

TEST_F(TerrainHandZonesTests, APinnedStrokeThatCrossesOntoAnotherTerrainWritesNothingThereAndKeepsThePin)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    const HandZoneDab ring;

    // Each frame the brush tool keeps the pin, then dabs where the pointer is.
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    TerrainHandZoneStroke::KeepPinToTerrain(m_World, ring, m_Settings);
    // In the pin's reach, but on the other terrain.
    stroke.Dab(m_OtherTerrain, Mathematics::WorldPosition{10.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    TerrainHandZoneStroke::KeepPinToTerrain(m_World, ring, m_Settings);
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{-10.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    stroke.End(m_Settings);

    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "the pin ended while the stroke was on another terrain";
    EXPECT_TRUE(Zones(m_OtherTerrain, HandZoneKind::Sculpt).empty()) << "the stroke made a modifier on that terrain";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u);
    EXPECT_EQ(PayloadAt<Components::TerrainSculptZone>(pinned, 10.0f, 0.0f), 0.0f)
        << "the dab on the other terrain was painted";
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(pinned, -10.0f, 0.0f), 0.0f)
        << "back on its terrain the stroke did not paint the pin";
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OtherTerrainNotice("Hand Sculpt"));
}

TEST_F(TerrainHandZonesTests, APinnedHandPaintOutOfReachPaintsNothingThereAndKeepsThePin)
{
    m_Settings.SetMode(TerrainBrushMode::Paint);
    m_Settings.SetPaintLayer(kDirt);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Paint).front();
    m_Settings.PinZone(pinned, Run());
    const std::size_t undoBefore = m_Undo.GetUndoCount();
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();

    Stroke(m_Terrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f),
                       Mathematics::Vector3(-10.0f, 0.0f, 0.0f)});
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Paint), std::vector<ECS::EntityHandle>{pinned})
        << "a Paint stroke out of the pin's reach made a modifier";
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "a Paint stroke out of reach ended the pin";
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutsideAreaNotice("Hand Paint (Dirt)"));
    EXPECT_GT(PayloadAt<Components::TerrainPaintZone>(pinned, -10.0f, 0.0f), 0.0f)
        << "the stroke did not paint the pinned Hand Paint on its way back into reach";
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore + 1u);
}

TEST_F(TerrainHandZonesTests, AChangeFromRaiseToPaintDuringAPinnedStrokeEndsThePinAndTheRestGoesWhereAutoPicks)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.PinZone(Zones(m_Terrain, HandZoneKind::Sculpt).front(), Run());
    const std::size_t undoBefore = m_Undo.GetUndoCount();

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    m_Settings.SetMode(TerrainBrushMode::Paint);
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{2.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    stroke.End(m_Settings);

    EXPECT_FALSE(m_Settings.HasPin()) << "Paint kept the pin of a Hand Sculpt";
    const std::vector<ECS::EntityHandle> paints = Zones(m_Terrain, HandZoneKind::Paint);
    ASSERT_EQ(paints.size(), 1u) << "the rest of the stroke did not go where Auto picks";
    EXPECT_GT(PayloadAt<Components::TerrainPaintZone>(paints[0], 2.0f, 0.0f), 0.0f);
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore + 1u) << "the stroke over two modifiers is not one undo entry";
}

TEST_F(TerrainHandZonesTests, AnUndoOfAPressOutOfReachAndADragIntoReachPutsThePinnedHeightsBackAndARedoPaintsThem)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    const std::vector<float> before = SculptHeights(pinned);

    Stroke(m_Terrain, {Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f), Mathematics::Vector3(-5.0f, 0.0f, 0.0f),
                       Mathematics::Vector3(-8.0f, 0.0f, 0.0f)});
    const std::vector<float> painted = SculptHeights(pinned);
    ASSERT_NE(painted, before) << "the drag into reach painted nothing";

    m_Undo.Undo();
    EXPECT_EQ(SculptHeights(pinned), before) << "the undo did not put the pinned modifier's heights back";
    m_Undo.Redo();
    EXPECT_EQ(SculptHeights(pinned), painted) << "the redo did not paint the heights again";
}

TEST_F(TerrainHandZonesTests, AStrokeHeldOutOfReachShowsTheNoticeAtTheEdgeOfReachAndOncePerHalfOfItsTime)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.PinZone(Zones(m_Terrain, HandZoneKind::Sculpt).front(), Run());
    std::size_t& shows = GameEngine::Editor::TestStubs::SceneViewNoticeCount();

    // A press in reach, then 48 frames of a quarter second held out of reach: 12 s, longer than the notice lasts.
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    shows = 0;
    for (int frame = 0; frame < 48; ++frame)
        stroke.Dab(m_Terrain, Mathematics::WorldPosition{kOutOfReachX, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_EQ(shows, 3u) << "the notice shows when the stroke leaves reach, then after 5 s and 10 s of the hold, "
                            "not at every frame";
    shows = 0;
    stroke.End(m_Settings);
    EXPECT_EQ(shows, 1u) << "a release out of reach did not show the notice for its full time";
}

TEST_F(TerrainHandZonesTests, AStrokeThatComesBackIntoReachShowsNoNoticeAtTheRelease)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.PinZone(Zones(m_Terrain, HandZoneKind::Sculpt).front(), Run());
    std::size_t& shows = GameEngine::Editor::TestStubs::SceneViewNoticeCount();

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{kOutOfReachX, 0.0, 0.0}, m_Settings, kDabSeconds));
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{-5.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    shows = 0;
    stroke.End(m_Settings);
    EXPECT_EQ(shows, 0u) << "the release in reach showed \"out of reach here\"";
}

TEST_F(TerrainHandZonesTests, APinThatEndsDuringAStrokeOutOfReachShowsNoNoticeAtTheRelease)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    m_Settings.PinZone(Zones(m_Terrain, HandZoneKind::Sculpt).front(), Run());
    std::size_t& shows = GameEngine::Editor::TestStubs::SceneViewNoticeCount();

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{kOutOfReachX, 0.0, 0.0}, m_Settings, kDabSeconds));
    // A mode key in the frame of the release: the pin ends with no dab after it.
    m_Settings.SetMode(TerrainBrushMode::Paint);
    ASSERT_FALSE(m_Settings.HasPin());
    shows = 0;
    stroke.End(m_Settings);
    EXPECT_EQ(shows, 0u) << "the release named a modifier that is no longer pinned";
}

TEST_F(TerrainHandZonesTests, APinnedModifierDeletedDuringAStrokeOutOfReachShowsNoNoticeAtTheRelease)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    std::size_t& shows = GameEngine::Editor::TestStubs::SceneViewNoticeCount();

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{kOutOfReachX, 0.0, 0.0}, m_Settings, kDabSeconds));
    // A delete or an undo in the frame of the release: the modifier is gone before the brush tool ends the pin.
    m_World.DestroyEntityImmediate(pinned);
    shows = 0;
    stroke.End(m_Settings);
    EXPECT_EQ(shows, 0u) << "the release named a modifier that no longer exists";
}

TEST_F(TerrainHandZonesTests, APinFromBeforeASceneLoadEndsAtThePress)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle oldZone = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    const ECS::EntityHandleRun oldRun = Run();
    // A scene load clears the world, which starts a new run of handles: the new scene's zone takes the old handle.
    m_World.Clear();
    m_Terrain = MakeTerrain(kTerrainName);
    m_OtherTerrain = MakeTerrain(kOtherTerrainName);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    ASSERT_NE(Run(), oldRun) << "the clear did not start a new handle run";
    ASSERT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).front(), oldZone) << "no handle of the new run names the old zone";

    m_Settings.PinZone(oldZone, oldRun);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_FALSE(m_Settings.HasPin()) << "a pin from before the scene load outlived a press in the new scene";
}

TEST_F(TerrainHandZonesTests, APressEndsThePinOfADeletedModifier)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle zone = Zones(m_Terrain, HandZoneKind::Sculpt).front();

    m_Settings.PinZone(zone, Run());
    m_World.DestroyEntityImmediate(zone);
    StrokeAt(m_Terrain, 1.0f, 0.0f);
    EXPECT_FALSE(m_Settings.HasPin()) << "the pin of a deleted zone outlived a press";
}

TEST_F(TerrainHandZonesTests, ABrushOverAnotherTerrainWithNoStrokeHeldKeepsThePin)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    HandZoneDab ring;
    ring.X = 10.0;

    // The brush tool keeps the pin at each frame: ten frames over the other terrain with no stroke held.
    for (int frame = 0; frame < 10; ++frame)
        TerrainHandZoneStroke::KeepPinToTerrain(m_World, ring, m_Settings);
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "a hover over another terrain ended the pin";
}

TEST_F(TerrainHandZonesTests, ThePinRefusesTheDabWhereAPressPaintsNothing)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    HandZoneDab inReach;
    inReach.X = 10.0;
    HandZoneDab outOfReach;
    outOfReach.X = kOutOfReachX;
    EXPECT_FALSE(TerrainHandZoneStroke::PinRefuses(m_World, m_Terrain, outOfReach, m_Settings)) << "with no pin";

    m_Settings.PinZone(pinned, Run());
    EXPECT_FALSE(TerrainHandZoneStroke::PinRefuses(m_World, m_Terrain, inReach, m_Settings)) << "in reach";
    EXPECT_TRUE(TerrainHandZoneStroke::PinRefuses(m_World, m_Terrain, outOfReach, m_Settings)) << "out of reach";
    EXPECT_TRUE(TerrainHandZoneStroke::PinRefuses(m_World, m_OtherTerrain, inReach, m_Settings))
        << "in reach, on another terrain";
    m_Settings.RequestNewZone();
    EXPECT_FALSE(TerrainHandZoneStroke::PinRefuses(m_World, m_Terrain, outOfReach, m_Settings))
        << "with a new zone requested";
}

TEST_F(TerrainHandZonesTests, APinEndsWhenItsModifierMovesUnderAnEntityThatIsNotATerrain)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    Components::Parent plain;
    plain.Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(pinned, plain);

    TerrainHandZoneStroke::KeepPinToTerrain(m_World, HandZoneDab{}, m_Settings);
    EXPECT_FALSE(m_Settings.HasPin()) << "the pin of a modifier that is not under a terrain stayed";
}

TEST_F(TerrainHandZonesTests, TheTargetListOfAnotherTerrainNamesThePinLastAndTheNextStrokeThereIsNotThePin)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    StrokeAt(m_OtherTerrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    const ECS::EntityHandle other = Zones(m_OtherTerrain, HandZoneKind::Sculpt).front();
    TerrainHandZones zones(m_World);
    const std::vector<ECS::EntityHandle> otherZones = zones.ZonesOf(m_OtherTerrain, HandZoneKind::Sculpt);
    const HandZoneDab ring;

    // The bar's list over the other terrain: its own modifier, then the pin, which the bar marks out of reach.
    std::vector<ECS::EntityHandle> listed;
    zones.ListServing(m_OtherTerrain, otherZones, pinned, ring, listed);
    EXPECT_EQ(listed, (std::vector<ECS::EntityHandle>{other, pinned})) << "the list over another terrain lost the pin";
    EXPECT_NE(zones.StrokeTarget(m_OtherTerrain, otherZones, pinned, {}, ring, false), pinned);
    zones.ListServing(m_Terrain, zones.ZonesOf(m_Terrain, HandZoneKind::Sculpt), pinned, ring, listed);
    EXPECT_EQ(listed, std::vector<ECS::EntityHandle>{pinned}) << "the pin's own terrain lists it twice";
}

TEST_F(TerrainHandZonesTests, APressOnAnotherTerrainKeepsThePinPaintsNothingAndShowsTheNoticeOnce)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    StrokeAt(m_OtherTerrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    const ECS::EntityHandle other = Zones(m_OtherTerrain, HandZoneKind::Sculpt).front();
    const std::vector<float> pinnedBefore = SculptHeights(pinned);
    const std::vector<float> otherBefore = SculptHeights(other);
    m_Settings.PinZone(pinned, Run());
    const std::size_t undoBefore = m_Undo.GetUndoCount();
    std::size_t& shows = GameEngine::Editor::TestStubs::SceneViewNoticeCount();
    shows = 0;

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_OtherTerrain, {}, Mathematics::WorldPosition{1.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    EXPECT_EQ(shows, 1u) << "the press on the other terrain did not show the out-of-reach notice once";
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OtherTerrainNotice("Hand Sculpt"));
    stroke.End(m_Settings);

    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "a press on another terrain ended the pin";
    EXPECT_EQ(Zones(m_OtherTerrain, HandZoneKind::Sculpt), std::vector<ECS::EntityHandle>{other});
    EXPECT_EQ(SculptHeights(other), otherBefore) << "the press on the other terrain painted its modifier";
    EXPECT_EQ(SculptHeights(pinned), pinnedBefore) << "the press on the other terrain painted the pinned modifier";
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore) << "a stroke that painted nothing made an undo entry";
}

TEST_F(TerrainHandZonesTests, AStrokeFromAnotherTerrainIntoThePinsAreaPaintsThePinAndOneUndoPutsItBack)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    const std::vector<float> before = SculptHeights(pinned);
    m_Settings.PinZone(pinned, Run());

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_OtherTerrain, {}, Mathematics::WorldPosition{1.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{2.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    ASSERT_TRUE(stroke.End(m_Settings)) << "the stroke recorded no undo step";
    ASSERT_NE(SculptHeights(pinned), before) << "the dab in the pin's area on its own terrain painted nothing";
    EXPECT_TRUE(Zones(m_OtherTerrain, HandZoneKind::Sculpt).empty()) << "the stroke made a modifier there";
    m_Undo.Undo();
    EXPECT_EQ(SculptHeights(pinned), before) << "one undo did not put the pinned modifier's heights back";
}

TEST_F(TerrainHandZonesTests, AnAutoStrokeFromOneTerrainOntoAnotherWritesEachDabIntoAModifierOfTheTerrainUnderIt)
{
    // The second terrain starts at x = kSeamX: the dabs there land on it.
    constexpr float kSeamX = 150.0f;
    // The brush radius plus the most a zone grows past a dab (TerrainHandZoneStroke's grow headroom), rounded up.
    constexpr float kSeamMargin = 32.0f;
    const std::size_t undoBefore = m_Undo.GetUndoCount();
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0, 0.0, 0.0}, m_Settings, kDabSeconds));
    std::vector<float> onOther;
    for (float x = 4.0f; x <= 300.0f; x += 4.0f)
    {
        const ECS::EntityHandle under = x < kSeamX ? m_Terrain : m_OtherTerrain;
        stroke.Dab(under, Mathematics::WorldPosition{x, 0.0, 0.0}, m_Settings, kDabSeconds);
        if (under == m_OtherTerrain)
            onOther.push_back(x);
    }
    stroke.End(m_Settings);

    ASSERT_FALSE(Zones(m_OtherTerrain, HandZoneKind::Sculpt).empty())
        << "the dabs on the second terrain made no modifier of that terrain";
    TerrainHandZones zones(m_World);
    for (const float x : onOther)
    {
        HandZoneDab dab;
        dab.X = x;
        float otherHeight = 0.0f;
        for (const ECS::EntityHandle zone : Zones(m_OtherTerrain, HandZoneKind::Sculpt))
            if (zones.CanTake(m_OtherTerrain, zone, dab))
                otherHeight += PayloadAt<Components::TerrainSculptZone>(zone, x, 0.0f);
        EXPECT_GT(otherHeight, 0.0f) << "the dab at x = " << x << " is in no modifier of the terrain under it";
        // A modifier of the first terrain holds its last dabs whole, with a grow margin: past it, none reaches.
        if (x < kSeamX + kSeamMargin)
            continue;
        for (const ECS::EntityHandle zone : Zones(m_Terrain, HandZoneKind::Sculpt))
        {
            HandZoneRect rect;
            ASSERT_TRUE(zones.ReadRect(zone, rect));
            EXPECT_GT(std::abs(x - rect.CenterX), rect.HalfX)
                << "a modifier of the first terrain covers the dab at x = " << x << " on the second terrain";
        }
    }

    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore + 1u) << "the stroke over two terrains is not one undo entry";
    m_Undo.Undo();
    EXPECT_TRUE(Zones(m_Terrain, HandZoneKind::Sculpt).empty());
    EXPECT_TRUE(Zones(m_OtherTerrain, HandZoneKind::Sculpt).empty()) << "one undo did not remove the whole stroke";
}

// The hand zones of two instances of a prefab whose root is a Hand Sculpt with a payload, placed under the terrain.
class TerrainHandZonesPrefabTests : public TerrainHandZonesTests
{
protected:
    static constexpr float kZoneHalfExtent = 12.0f;
    // The instances' centers: far enough apart that a dab on one never reaches the other.
    static constexpr float kFirstX = 0.0f;
    static constexpr float kSecondX = 100.0f;

    void SetUp() override
    {
        TerrainHandZonesTests::SetUp();

        // The prefab's payload: one raised texel, so a write over it shows.
        m_PrefabPayload = GUID::Generate();
        const TerrainECS::ZoneAuthoringSettings bound = TerrainHandZones::Bound(m_Settings.GetRadius());
        const uint32_t dim = TerrainECS::PayloadDimForExtent(kZoneHalfExtent, bound);
        TerrainService& service = TerrainService::Get();
        service.EnsureZonePayload(m_PrefabPayload, TerrainECS::ZonePayloadFormat::SculptOffsetR32F, dim, dim);
        service.EditZoneTexels(m_PrefabPayload)->Offset(0, 0) = 1.0f;
        service.MarkZonePayloadSaved(m_PrefabPayload);

        m_Folder = EngineCore::GetInstance().GetAssetManager().GetAssetRoot() /
                   ("ge_hand_zone_prefab_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(m_Folder);
        m_Prefab = RegisterPrefab("Pad.prefab", m_PrefabPayload);
        ASSERT_FALSE(m_Prefab.IsNull());
    }

    void TearDown() override
    {
        TerrainHandZonesTests::TearDown();
        std::error_code ec;
        std::filesystem::remove_all(m_Folder, ec);
    }

    // Writes `text` into the project as `fileName` and returns its GUID.
    GUID RegisterFile(const char* fileName, std::string_view text)
    {
        const std::filesystem::path file = (m_Folder / fileName).lexically_normal();
        std::ofstream(file, std::ios::binary) << text;
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        EXPECT_TRUE(assets.GetRegistry().RegisterAssetByPath(file).IsOk());
        return assets.ResolveAssetGuid(file);
    }

    // A prefab whose root is a Hand Sculpt that names `payload`.
    GUID RegisterPrefab(const char* fileName, const GUID& payload)
    {
        return RegisterFile(fileName, "[prefab version=1]\n[entity id=\"root\"]\nTerrainSculptZone.extentX = 12\n"
                                      "TerrainSculptZone.extentZ = 12\nTerrainSculptZone.payload = \"" +
                                          payload.ToString() + "\"\n");
    }

    // An instance of the prefab under the terrain, its zone centered at (x, 0, 0).
    ECS::EntityHandle Place(float x)
    {
        Components::Transform at{};
        at.SetIdentity();
        at.Translate(x, 0.0f, 0.0f);
        const ECS::EntityHandle root = Scene::PlacePrefab(m_World, m_Prefab, at, m_Terrain);
        if (root.IsValid())
            m_World.AddComponentImmediate(root, Components::ComputeWorldPose(m_World, root));
        return root;
    }

    GUID PayloadGuidOf(ECS::EntityHandle zone)
    {
        return m_World.GetComponent<Components::TerrainSculptZone>(zone)->PayloadRef.ToGuid();
    }

    // A Hand Sculpt and its duplicate, which name one file of the saved scene `scene`.
    struct ZoneAndDuplicate
    {
        ECS::EntityHandle Original;
        ECS::EntityHandle Copy;
        std::filesystem::path File;
        std::vector<char> Bytes;
    };
    static std::vector<char> ReadAllBytes(const std::filesystem::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    ZoneAndDuplicate SaveZoneAndDuplicate(Editor::SceneDocumentManager& doc, const std::filesystem::path& scene)
    {
        m_World.Clear();
        m_Terrain = MakeTerrain(kTerrainName);
        StrokeAt(m_Terrain, 0.0f, 0.0f);
        ZoneAndDuplicate zones;
        zones.Original = Zones(m_Terrain, HandZoneKind::Sculpt).at(0);
        zones.Copy = Editor::DuplicateEntitySubtreeRoots(m_World, {zones.Original}).NewRoots.at(0);
        EXPECT_TRUE(doc.SaveAs(scene));
        EXPECT_EQ(PayloadGuidOf(zones.Copy), PayloadGuidOf(zones.Original));
        std::filesystem::last_write_time(scene, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
        AssetMetadata meta{};
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(
            PayloadGuidOf(zones.Original), meta));
        zones.File = meta.Path;
        zones.Bytes = ReadAllBytes(zones.File);
        EXPECT_FALSE(zones.Bytes.empty());
        return zones;
    }

    // A stroke on `zone` that starts in it and ends outside, so the zone grows.
    void StrokeOutside(ECS::EntityHandle zone)
    {
        const float edge = m_World.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX;
        Stroke(m_Terrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(edge, 0.0f, 0.0f)}, {zone});
    }

    // The heights of each Hand Sculpt of `world`, sorted; empty for one that finds no samples.
    static std::vector<std::vector<float>> SculptHeightsIn(ECS::World& world)
    {
        std::vector<std::vector<float>> heights;
        world.Query<ECS::Read<Components::TerrainSculptZone>>().Each(
            [&heights](ECS::EntityHandle, const Components::TerrainSculptZone& zone)
            {
                const auto* payload = TerrainService::Get().ResolveZonePayload(zone.PayloadRef.ToGuid());
                heights.push_back(payload ? TestZoneTexels::Rows<float>(*payload) : std::vector<float>{});
            });
        std::ranges::sort(heights);
        return heights;
    }

    // Duplicates a saved zone, sculpts the copy, lets the autosave run, and opens the scene again with `choice`, as
    // after a crash. With `nameTaken`, another zone file has the name of the new file by then.
    void ExpectGroundAfterACrash(Editor::SceneBackupChoice choice, bool nameTaken)
    {
        const bool restores = choice == Editor::SceneBackupChoice::Restore;
        const std::filesystem::path scene = m_Folder / (restores ? "Restored.scene" : "Discarded.scene");
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&m_World);
        const ZoneAndDuplicate zones = SaveZoneAndDuplicate(doc, scene);
        const std::vector<float> saved = SculptHeights(zones.Original);
        StrokeOutside(zones.Copy);
        const std::vector<float> stroked = SculptHeights(zones.Copy);
        ASSERT_NE(stroked.size(), saved.size()) << "the zone did not grow";
        const GUID own = PayloadGuidOf(zones.Copy);
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_EQ(PayloadGuidOf(zones.Copy), own) << "the autosave changed the scene";

        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scene);
        ASSERT_EQ(scan.LivePayloads.size(), 1u);
        const std::filesystem::path newFile = scan.LivePayloads.front();
        if (nameTaken)
        {
            std::filesystem::copy_file(zones.File, newFile);
            ASSERT_TRUE(registry.RegisterAssetByPath(newFile).IsOk());
        }
        const Editor::SceneRecoveryResolution answer = Editor::ResolveRecoveryDecision(scan, choice);
        if (!restores)
        {
            EXPECT_FALSE(std::filesystem::exists(scan.Folder)) << "the discard left a staged file";
            EXPECT_FALSE(std::filesystem::exists(newFile));
            EXPECT_TRUE(registry.GetAssetGUID(newFile).IsNull()) << "the project lists a file that nothing made";
        }

        ECS::World opened;
        Editor::SceneDocumentManager next;
        next.SetWorld(&opened);
        ASSERT_TRUE(restores ? next.OpenSceneRecovered(answer.ContentPathToOpen, scene) : next.OpenSceneReplace(scene));
        std::vector<std::vector<float>> expected{saved, restores ? stroked : saved};
        std::ranges::sort(expected);
        EXPECT_EQ(SculptHeightsIn(opened), expected);
        ASSERT_TRUE(next.Save());
        EXPECT_EQ(ReadAllBytes(zones.File), zones.Bytes) << "the file of the original changed";
        if (nameTaken)
            EXPECT_EQ(ReadAllBytes(newFile), zones.Bytes) << "the restore wrote over the file of another zone";

        EXPECT_FALSE(Editor::ScanForSceneRecovery(scene).RecoveryPending());
        ECS::World last;
        next.SetWorld(&last);
        ASSERT_TRUE(next.OpenSceneReplace(scene));
        EXPECT_EQ(SculptHeightsIn(last), expected);
        Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(scene));
    }

    // The overrides of the instance at `root` that a scene save writes.
    std::vector<Scene::PrefabOverride> OverridesOf(ECS::EntityHandle root)
    {
        Components::ParentRelationIndex parentIndex;
        std::vector<Scene::PrefabInstanceEntity> described;
        EXPECT_TRUE(Scene::DescribePrefabInstance(m_World, root, parentIndex, described));
        return described.empty() ? std::vector<Scene::PrefabOverride>{} : described.front().Overrides;
    }

    static bool HasPayloadOverride(const std::vector<Scene::PrefabOverride>& overrides)
    {
        return std::any_of(overrides.begin(), overrides.end(), [](const Scene::PrefabOverride& entry)
                           { return entry.Component == "TerrainSculptZone" && entry.Field == "payload"; });
    }

    std::filesystem::path m_Folder;
    GUID m_Prefab;
    GUID m_PrefabPayload;
};

TEST_F(TerrainHandZonesPrefabTests, AStrokeOnOnePrefabInstancesModifierWritesOnlyThatInstanceAndAnUndoRestoresIt)
{
    const ECS::EntityHandle first = Place(kFirstX);
    const ECS::EntityHandle second = Place(kSecondX);
    ASSERT_TRUE(first.IsValid() && second.IsValid()) << "the prefab did not place";
    ASSERT_EQ(PayloadGuidOf(first), m_PrefabPayload);
    ASSERT_EQ(PayloadGuidOf(second), m_PrefabPayload);
    const TerrainECS::TerrainZonePayload prefabBefore = *TerrainService::Get().GetZonePayload(m_PrefabPayload);
    const std::vector<uint8> prefabBytes = TerrainECS::EncodeZonePayload(prefabBefore);

    // A stroke inside the first instance's modifier: the modifier holds every dab, so it does not grow.
    Stroke(m_Terrain, {Mathematics::Vector3(kFirstX, 0.0f, 0.0f), Mathematics::Vector3(kFirstX + 1.0f, 0.0f, 0.0f)});

    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u) << "the stroke made a modifier";
    EXPECT_NE(PayloadGuidOf(first), m_PrefabPayload) << "the stroked instance still shares the prefab's payload";
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(first, kFirstX, 0.0f), 0.0f) << "the stroke wrote nothing";
    EXPECT_EQ(PayloadGuidOf(second), m_PrefabPayload) << "the stroke changed the other instance's modifier";
    EXPECT_EQ(TerrainECS::EncodeZonePayload(*TerrainService::Get().GetZonePayload(m_PrefabPayload)), prefabBytes)
        << "the stroke wrote the prefab's payload, which the other instance and the prefab file show";
    EXPECT_TRUE(HasPayloadOverride(OverridesOf(first))) << "a save does not keep the stroke as the instance's override";
    EXPECT_FALSE(HasPayloadOverride(OverridesOf(second)));

    m_Undo.Undo();
    EXPECT_EQ(PayloadGuidOf(first), m_PrefabPayload) << "the undo did not give the instance the prefab's payload back";
    EXPECT_FALSE(HasPayloadOverride(OverridesOf(first))) << "the undo left an override on the instance";
    EXPECT_EQ(TerrainECS::EncodeZonePayload(*TerrainService::Get().GetZonePayload(m_PrefabPayload)), prefabBytes);
}

// The copy that the first stroke makes has no file until a save, so a crash before it needs the staged copy.
TEST_F(TerrainHandZonesPrefabTests, ACrashAfterAStrokeOnADuplicateLosesNoGround)
{
    for (const Editor::SceneBackupChoice choice : {Editor::SceneBackupChoice::Restore,
                                                   Editor::SceneBackupChoice::Discard})
    {
        SCOPED_TRACE(choice == Editor::SceneBackupChoice::Restore ? "Restore" : "Discard");
        ExpectGroundAfterACrash(choice, /*nameTaken*/ false);
    }
}

// A switch of the branch can bring a file with the name that the backup chose.
TEST_F(TerrainHandZonesPrefabTests, ARestoreOfAStrokeOnADuplicateReplacesNoFileThatTookItsName)
{
    ExpectGroundAfterACrash(Editor::SceneBackupChoice::Restore, /*nameTaken*/ true);
}

// A Restore makes the file of each staged copy, so a copy that no zone names any more must go.
TEST_F(TerrainHandZonesPrefabTests, AnAutosaveAfterTheUndoOfAStrokeOnADuplicateDropsItsStagedCopy)
{
    const std::filesystem::path scene = m_Folder / "Yard.scene";
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&m_World);
    const ZoneAndDuplicate zones = SaveZoneAndDuplicate(doc, scene);
    StrokeOutside(zones.Copy);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(Editor::ScanForSceneRecovery(scene).StagedPayloads.size(), 1u);

    m_Undo.Undo();
    ASSERT_EQ(PayloadGuidOf(zones.Copy), PayloadGuidOf(zones.Original));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    EXPECT_TRUE(Editor::ScanForSceneRecovery(scene).StagedPayloads.empty());
    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(scene));
}

// Two Hand Sculpts of a saved scene, out of each other's reach, each with its own data file. As after an open of the
// scene, no ground is in memory.
class TerrainHandZonesUnreadFileTests : public TerrainHandZonesPrefabTests
{
protected:
    void SetUp() override
    {
        TerrainHandZonesPrefabTests::SetUp();
        m_World.Clear();
        m_Terrain = MakeTerrain(kTerrainName);
        StrokeAt(m_Terrain, 0.0f, 0.0f);
        StrokeAt(m_Terrain, kOutOfReachX, 0.0f);
        const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
        ASSERT_EQ(zones.size(), 2u);
        m_Unread = zones[0];
        m_Readable = zones[1];
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&m_World);
        ASSERT_TRUE(doc.SaveAs(m_Folder / "Yard.scene")) << doc.GetLastSaveFailure().value_or("");
        AssetMetadata meta{};
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(
            PayloadGuidOf(m_Unread), meta));
        m_File = meta.Path;
        m_Bytes = ReadAllBytes(m_File);
        m_SavedHeight = PayloadAt<Components::TerrainSculptZone>(m_Unread, 0.0f, 0.0f);
        ASSERT_GT(m_SavedHeight, 0.0f);
        TerrainService::Get().ClearZonePayloads();
        m_UndoBefore = m_Undo.GetUndoCount();
        GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
        GameEngine::Editor::TestStubs::SceneViewNoticeCount() = 0;
    }

    void WriteFile(std::string_view bytes) const
    {
        std::ofstream(m_File, std::ios::binary | std::ios::trunc) << bytes;
    }
    // What version control leaves in place of the file until it gets the content.
    void ReplaceFileByAPointer() const
    {
        WriteFile("version https://git-lfs.github.com/spec/v1\noid sha256:4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258"
                  "daaa5e2ca24d17e2393\nsize 12345\n");
    }

    void ExpectNothingOfTheUnreadZone()
    {
        EXPECT_EQ(TerrainService::Get().GetZonePayload(PayloadGuidOf(m_Unread)), nullptr)
            << "flat ground took the place of the file, and a save writes it";
        EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u) << "the stroke made a modifier";
        const std::string& notice = GameEngine::Editor::TestStubs::LastSceneViewNotice();
        EXPECT_NE(notice.find("\"" + NameOf(m_Unread) + "\""), std::string::npos) << notice;
        EXPECT_NE(notice.find(m_File.filename().string()), std::string::npos) << notice;
        EXPECT_EQ(GameEngine::Editor::TestStubs::SceneViewNoticeCount(), 1u);
    }

    void ExpectAPressPaintsNothing()
    {
        TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
        EXPECT_FALSE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0, 0.0, 0.0}, m_Settings, kDabSeconds));
        ExpectNothingOfTheUnreadZone();
        EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave());
        EXPECT_EQ(m_Undo.GetUndoCount(), m_UndoBefore);
    }

    void ExpectTheNextPressPaintsOnTheSavedGround()
    {
        StrokeAt(m_Terrain, 0.0f, 0.0f);
        EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(m_Unread, 0.0f, 0.0f), m_SavedHeight * 1.5f)
            << "the stroke is not on the ground of the file";
        EXPECT_EQ(m_Undo.GetUndoCount(), m_UndoBefore + 1u);
    }

    ECS::EntityHandle m_Unread;   // at the origin
    ECS::EntityHandle m_Readable; // at kOutOfReachX
    std::filesystem::path m_File; // of m_Unread
    std::vector<char> m_Bytes;
    float m_SavedHeight = 0.0f; // of m_Unread at the origin
    std::size_t m_UndoBefore = 0;
};

TEST_F(TerrainHandZonesUnreadFileTests, APressOnAModifierWhoseFileIsAPointerPaintsNothingUntilTheFileIsBack)
{
    ReplaceFileByAPointer();
    ExpectAPressPaintsNothing();
    WriteFile({m_Bytes.data(), m_Bytes.size()});
    ExpectTheNextPressPaintsOnTheSavedGround();
}

TEST_F(TerrainHandZonesUnreadFileTests, APressOnAModifierWhoseFileAnotherProgramHoldsPaintsNothingUntilItLetsGo)
{
    {
        const TestUtils::ScopedUnreadableFile held(m_File);
        ASSERT_TRUE(held.Holds());
        ExpectAPressPaintsNothing();
    }
    ExpectTheNextPressPaintsOnTheSavedGround();
}

TEST_F(TerrainHandZonesUnreadFileTests, ADragPaintsNothingOverTheModifierWhoseFileDoesNotReadAndGoesOnAfterIt)
{
    ReplaceFileByAPointer();
    Stroke(m_Terrain, {Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f), Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                       Mathematics::Vector3(1.0f, 0.0f, 0.0f), Mathematics::Vector3(kOutOfReachX, 0.0f, 10.0f)});
    ExpectNothingOfTheUnreadZone();
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(m_Readable, kOutOfReachX, 10.0f), 0.0f)
        << "the stroke did not go on after the modifier";
    EXPECT_EQ(m_Undo.GetUndoCount(), m_UndoBefore + 1u);
}

TEST_F(TerrainHandZonesUnreadFileTests, AStrokeIntoAPinnedModifierWhoseFileDoesNotReadPaintsNothing)
{
    ReplaceFileByAPointer();
    m_Settings.PinZone(m_Unread, Run());
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    ExpectNothingOfTheUnreadZone();
    EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave());
    EXPECT_EQ(m_Undo.GetUndoCount(), m_UndoBefore);
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), m_Unread);
}

// Nothing is lost there: a save makes the file.
TEST_F(TerrainHandZonesUnreadFileTests, AStrokeOnAModifierWhoseFileIsGoneStartsFromFlatGround)
{
    ASSERT_TRUE(std::filesystem::remove(m_File));
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(m_Unread, 0.0f, 0.0f), 0.0f);
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave());
}

// The terrain m_Terrain is in the subscene Village.scene. A save of the open scene writes the data files that the
// subscene's modifiers already name, and no entity of the subscene.
class TerrainHandZonesSubsceneTests : public TerrainHandZonesPrefabTests
{
protected:
    static constexpr float kExtent = 16.0f;
    // Past the edge of a modifier of kExtent, where one of the open scene grows to hold the brush.
    static constexpr float kPastEdgeX = 30.0f;

    void SetUp() override
    {
        TerrainHandZonesPrefabTests::SetUp();
        m_Scene = m_Folder / "Village.scene";
        // The line names an older path: the GUID finds the file.
        Components::SceneSubsceneInstance subscene{};
        std::strncpy(subscene.sourcePath, "Before/Village.scene", sizeof(subscene.sourcePath) - 1);
        std::strncpy(subscene.sourceGuid,
                     RegisterFile("Village.scene", "[scene name=\"Village\" version=1]\n").ToString().c_str(),
                     sizeof(subscene.sourceGuid) - 1);
        m_Root = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Root, subscene);
        m_World.AddComponentImmediate(m_Root, Components::MakeSceneEntityTag("village"));
        m_World.AddComponentImmediate(m_Terrain, Components::Parent{m_Root});
        AddToSubscene(m_Terrain);
        // The drawn terrain, where the brush tool looks for the next stroke's modifier before a pointer moves.
        Components::Terrain drawn = *m_World.GetComponent<Components::Terrain>(m_Terrain);
        drawn.TerrainDataGeneration = 1;
        m_World.AddComponentImmediate(m_Terrain, drawn);

        GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
        GameEngine::Editor::EditorSceneCommands::Get().SetOpenSceneHandler(
            [this](const std::filesystem::path& scene) { m_Opened = scene; });
    }

    void TearDown() override
    {
        GameEngine::Editor::EditorSceneCommands::Get().SetOpenSceneHandler(nullptr);
        TerrainHandZonesPrefabTests::TearDown();
    }

    // Gives `entity` an id of the subscene, as an object that came with it has.
    void AddToSubscene(ECS::EntityHandle entity)
    {
        m_World.AddComponentImmediate(entity, Components::MakeSceneEntityTag("village." + entity.ToString()));
    }

    // A Hand Sculpt of the open scene on `terrain`, kExtent around (centerX, 0, 0), that names `payload`.
    ECS::EntityHandle MakeOwnZone(ECS::EntityHandle terrain, const GUID& payload, float centerX = 0.0f)
    {
        return TerrainHandZones(m_World).Create(terrain, HandZoneKind::Sculpt, {centerX, 0.0f, kExtent, kExtent},
                                                Mathematics::WorldPosition{}, 0.0, payload, 0, {});
    }

    // MakeOwnZone on m_Terrain, as a modifier that came with the subscene.
    ECS::EntityHandle MakeZone(const GUID& payload, float centerX = 0.0f)
    {
        const ECS::EntityHandle zone = MakeOwnZone(m_Terrain, payload, centerX);
        AddToSubscene(zone);
        return zone;
    }

    // Where the brush tool says that a stroke at the origin goes.
    TerrainStrokeTarget TargetAtOrigin()
    {
        SceneViewController controller{nullptr, m_World};
        return TerrainBrushTool(controller).NextStrokeTarget();
    }

    // Flat data of a Hand Sculpt with the half-extent `extent`.
    static TerrainECS::TerrainZonePayload FlatData(float extent)
    {
        TerrainECS::TerrainZonePayload data;
        const uint32_t dim = TerrainECS::PayloadDimForExtent(extent, TerrainHandZones::Bound(kExtent));
        data.Allocate(TerrainECS::ZonePayloadFormat::SculptOffsetR32F, dim, dim);
        return data;
    }

    // The GUID of the project's file `fileName`, which holds FlatData(extent).
    GUID SavedData(float extent, const char* fileName = "Yard.tzone")
    {
        const TerrainECS::TerrainZonePayload data = FlatData(extent);
        const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(data);
        const GUID guid = RegisterFile(fileName, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        TerrainService::Get().SetZonePayload(guid, data);
        TerrainService::Get().MarkZonePayloadSaved(guid);
        return guid;
    }

    static void ExpectNoticeOpensTheSubscene()
    {
        EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(),
                  "This object is part of another scene, Village.scene. A save of the open scene does not keep a "
                  "change of it. Make it in Village.scene instead.");
        EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNoticeAction().Label, "Open Village.scene");
    }

    ECS::EntityHandle m_Root; // of the subscene
    std::filesystem::path m_Scene;
    std::filesystem::path m_Opened;
};

// A save of the open scene writes the sculpt of a subscene's planet only into the file that the subscene names.
TEST_F(TerrainHandZonesSubsceneTests, APlanetTakesAStrokeOnlyWhenItHasASculptFile)
{
    constexpr float kRadius = 2000.0f;
    Components::Terrain planet = *m_World.GetComponent<Components::Terrain>(m_Terrain);
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = kRadius;
    planet.SamplesPerMeter = 1.0f;
    m_World.AddComponentImmediate(m_Terrain, planet);
    SceneViewController controller{nullptr, m_World};
    TerrainBrushTool brush(controller);
    TerrainBrushTool::GetSettings() = TerrainBrushSettings{};
    const auto stroke = [&]
    {
        const Mathematics::WorldPosition top{0.0, kRadius, 0.0};
        const bool isOpen = brush.ApplyStrokePhase(TerrainStrokePhase::Begin, top, 0.0f);
        brush.ApplyStrokePhase(TerrainStrokePhase::Continue, top, 0.5f);
        brush.ApplyStrokePhase(TerrainStrokePhase::End, top, 0.0f);
        return isOpen;
    };
    const auto isSculpted = [this]
    {
        const TerrainService::PlanetPageOverlay* overlay = TerrainService::Get().FindPlanetPageOverlay(m_Terrain);
        return overlay && overlay->Layer && overlay->Layer->Bytes() > 0u;
    };

    EXPECT_FALSE(stroke());
    EXPECT_FALSE(isSculpted());
    ExpectNoticeOpensTheSubscene();
    EXPECT_EQ(brush.NextStrokeTarget().Surface, TerrainStrokeSurface::SubscenePlanet);

    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    planet.HeightLayerGuid.Set(RegisterFile("Village.gepage", ""));
    m_World.AddComponentImmediate(m_Terrain, planet);
    EXPECT_TRUE(stroke());
    EXPECT_TRUE(isSculpted());
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), "");
    EXPECT_EQ(brush.NextStrokeTarget().Surface, TerrainStrokeSurface::Planet);
}

TEST_F(TerrainHandZonesSubsceneTests, AFirstStrokeOnAModifierWithNoDataPaintsNothingAndThePressOffersToOpenTheScene)
{
    const ECS::EntityHandle zone = MakeZone(GUID::Null());

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{}, m_Settings, kDabSeconds));
    ExpectNoticeOpensTheSubscene();
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{1.0, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_FALSE(stroke.End(m_Settings)) << "a stroke that painted nothing was recorded";

    EXPECT_TRUE(PayloadGuidOf(zone).IsNull()) << "the stroke gave the modifier data that no scene file names";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt), std::vector<ECS::EntityHandle>{zone});
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);

    const std::function<void()>& open = GameEngine::Editor::TestStubs::LastSceneViewNoticeAction().OnInvoke;
    ASSERT_TRUE(open) << "the notice has no button";
    open();
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(m_Opened, m_Scene, ec)) << "the button opened " << m_Opened;
    EXPECT_EQ(m_Opened.filename(), m_Scene.filename()) << "the letter case of the registry";
}

TEST_F(TerrainHandZonesSubsceneTests, AStrokeOverTheEdgeOfAModifierPaintsInsideAndTheModifierDoesNotGrow)
{
    const ECS::EntityHandle zone = MakeZone(SavedData(kExtent));
    const auto component = *m_World.GetComponent<Components::TerrainSculptZone>(zone);
    const auto placed = *m_World.GetComponent<Components::Transform>(zone);
    const std::vector<float> flat = SculptHeights(zone);

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{}, m_Settings, kDabSeconds));
    EXPECT_TRUE(GameEngine::Editor::TestStubs::LastSceneViewNotice().empty()) << "a dab inside showed the notice";
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{kPastEdgeX, 0.0, 0.0}, m_Settings, kDabSeconds);
    ExpectNoticeOpensTheSubscene();
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{0.0, 0.0, 7.0}, m_Settings, kDabSeconds);
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{kPastEdgeX, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_TRUE(stroke.End(m_Settings)) << "a stroke that ends past the edge was not recorded";

    const auto& after = *m_World.GetComponent<Components::TerrainSculptZone>(zone);
    EXPECT_EQ(after.ExtentX, component.ExtentX) << "the modifier grew, and the subscene's file keeps the old size";
    EXPECT_EQ(after.ExtentZ, component.ExtentZ);
    EXPECT_EQ(m_World.GetComponent<Components::Transform>(zone)->Position.X, placed.Position.X);
    EXPECT_EQ(PayloadGuidOf(zone), component.PayloadRef.ToGuid());
    EXPECT_EQ(SculptHeights(zone).size(), flat.size());
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(zone, 0.0f, 0.0f), 0.0f);
    // Farther from the first dab than the brush's radius: only the dab back inside covers it.
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(zone, 0.0f, 12.0f), 0.0f) << "back inside, nothing was painted";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u) << "the stroke made a modifier past the edge";

    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(SculptHeights(zone), flat);
}

TEST_F(TerrainHandZonesSubsceneTests, AStrokeOnATerrainWithNoModifierMakesNoneAlsoWhenNewIsPicked)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_TRUE(Zones(m_Terrain, HandZoneKind::Sculpt).empty()) << "the stroke made a modifier that no save can keep";
    ExpectNoticeOpensTheSubscene();

    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    m_Settings.RequestNewZone();
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{}, m_Settings, kDabSeconds);
    stroke.End(m_Settings);
    EXPECT_TRUE(Zones(m_Terrain, HandZoneKind::Sculpt).empty());
    EXPECT_TRUE(m_Settings.IsNewZoneRequested()) << "a press that made no modifier used up New";
    ExpectNoticeOpensTheSubscene();
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

// A scene file holds an object of its own under an object of a subscene, so a save keeps each change of it.
TEST_F(TerrainHandZonesSubsceneTests, AModifierOfTheOpenSceneOnTheSubscenesTerrainTakesAStrokeAndGrows)
{
    const GUID shared = SavedData(kExtent);
    const ECS::EntityHandle inSubscene = MakeZone(shared);
    const ECS::EntityHandle own = MakeOwnZone(m_Terrain, shared);
    const std::vector<float> flat = SculptHeights(inSubscene);

    Stroke(m_Terrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(kPastEdgeX, 0.0f, 0.0f)}, {own});
    EXPECT_GT(m_World.GetComponent<Components::TerrainSculptZone>(own)->ExtentX, kExtent) << "cut at the edge";
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(own, 0.0f, 0.0f), 0.0f);
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(own, kPastEdgeX, 0.0f), 0.0f);
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), "");
    EXPECT_NE(PayloadGuidOf(own), shared);
    EXPECT_EQ(SculptHeights(inSubscene), flat) << "the stroke changed the subscene";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u);

    m_Undo.Undo();
    EXPECT_EQ(PayloadGuidOf(own), shared);
    EXPECT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(own)->ExtentX, kExtent);
}

// The other way round: a save writes the strokes into the file of the subscene, and no larger size.
TEST_F(TerrainHandZonesSubsceneTests, AModifierOfTheSubsceneThatMovedToATerrainOfTheOpenSceneDoesNotGrow)
{
    const ECS::EntityHandle moved = MakeZone(SavedData(kExtent));
    m_World.AddComponentImmediate(moved, Components::Parent{m_OtherTerrain});
    const std::vector<float> flat = SculptHeights(moved);

    Stroke(m_OtherTerrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(kPastEdgeX, 0.0f, 0.0f)},
           {moved});
    EXPECT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(moved)->ExtentX, kExtent);
    EXPECT_EQ(SculptHeights(moved).size(), flat.size());
    EXPECT_NE(SculptHeights(moved), flat) << "the stroke wrote nothing";
    EXPECT_EQ(Zones(m_OtherTerrain, HandZoneKind::Sculpt).size(), 2u) << "past the edge the stroke makes a modifier";
}

// A person can add a component to the root of a subscene, and a save writes none of it.
TEST_F(TerrainHandZonesSubsceneTests, ATerrainOnTheRootOfTheSubsceneTakesNoStrokeAndTheNoticeSaysWhy)
{
    m_World.AddComponentImmediate(m_Root, Components::Terrain{});
    StrokeAt(m_Root, 0.0f, 0.0f);
    EXPECT_TRUE(Zones(m_Root, HandZoneKind::Sculpt).empty()) << "a save does not keep the Terrain of the modifier";
    ExpectNoticeOpensTheSubscene();

    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    m_Settings.RequestNewZone();
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    EXPECT_FALSE(stroke.Begin(m_Root, {}, Mathematics::WorldPosition{}, m_Settings, kDabSeconds));
    ExpectNoticeOpensTheSubscene();
}

TEST_F(TerrainHandZonesSubsceneTests, AStrokeOnAPrefabInstancesModifierGivesTheInstanceNoDataOfItsOwn)
{
    const GUID data = SavedData(kZoneHalfExtent);
    m_Prefab = RegisterPrefab("Yard.prefab", data);
    const ECS::EntityHandle instance = Place(kFirstX);
    ASSERT_TRUE(instance.IsValid()) << "the prefab did not place";
    AddToSubscene(instance);
    ASSERT_EQ(PayloadGuidOf(instance), data);
    const std::vector<float> flat = SculptHeights(instance);

    StrokeAt(m_Terrain, kFirstX, 0.0f);
    EXPECT_EQ(PayloadGuidOf(instance), data) << "the instance names data that no scene file names";
    EXPECT_EQ(SculptHeights(instance), flat) << "the stroke wrote the prefab's data";
    ExpectNoticeOpensTheSubscene();
}

// An apply of overrides, and its undo, change the prefab in the world of the prefab library and not the open world.
TEST_F(TerrainHandZonesSubsceneTests, AStrokeAfterAChangeOfThePrefabFollowsThePrefabAsItIsNow)
{
    const GUID data = SavedData(kZoneHalfExtent);
    const GUID own = SavedData(kZoneHalfExtent, "Own.tzone");
    m_Prefab = RegisterPrefab("Yard.prefab", data);
    const ECS::EntityHandle instance = Place(kFirstX);
    ASSERT_TRUE(instance.IsValid()) << "the prefab did not place";
    AddToSubscene(instance);
    Components::TerrainSculptZone zone = *m_World.GetComponent<Components::TerrainSculptZone>(instance);
    zone.PayloadRef.Set(own);
    m_World.AddComponentImmediate(instance, zone);
    const std::vector<float> flat = SculptHeights(instance);
    HandZoneDab ring;
    ring.X = kFirstX;
    ring.Radius = 1.0f;
    const auto setInPrefab = [&](const GUID& payload)
    {
        ASSERT_EQ(TerrainHandZones(m_World).CanTake(m_Terrain, instance, ring), payload == own)
            << "the brush over the modifier";
        const Scene::PrefabTemplateEntity prefab = Scene::FindPrefabTemplateEntity(m_World, instance);
        ASSERT_NE(prefab.World, nullptr);
        const_cast<Components::TerrainSculptZone*>(
            prefab.World->GetComponent<Components::TerrainSculptZone>(prefab.Entity))->PayloadRef.Set(payload);
    };

    setInPrefab(own);
    StrokeAt(m_Terrain, kFirstX, 0.0f);
    EXPECT_EQ(PayloadGuidOf(instance), own) << "the instance names data that no scene file names";
    EXPECT_EQ(SculptHeights(instance), flat);
    ExpectNoticeOpensTheSubscene();

    setInPrefab(data);
    StrokeAt(m_Terrain, kFirstX, 0.0f);
    EXPECT_EQ(PayloadGuidOf(instance), own);
    EXPECT_NE(SculptHeights(instance), flat) << "the brush refused ground that a save keeps";
}

TEST_F(TerrainHandZonesSubsceneTests, AStrokeOnAModifierWhoseFileTheProjectDoesNotHavePaintsNothing)
{
    // A save writes this data to a new file with a new name, which only the open world holds.
    const GUID missing = GUID::Generate();
    TerrainService::Get().SetZonePayload(missing, FlatData(kExtent));
    const ECS::EntityHandle zone = MakeZone(missing);
    const std::vector<float> flat = SculptHeights(zone);

    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_EQ(SculptHeights(zone), flat);
    ExpectNoticeOpensTheSubscene();
}

TEST_F(TerrainHandZonesSubsceneTests, APinnedModifierPaintsInsideAndPastItsEdgeTheNoticeDoesNotOfferAuto)
{
    const ECS::EntityHandle zone = MakeZone(SavedData(kExtent));
    m_Settings.PinZone(zone, Run());

    Stroke(m_Terrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(kPastEdgeX, 0.0f, 0.0f)});
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(zone, 0.0f, 0.0f), 0.0f);
    EXPECT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX, kExtent);
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), zone);
    ExpectNoticeOpensTheSubscene();
}

TEST_F(TerrainHandZonesSubsceneTests, InsideAnotherModifierWithSavedStrokesThePinsNoticeOffersAuto)
{
    const ECS::EntityHandle pinned = MakeZone(SavedData(kExtent, "Pinned.tzone"), kOutOfReachX);
    const ECS::EntityHandle other = MakeZone(SavedData(kExtent, "Other.tzone"));
    const std::vector<float> flat = SculptHeights(other);
    m_Settings.PinZone(pinned, Run());
    EXPECT_EQ(TargetAtOrigin().Surface, TerrainStrokeSurface::HandZone) << "the bar says that nothing paints here";
    EXPECT_EQ(TargetAtOrigin().Zone, other);

    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{}, m_Settings, kDabSeconds));
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutsideAreaNotice(NameOf(pinned)));
    // Auto paints nothing past the edge of both, and the notice changes at once.
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{kPastEdgeX, 0.0, 0.0}, m_Settings, kDabSeconds);
    ExpectNoticeOpensTheSubscene();
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{}, m_Settings, kDabSeconds);
    EXPECT_FALSE(stroke.End(m_Settings));
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutsideAreaNotice(NameOf(pinned)));
    EXPECT_EQ(SculptHeights(other), flat) << "a pinned stroke painted another modifier";
}

TEST_F(TerrainHandZonesSubsceneTests, APinOnATerrainOfTheOpenSceneDoesNotOfferAutoWhereAutoPaintsNothing)
{
    StrokeAt(m_OtherTerrain, 0.0f, 0.0f);
    const std::vector<ECS::EntityHandle> zones = Zones(m_OtherTerrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 1u);
    m_Settings.PinZone(zones[0], Run());
    EXPECT_EQ(TargetAtOrigin().Surface, TerrainStrokeSurface::Subscene);

    StrokeAt(m_Terrain, 0.0f, 0.0f);
    ExpectNoticeOpensTheSubscene();
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), zones[0]);
}

// A duplicate names the samples of the original until one of the two takes a stroke.
TEST_F(TerrainHandZonesTests, AStrokeOnAModifierOrOnItsDuplicateKeepsTheSamplesOfTheOther)
{
    constexpr float kApart = 300.0f;
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle original = Zones(m_Terrain, HandZoneKind::Sculpt).at(0);
    const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(m_World, {original}).NewRoots.at(0);
    Components::Transform moved = *m_World.GetComponent<Components::Transform>(copy);
    moved.Translate(kApart, 0.0f, 0.0f);
    m_World.AddComponentImmediate(copy, moved);
    m_World.AddComponentImmediate(copy, Components::ComputeWorldPose(m_World, copy));
    const auto payloadOf = [this](ECS::EntityHandle zone)
    { return m_World.GetComponent<Components::TerrainSculptZone>(zone)->PayloadRef.ToGuid(); };
    const GUID shared = payloadOf(original);
    ASSERT_EQ(payloadOf(copy), shared);
    const std::vector<float> samples = SculptHeights(original);

    for (const bool onCopy : {false, true})
    {
        SCOPED_TRACE(onCopy ? "a stroke on the duplicate" : "a stroke on the original");
        const ECS::EntityHandle stroked = onCopy ? copy : original;
        const ECS::EntityHandle other = onCopy ? original : copy;
        StrokeAt(m_Terrain, onCopy ? kApart : 0.0f, 0.0f, {stroked});
        ASSERT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u) << "the stroke made a modifier";
        EXPECT_NE(SculptHeights(stroked), samples) << "the stroke wrote nothing";
        EXPECT_EQ(SculptHeights(other), samples) << "the stroke changed the other modifier";
        m_Undo.Undo();
        EXPECT_EQ(payloadOf(stroked), shared);
        EXPECT_EQ(SculptHeights(stroked), samples);
    }

    // The last zone that names a payload writes it in place.
    m_World.DestroyEntityImmediate(copy);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_EQ(payloadOf(original), shared);
}

// The size of a modifier is in its component, so samples of a larger area show squeezed in the other one.
TEST_F(TerrainHandZonesTests, AStrokeOverTheEdgeOfADuplicateLeavesTheOriginalAsItWas)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle original = Zones(m_Terrain, HandZoneKind::Sculpt).at(0);
    const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(m_World, {original}).NewRoots.at(0);
    m_World.AddComponentImmediate(copy, Components::ComputeWorldPose(m_World, copy));
    const float extent = m_World.GetComponent<Components::TerrainSculptZone>(original)->ExtentX;
    const std::vector<float> samples = SculptHeights(original);
    // One that is switched off is in the scene file too.
    m_World.AddComponentImmediate(original, ECS::Disabled{});

    Stroke(m_Terrain, {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(extent, 0.0f, 0.0f)}, {copy});

    EXPECT_GT(m_World.GetComponent<Components::TerrainSculptZone>(copy)->ExtentX, extent)
        << "the duplicate did not grow";
    EXPECT_EQ(m_World.GetComponent<Components::TerrainSculptZone>(original)->ExtentX, extent);
    EXPECT_EQ(SculptHeights(original).size(), samples.size()) << "the original shows the samples of a larger area";
    EXPECT_EQ(SculptHeights(original), samples);
}

// A save writes no reference of a subscene's modifier, so a stroke on it stays in the file that both name, and the
// modifier of the open scene takes a copy of the ground first.
TEST_F(TerrainHandZonesSubsceneTests, AStrokeOnASubscenesModifierOrOnItsCopyLeavesTheGroundOfTheOther)
{
    const GUID shared = SavedData(kExtent);
    const ECS::EntityHandle inSubscene = MakeZone(shared);
    const ECS::EntityHandle copy = MakeOwnZone(m_OtherTerrain, shared);
    const std::vector<float> flat = SculptHeights(inSubscene);

    StrokeAt(m_OtherTerrain, 0.0f, 0.0f, {copy});
    EXPECT_NE(PayloadGuidOf(copy), shared);
    EXPECT_NE(SculptHeights(copy), flat) << "the stroke wrote nothing";
    EXPECT_EQ(SculptHeights(inSubscene), flat);

    m_Undo.Undo();
    ASSERT_EQ(PayloadGuidOf(copy), shared);
    // One that is switched off is in the scene file too.
    const ECS::EntityHandle switchedOff = Editor::DuplicateEntitySubtreeRoots(m_World, {copy}).NewRoots.at(0);
    m_World.AddComponentImmediate(switchedOff, ECS::Disabled{});
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_EQ(PayloadGuidOf(inSubscene), shared) << "no save keeps the new reference";
    EXPECT_NE(SculptHeights(inSubscene), flat) << "the stroke wrote nothing";
    EXPECT_NE(PayloadGuidOf(copy), shared);
    EXPECT_EQ(PayloadGuidOf(switchedOff), PayloadGuidOf(copy)) << "the two modifiers have one copy";
    EXPECT_EQ(SculptHeights(copy), flat) << "the stroke changed the open scene";

    m_Undo.Undo();
    EXPECT_EQ(PayloadGuidOf(copy), shared) << "the undo of one stroke needs more than one step";
    EXPECT_EQ(PayloadGuidOf(switchedOff), shared);
    EXPECT_EQ(SculptHeights(inSubscene), flat);
}

TEST_F(TerrainHandZonesTests, AZoneGrownToItsBoundSavesAndLoads)
{
    // Dabs at the four corners of the bound: each dab's box with the padding reaches the bound's edge.
    const TerrainECS::ZoneAuthoringSettings defaults{};
    const float corner = defaults.MaxExtent - m_Settings.GetRadius() - defaults.Padding;
    Stroke(m_Terrain, {Mathematics::Vector3(-corner, 0.0f, -corner), Mathematics::Vector3(corner, 0.0f, -corner),
                       Mathematics::Vector3(-corner, 0.0f, corner), Mathematics::Vector3(corner, 0.0f, corner)});
    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 1u);
    const TerrainECS::TerrainZonePayload& payload = PayloadOf<Components::TerrainSculptZone>(zones[0]);
    const TerrainECS::ZoneAuthoringSettings bound = TerrainHandZones::Bound(m_Settings.GetRadius());
    EXPECT_EQ(payload.Width(), TerrainECS::PayloadDimForExtent(bound.MaxExtent, bound)) << "the zone is not at its bound";

    const std::vector<uint8> file = TerrainECS::EncodeZonePayload(payload);
    TerrainECS::TerrainZonePayload loaded;
    ASSERT_TRUE(TerrainECS::DecodeZonePayload(file.data(), file.size(), loaded));
    EXPECT_EQ(loaded.Width(), payload.Width());
    EXPECT_EQ(TerrainECS::EncodeZonePayload(loaded), file) << "the loaded zone holds other texels";

    const TerrainECS::ZoneAuthoringSettings widest = TerrainHandZones::Bound(TerrainBrushSettings::kMaxRadius);
    EXPECT_LE(TerrainECS::PayloadDimForExtent(widest.MaxExtent, widest), TerrainECS::kMaxZoneDimension)
        << "the widest brush makes a zone the payload loader refuses";
}

TEST_F(TerrainHandZonesTests, ANewZoneOnATurnedAndScaledTerrainStaysUnderItsStroke)
{
    constexpr float kTurnRadians = Mathematics::ToRadians(30.0f);
    const Components::Transform turned = Components::Transform::FromTRS(
        Mathematics::WorldPosition{50.0, 3.0, 20.0}, Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), kTurnRadians),
        Vector3(2.0f, 1.0f, 2.0f));
    m_World.AddComponentImmediate(m_Terrain, turned);
    Components::WorldTransform terrainWorld{};
    terrainWorld.Position = turned.Position;
    terrainWorld.Basis = turned.Basis;
    m_World.AddComponentImmediate(m_Terrain, terrainWorld);

    // A stroke that makes the zone, then one that grows it and moves its center.
    StrokeAt(m_Terrain, 100.0f, 50.0f);
    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 1u);
    ExpectWorldAlignedUnder(zones[0], terrainWorld);
    Stroke(m_Terrain, {Mathematics::Vector3(100.0f, 0.0f, 50.0f), Mathematics::Vector3(130.0f, 0.0f, 50.0f)});
    ASSERT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u);
    ExpectWorldAlignedUnder(zones[0], terrainWorld);
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(zones[0], 130.0f, 50.0f), 0.0f)
        << "the zone is not under the second dab";
}

TEST_F(TerrainHandZonesTests, ADabOnAZoneTurnedThirtyDegreesLandsWhereTheBakeSamplesTheZoneUnderTheDab)
{
    constexpr float kTurnRadians = Mathematics::ToRadians(30.0f);
    constexpr float kHalfExtent = 32.0f;
    const ZoneFootprint footprint{40.0f, 20.0f, kHalfExtent, kHalfExtent};
    const ECS::EntityHandle zone =
        TerrainHandZones(m_World).Create(m_Terrain, HandZoneKind::Sculpt, footprint, Mathematics::WorldPosition{}, 0.0,
                                         GUID::Generate(), 0, {});
    const Components::Transform turned = Components::Transform::FromTRS(
        Mathematics::WorldPosition{footprint.CenterX, 0.0, footprint.CenterZ},
        Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), kTurnRadians), Vector3(1.0f, 1.0f, 1.0f));
    m_World.AddComponentImmediate(zone, turned);
    Components::WorldTransform zoneWorld{};
    zoneWorld.Position = turned.Position;
    zoneWorld.Basis = turned.Basis;
    m_World.AddComponentImmediate(zone, zoneWorld);

    // A dab off the zone's center in both axes: a turn of the wrong sign writes it 18 m away.
    const Mathematics::Vector3 dab(56.0f, 0.0f, 28.0f);
    const std::vector<ECS::EntityHandle> selection{zone};
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, selection, Mathematics::WorldPosition::FromVector3(dab), m_Settings, kDabSeconds));
    stroke.End(m_Settings);
    ASSERT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt), std::vector<ECS::EntityHandle>{zone})
        << "the dab did not go into the turned zone";

    // The bake's sample: the turn from the zone's world basis, then the payload's UV over the turned rectangle.
    const Mathematics::Vector2 local = Mathematics::YawRotation::FromRadians(TerrainECS::ExtractYaw(zoneWorld))
                                           .ToLocal(dab.x - footprint.CenterX, dab.z - footprint.CenterZ);
    const float height = PayloadOf<Components::TerrainSculptZone>(zone).TexelView().SampleOffset(
        0.5f + 0.5f * local.x / kHalfExtent, 0.5f + 0.5f * local.y / kHalfExtent);
    EXPECT_NEAR(height, m_Settings.SculptHeight(kDabSeconds), 0.05f)
        << "the bake does not find the dab under the brush on a turned zone";
}

TEST_F(TerrainHandZonesTests, UndoOfTheStrokeThatMadeTheZoneRemovesItAndRedoPutsItBackUnderItsTerrain)
{
    TerrainService& service = TerrainService::Get();
    const GUID payload = GUID::Generate();
    TerrainHandZones zones(m_World);
    const ECS::EntityHandle zone =
        zones.Create(m_Terrain, HandZoneKind::Sculpt, kFootprint, Mathematics::WorldPosition{}, 0.0, payload, 0, {});
    Editor::GivePlacesToNewRows(m_World); // the editor does it once per frame
    ZoneStrokeState after;
    after.Sculpt = *m_World.GetComponent<Components::TerrainSculptZone>(zone);
    after.Transform = *m_World.GetComponent<Components::Transform>(zone);
    after.WorldTransform = *m_World.GetComponent<Components::WorldTransform>(zone);
    after.Name = *m_World.GetComponent<Components::Name>(zone);
    after.Parent = *m_World.GetComponent<Components::Parent>(zone);
    after.Order = *m_World.GetComponent<Components::HierarchyOrder>(zone);
    TerrainZoneStrokeCommand command(&m_World, &m_Notifications, &service, zone, payload, /*created=*/true,
                                     ZoneStrokeState{}, after);

    command.Undo();
    EXPECT_FALSE(m_World.IsValid(zone));
    EXPECT_TRUE(zones.ZonesOf(m_Terrain, HandZoneKind::Sculpt).empty()) << "the next stroke makes a new zone";

    command.Redo();
    ASSERT_TRUE(m_World.IsValid(zone));
    EXPECT_EQ(zones.ZonesOf(m_Terrain, HandZoneKind::Sculpt), std::vector<ECS::EntityHandle>{zone})
        << "the redo lost the zone's terrain";
}

TEST_F(TerrainHandZonesTests, AnUndoOfTheFirstStrokeOnAModifierWithNoDataLeavesTheModifierWithNoData)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const std::vector<ECS::EntityHandle> zones = Zones(m_Terrain, HandZoneKind::Sculpt);
    ASSERT_EQ(zones.size(), 1u);
    // A Hand Sculpt added in the Inspector names no data until its first stroke.
    Components::TerrainSculptZone noData = *m_World.GetComponent<Components::TerrainSculptZone>(zones[0]);
    noData.PayloadRef.Clear();
    m_World.AddComponentImmediate(zones[0], noData);

    StrokeAt(m_Terrain, 0.0f, 0.0f);
    ASSERT_FALSE(m_World.GetComponent<Components::TerrainSculptZone>(zones[0])->PayloadRef.IsNull())
        << "the stroke gave the modifier no data";
    m_Undo.Undo();
    EXPECT_TRUE(m_World.GetComponent<Components::TerrainSculptZone>(zones[0])->PayloadRef.IsNull())
        << "the undo left the modifier naming data that it did not name before the stroke";
}

TEST_F(TerrainHandZonesTests, AnUndoDuringAHeldStrokeUndoesThatStrokeAndEachStepThenRestoresItsZone)
{
    // Stroke A makes the zone.
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle zone = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    const std::vector<float> afterA = SculptHeights(zone);

    // Stroke B on the same zone, and an undo while the button is still down.
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{1.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{2.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    const std::vector<float> afterB = SculptHeights(zone);
    ASSERT_NE(afterB, afterA);
    EXPECT_TRUE(stroke.IsOpen());
    m_Undo.Undo();
    EXPECT_FALSE(stroke.IsOpen()) << "the undo did not close the held stroke";
    ASSERT_TRUE(m_World.IsValid(zone)) << "the undo during stroke B undid stroke A, which made the zone";
    EXPECT_EQ(SculptHeights(zone), afterA) << "the undo did not undo the held stroke";

    // The rest of the held stroke writes nothing, and its release records nothing.
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{3.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    EXPECT_FALSE(stroke.End(m_Settings)) << "the release after the undo recorded a second entry";
    EXPECT_EQ(SculptHeights(zone), afterA) << "a dab after the undo wrote the zone";
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    EXPECT_EQ(m_Undo.GetRedoCount(), 1u);

    // Each step of the history restores the zone of that step.
    m_Undo.Redo();
    EXPECT_EQ(SculptHeights(zone), afterB) << "the redo of stroke B";
    m_Undo.Undo();
    EXPECT_EQ(SculptHeights(zone), afterA) << "the undo of stroke B";
    m_Undo.Undo();
    EXPECT_FALSE(m_World.IsValid(zone)) << "the undo of stroke A did not remove the zone it made";
    m_Undo.Redo();
    ASSERT_TRUE(m_World.IsValid(zone));
    EXPECT_EQ(SculptHeights(zone), afterA) << "the redo of stroke A";
    m_Undo.Redo();
    EXPECT_EQ(SculptHeights(zone), afterB) << "the second redo of stroke B";
}

} // namespace
