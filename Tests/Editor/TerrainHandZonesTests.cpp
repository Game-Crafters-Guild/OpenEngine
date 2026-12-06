// The Terrain Brush's hand zones: which zone takes each dab, the bound and the next zone, the selected zone, a pinned
// zone and a stroke out of its reach, turned zones and terrains under the stroke, a zone at its bound saved and loaded,
// and the undo of a stroke that made a zone.

#include "../TerrainZoneTexelTestAccess.h"
#include "SceneViewNoticeRecorder.h"
#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainBrush/TerrainHandZoneStroke.h"
#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "Terrain/TerrainBrush/TerrainZoneStrokeCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "EditorChangeNotifications.h"
#include "AssetCore/GUID.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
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
#include <string>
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
using GameEngine::Editor::SceneTools::TerrainBrushMode;
using GameEngine::Editor::SceneTools::TerrainBrushPointerHold;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainBrushTool;
using GameEngine::Editor::SceneTools::TerrainHandZones;
using GameEngine::Editor::SceneTools::TerrainHandZoneStroke;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::ZoneFootprint;

constexpr ZoneFootprint kFootprint{10.0f, -4.0f, 12.0f, 12.0f};
constexpr uint32_t kDirt = 2;
constexpr uint32_t kGrass = 0;
// A brush held for this long at each dab of a test stroke: a quarter of the strength in meters.
constexpr float kDabSeconds = 0.25f;
// Far past the reach of a zone that a stroke at the origin made: the zone cannot grow this far inside its bound.
constexpr float kOutOfReachX = 200.0f;

class TerrainHandZonesTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        m_World.Clear();
        m_Terrain = MakeTerrain();
        m_OtherTerrain = MakeTerrain();
        m_Settings = TerrainBrushSettings{};
    }

    void TearDown() override
    {
        m_Settings = TerrainBrushSettings{};
        TerrainService::Shutdown();
    }

    ECS::EntityHandle MakeTerrain()
    {
        const ECS::EntityHandle terrain = m_World.CreateEntity();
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

    // The Scene View notice of a stroke out of the reach of the pinned zone `name`.
    static std::string OutOfReachNotice(const std::string& name)
    {
        return name + " is out of reach here. The brush paints nothing here, and the pin stays.";
    }

    template <typename Zone>
    const TerrainECS::TerrainZonePayload& PayloadOf(ECS::EntityHandle zone)
    {
        const TerrainECS::TerrainZonePayload* payload =
            TerrainService::Get().GetZonePayload(m_World.GetComponent<Zone>(zone)->PayloadRef.ToGuid());
        EXPECT_NE(payload, nullptr);
        return *payload;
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
    // The brush tool's settings: the out-of-reach notice's Use Auto ends their pin. Reset before and after each test.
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
    EXPECT_EQ(TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(farZones[0])),
              TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(nearZones[0])))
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

TEST_F(TerrainHandZonesTests, ABrushHeldStillForOneSecondRaisesItsZoneAtTheCenterByTheStrength)
{
    // The tool's pointer path: the press opens the stroke with no height, then each frame of the hold dabs.
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start{};
    const Mathematics::Vector3 center(6.0f, 0.0f, -2.0f);
    TerrainBrushPointerHold hold;
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition::FromVector3(center), m_Settings, 0.0f));
    hold.Press(Mathematics::WorldPosition::FromVector3(center));
    Mathematics::WorldPosition point;
    float seconds = 0.0f;
    EXPECT_FALSE(hold.FrameDab(start, point, seconds));
    for (int frame = 1; frame <= 60; ++frame)
    {
        const auto now = start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(frame / 60.0));
        ASSERT_TRUE(hold.FrameDab(now, point, seconds));
        stroke.Dab(m_Terrain, point, m_Settings, seconds);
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
    EXPECT_EQ(notice, OutOfReachNotice("Hand Sculpt"));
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
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutOfReachNotice("Hand Sculpt"));
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNoticeAction().Label, "Use Auto");
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNoticeAction().Tooltip,
              "End the pin. Strokes go where Auto picks.");
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore) << "a stroke that painted nothing made an undo entry";

    // A press out of reach, then a drag to a point in reach that no earlier dab covered.
    Stroke(m_Terrain, {Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f), Mathematics::Vector3(10.0f, 0.0f, 0.0f)});
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u);
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(pinned, 10.0f, 0.0f), 0.0f)
        << "a drag from a press out of reach did not paint the pin when it came into reach";
    EXPECT_EQ(m_Undo.GetUndoCount(), undoBefore + 1u) << "the stroke that painted is not one undo entry";
}

TEST_F(TerrainHandZonesTests, UseAutoInTheOutOfReachNoticeEndsThePinAndTheNextStrokeGoesWhereAutoPicks)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    StrokeAt(m_Terrain, kOutOfReachX, 0.0f);
    const GameEngine::Editor::TestStubs::RecordedNoticeAction useAuto =
        GameEngine::Editor::TestStubs::LastSceneViewNoticeAction();
    ASSERT_TRUE(useAuto.OnInvoke) << "the out-of-reach notice has no Use Auto button";
    const std::vector<float> heightsBefore =
        TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(pinned));

    useAuto.OnInvoke();
    EXPECT_FALSE(m_Settings.HasPin()) << "Use Auto did not end the pin";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u) << "Use Auto made a modifier";
    EXPECT_EQ(TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(pinned)), heightsBefore)
        << "Use Auto painted the dabs the stroke missed";
    StrokeAt(m_Terrain, kOutOfReachX, 0.0f);
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 2u) << "the stroke after Use Auto did not go by Auto";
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
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutOfReachNotice(NameOf(zone)));
    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), zone);
}

TEST_F(TerrainHandZonesTests, APinnedStrokeThatCrossesOntoAnotherTerrainWritesNothingThereAndKeepsThePin)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    const ECS::EntityHandle pinned = Zones(m_Terrain, HandZoneKind::Sculpt).front();
    m_Settings.PinZone(pinned, Run());
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    const HandZoneDab ring;

    // Each frame the brush tool keeps the pin to the terrain under the pointer, then dabs where the pointer is.
    TerrainHandZoneStroke stroke(m_World, TerrainService::Get(), &m_Undo, &m_Notifications);
    ASSERT_TRUE(stroke.Begin(m_Terrain, {}, Mathematics::WorldPosition{0.0f, 0.0, 0.0}, m_Settings, kDabSeconds));
    TerrainHandZoneStroke::KeepPinToTerrain(m_World, &stroke, m_OtherTerrain, ring, m_Settings);
    // In the pin's reach, but on the other terrain.
    stroke.Dab(m_OtherTerrain, Mathematics::WorldPosition{10.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    TerrainHandZoneStroke::KeepPinToTerrain(m_World, &stroke, m_Terrain, ring, m_Settings);
    stroke.Dab(m_Terrain, Mathematics::WorldPosition{-10.0f, 0.0, 0.0}, m_Settings, kDabSeconds);
    stroke.End(m_Settings);

    EXPECT_EQ(m_Settings.GetPinnedZone(Run()), pinned) << "the pin ended while the stroke was on another terrain";
    EXPECT_TRUE(Zones(m_OtherTerrain, HandZoneKind::Sculpt).empty()) << "the stroke made a modifier on that terrain";
    EXPECT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).size(), 1u);
    EXPECT_EQ(PayloadAt<Components::TerrainSculptZone>(pinned, 10.0f, 0.0f), 0.0f)
        << "the dab on the other terrain was painted";
    EXPECT_GT(PayloadAt<Components::TerrainSculptZone>(pinned, -10.0f, 0.0f), 0.0f)
        << "back on its terrain the stroke did not paint the pin";
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutOfReachNotice("Hand Sculpt"));

    // With no stroke held, the brush over another terrain ends the pin.
    TerrainHandZoneStroke::KeepPinToTerrain(m_World, nullptr, m_OtherTerrain, ring, m_Settings);
    EXPECT_FALSE(m_Settings.HasPin());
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
    EXPECT_EQ(GameEngine::Editor::TestStubs::LastSceneViewNotice(), OutOfReachNotice("Hand Paint (Dirt)"));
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
    const std::vector<float> before = TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(pinned));

    Stroke(m_Terrain, {Mathematics::Vector3(kOutOfReachX, 0.0f, 0.0f), Mathematics::Vector3(-5.0f, 0.0f, 0.0f),
                       Mathematics::Vector3(-8.0f, 0.0f, 0.0f)});
    const std::vector<float> painted = TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(pinned));
    ASSERT_NE(painted, before) << "the drag into reach painted nothing";

    m_Undo.Undo();
    EXPECT_EQ(TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(pinned)), before)
        << "the undo did not put the pinned modifier's heights back";
    m_Undo.Redo();
    EXPECT_EQ(TestZoneTexels::Rows<float>(PayloadOf<Components::TerrainSculptZone>(pinned)), painted)
        << "the redo did not paint the heights again";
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
    m_Terrain = MakeTerrain();
    m_OtherTerrain = MakeTerrain();
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    ASSERT_NE(Run(), oldRun) << "the clear did not start a new handle run";
    ASSERT_EQ(Zones(m_Terrain, HandZoneKind::Sculpt).front(), oldZone) << "no handle of the new run names the old zone";

    m_Settings.PinZone(oldZone, oldRun);
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    EXPECT_FALSE(m_Settings.HasPin()) << "a pin from before the scene load outlived a press in the new scene";
}

TEST_F(TerrainHandZonesTests, APressEndsAPinWhoseZoneIsGoneOrOnAnotherTerrain)
{
    StrokeAt(m_Terrain, 0.0f, 0.0f);
    StrokeAt(m_OtherTerrain, 0.0f, 0.0f);
    const ECS::EntityHandle zone = Zones(m_Terrain, HandZoneKind::Sculpt).front();

    m_Settings.PinZone(Zones(m_OtherTerrain, HandZoneKind::Sculpt).front(), Run());
    StrokeAt(m_Terrain, 1.0f, 0.0f);
    EXPECT_FALSE(m_Settings.HasPin()) << "a pin of another terrain outlived a press here";

    m_Settings.PinZone(zone, Run());
    m_World.DestroyEntityImmediate(zone);
    StrokeAt(m_Terrain, 1.0f, 0.0f);
    EXPECT_FALSE(m_Settings.HasPin()) << "the pin of a deleted zone outlived a press";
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

} // namespace
