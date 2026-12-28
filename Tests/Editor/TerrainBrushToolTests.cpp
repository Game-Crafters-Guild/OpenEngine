// The Terrain Brush tool: while it is the active tool it takes the keys its bar shows and nothing else, so a
// key it does not use reaches the Scene View's camera keys; a held brush dabs once a frame for the time held, at
// most a quarter second a dab, and never after the release; and the pointer path: the terrains the brush picks,
// where its ring shows, and where a drag lays its dabs.

#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "SceneView/SceneViewController.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Hierarchy.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Memory/AllocationCountScope.h"
#include "ScenePointerTestRay.h"
#include "SceneViewNoticeRecorder.h"
#include "TerrainECS/TerrainService.h"
#include "UnusedSceneViewController.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::Editor::SceneTools::GizmoCollector;
using GameEngine::Editor::SceneTools::HandZoneKind;
using GameEngine::Editor::SceneTools::HandZoneRect;
using GameEngine::Editor::SceneTools::ISceneTool;
using GameEngine::Editor::SceneTools::PointerButton;
using GameEngine::Editor::SceneTools::PointerPhase;
using GameEngine::Editor::SceneTools::SceneKeyEvent;
using GameEngine::Editor::SceneTools::ScenePointerEvent;
using GameEngine::Editor::SceneTools::SceneToolContext;
using GameEngine::Editor::SceneTools::TerrainBrushCursorGizmo;
using GameEngine::Editor::SceneTools::TerrainBrushPointerHold;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainBrushTool;
using GameEngine::Editor::SceneTools::TerrainHandZones;
using GameEngine::Editor::SceneTools::TerrainStrokeSurface;
using GameEngine::Editor::TestStubs::UnusedSceneViewController;
using GameEngine::TerrainECS::TerrainService;
using Clock = std::chrono::steady_clock;

SceneKeyEvent Press(int key)
{
    SceneKeyEvent event{};
    event.keyCode = static_cast<uint32_t>(key);
    event.pressed = true;
    return event;
}

// A flat terrain's side in meters, and the height the pointer's ray starts from.
constexpr float kTerrainSize = 64.0f;
constexpr float kEyeHeight = 50.0f;

// The brush tool of a Scene View over a world of flat terrains that the brush's pick hits: the terrain service holds
// their heights. The tests drive the tool as the view does: pointer events, then one OnFrame a frame.
class TerrainBrushPointerTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        TerrainBrushTool::GetSettings() = TerrainBrushSettings{};
        m_Brush.SetUndoRedoService(&m_Undo);
        m_Brush.OnActivated();
    }

    void TearDown() override
    {
        m_Brush.OnDeactivated();
        TerrainBrushTool::GetSettings() = TerrainBrushSettings{};
        TerrainService::Shutdown();
    }

    // A flat terrain of kTerrainSize meters centered at (centerX, 0, 0).
    ECS::EntityHandle MakeTerrain(float centerX)
    {
        TerrainService& service = TerrainService::Get();
        const TerrainECS::TerrainHandle handle = service.CreateTerrain(
            GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(kTerrainSize, kTerrainSize, 16.0f, 1.0f));
        Components::Terrain terrain{};
        terrain.SizeX = kTerrainSize;
        terrain.SizeZ = kTerrainSize;
        terrain.HeightScale = 16.0f;
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, terrain);
        Components::Transform local{};
        local.Position = Mathematics::WorldPosition{centerX, 0.0, 0.0};
        m_World.AddComponentImmediate(entity, local);
        Components::WorldTransform placed{};
        placed.Position = local.Position;
        m_World.AddComponentImmediate(entity, placed);
        return entity;
    }

    // A planet of `radius` meters centered at the origin. With no render services, the brush casts against its sphere.
    ECS::EntityHandle MakePlanet(float radius)
    {
        const ECS::EntityHandle entity = MakeTerrain(0.0f);
        Components::Terrain planet = *m_World.GetComponent<Components::Terrain>(entity);
        planet.Domain = Components::TerrainDomain::Spherical;
        planet.PlanetRadius = radius;
        m_World.AddComponentImmediate(entity, planet);
        return entity;
    }

    // A pointer event whose ray looks straight down at (x, 0, z), or straight up from there: a ray over no ground.
    static ScenePointerEvent Pointer(PointerPhase phase, float x, float z, bool overGround = true)
    {
        ScenePointerEvent event{};
        event.phase = phase;
        event.button = phase == PointerPhase::Move ? PointerButton::None : PointerButton::Left;
        Editor::TestStubs::SetTestPointerRay(event, Mathematics::Vector3(x, kEyeHeight, z),
                                             Mathematics::Vector3(0.0f, overGround ? -1.0f : 1.0f, 0.0f));
        return event;
    }

    // One editor frame, `frame` sixtieths of a second after the test's start.
    void Frame(int frame)
    {
        m_Brush.OnFrame(Clock::time_point{} +
                        std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(frame / 60.0)));
    }

    bool RingShows()
    {
        GizmoCollector collector;
        m_Brush.GatherGizmos(collector);
        return !collector.Empty() && static_cast<TerrainBrushCursorGizmo*>(collector.GetGizmos().front())->Active;
    }

    // The height that the Hand Sculpt zones of `terrain` add at the world point (x, 0, z).
    float HeightAt(ECS::EntityHandle terrain, float x, float z)
    {
        TerrainHandZones zones(m_World);
        float height = 0.0f;
        for (const ECS::EntityHandle zone : zones.ZonesOf(terrain, HandZoneKind::Sculpt))
        {
            HandZoneRect rect;
            if (!zones.ReadRect(zone, rect))
                continue;
            const float u = 0.5f + 0.5f * static_cast<float>(x - rect.CenterX) / rect.HalfX;
            const float v = 0.5f + 0.5f * static_cast<float>(z - rect.CenterZ) / rect.HalfZ;
            if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
                continue;
            const GUID payload = m_World.GetComponent<Components::TerrainSculptZone>(zone)->PayloadRef.ToGuid();
            if (const TerrainECS::TerrainZonePayload* texels = TerrainService::Get().GetZonePayload(payload))
                height += texels->TexelView().SampleOffset(u, v);
        }
        return height;
    }

    ECS::World m_World;
    SceneViewController m_Controller{nullptr, m_World};
    Editor::UndoRedoService m_Undo;
    TerrainBrushTool m_Brush{m_Controller};
};

// A tool whose gizmos are handles that move entities, as the transform tool's are.
class HandleTool final : public ISceneTool
{
public:
    const char* GetName() const override { return "HandleTool"; }
    void OnPointerEvent(const ScenePointerEvent&) override {}
    bool OnKeyEvent(const SceneKeyEvent&) override { return false; }
    void GatherGizmos(GizmoCollector& collector) override { collector.AddGizmo(&m_Handle); }

private:
    TerrainBrushCursorGizmo m_Handle;
};

} // namespace

TEST(TerrainBrushTool, TheBrushTakesItsBracketKeysAndLeavesTheOtherKeysAndChordsToTheView)
{
    TerrainBrushTool brush(UnusedSceneViewController());
    TerrainBrushSettings& settings = brush.GetSettings();
    settings.SetRadius(TerrainBrushSettings::kDefaultRadius);

    EXPECT_TRUE(brush.OnKeyEvent(Press(Input::kKeyCode_LeftBracket)));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius - TerrainBrushSettings::kRadiusStep);
    EXPECT_TRUE(brush.OnKeyEvent(Press(Input::kKeyCode_RightBracket)));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius);

    SceneKeyEvent chord = Press(Input::kKeyCode_LeftBracket);
    chord.ctrl = true;
    EXPECT_FALSE(brush.OnKeyEvent(chord)) << "the brush took Ctrl+[";
    SceneKeyEvent release = Press(Input::kKeyCode_LeftBracket);
    release.pressed = false;
    EXPECT_FALSE(brush.OnKeyEvent(release));
    EXPECT_FALSE(brush.OnKeyEvent(Press(Input::kKeyCode_F))) << "the brush took the view's frame key";
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius);
}

TEST(TerrainBrushPointerHold, AHeldBrushDabsOnceAFrameForTheTimeHeldWithAQuarterSecondCapAndNotAfterTheRelease)
{
    using Clock = std::chrono::steady_clock;
    using Seconds = std::chrono::duration<double>;
    const Clock::time_point start{};
    const auto at = [start](double seconds)
    { return start + std::chrono::duration_cast<Clock::duration>(Seconds(seconds)); };
    // Farther than every move of the test: a moved brush lays one dab a frame, at the latest point.
    constexpr float kSpacing = 10.0f;
    TerrainBrushPointerHold hold;
    std::vector<Editor::SceneTools::HeldDab> dabs;
    hold.FrameDabs(at(0.0), kSpacing, dabs);
    EXPECT_TRUE(dabs.empty()) << "a brush that is not held dabbed";

    hold.Press(Mathematics::WorldPosition{1.0, 0.0, 2.0}, {});
    hold.FrameDabs(at(0.0), kSpacing, dabs);
    EXPECT_TRUE(dabs.empty()) << "the press's frame starts the hold's time";
    // A brush held still for one second at 60 frames a second: one dab a frame, one second in all.
    float held = 0.0f;
    for (int frame = 1; frame <= 60; ++frame)
    {
        hold.FrameDabs(at(frame / 60.0), kSpacing, dabs);
        ASSERT_EQ(dabs.size(), 1u);
        held += dabs.front().Seconds;
    }
    EXPECT_NEAR(held, 1.0f, 1e-4f);
    EXPECT_NEAR(TerrainBrushSettings{}.SculptHeight(held), TerrainBrushSettings::kDefaultSculptStrength, 1e-3f);
    EXPECT_DOUBLE_EQ(dabs.front().Point.X, 1.0);

    // Three pointer moves in one frame, shorter than the spacing, make one dab, at the last point; a 2 s stall adds a
    // quarter second.
    hold.Move(Mathematics::WorldPosition{3.0, 0.0, 2.0}, {});
    hold.Move(Mathematics::WorldPosition{4.0, 0.0, 2.0}, {});
    hold.Move(Mathematics::WorldPosition{5.0, 0.0, 2.0}, {});
    hold.FrameDabs(at(3.0), kSpacing, dabs);
    ASSERT_EQ(dabs.size(), 1u);
    EXPECT_FLOAT_EQ(dabs.front().Seconds, TerrainBrushPointerHold::kMaxDabSeconds);
    EXPECT_DOUBLE_EQ(dabs.front().Point.X, 5.0);

    hold.Release();
    hold.FrameDabs(at(3.5), kSpacing, dabs);
    EXPECT_TRUE(dabs.empty()) << "a frame dabbed after the release";
}

TEST(TerrainBrushPointerHold, ADragOfOneFrameLaysItsDabsOneSpacingApartAndSharesTheFramesTimeAmongThem)
{
    constexpr float kSpacing = 2.0f;
    constexpr float kPathLength = 32.0f;
    const Clock::time_point start{};
    const Clock::time_point nextFrame =
        start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / 60.0));
    TerrainBrushPointerHold hold;
    std::vector<Editor::SceneTools::HeldDab> dabs;
    hold.Press(Mathematics::WorldPosition{}, {});
    hold.FrameDabs(start, kSpacing, dabs);
    hold.Move(Mathematics::WorldPosition{kPathLength, 0.0, 0.0}, {});
    hold.FrameDabs(nextFrame, kSpacing, dabs);

    ASSERT_EQ(dabs.size(), 16u);
    float seconds = 0.0f;
    for (std::size_t index = 0; index < dabs.size(); ++index)
    {
        EXPECT_NEAR(dabs[index].Point.X, kSpacing * static_cast<float>(index + 1), 1e-4);
        seconds += dabs[index].Seconds;
    }
    EXPECT_NEAR(seconds, std::chrono::duration<float>(nextFrame - start).count(), 1e-6f)
        << "the dabs of one frame held the brush longer than the frame";
}

TEST(TerrainBrushPointerHold, ADragOfMoreThanSixtyFourSpacingsInOneFrameLaysSixtyFourDabsAlongTheWholePath)
{
    constexpr std::size_t kMaxDabsPerFrame = 64;
    constexpr float kSpacing = 2.0f;
    constexpr float kPathLength = 200.0f; // 100 spacings
    TerrainBrushPointerHold hold;
    std::vector<Editor::SceneTools::HeldDab> dabs;
    hold.Press(Mathematics::WorldPosition{}, {});
    hold.FrameDabs(Clock::time_point{}, kSpacing, dabs);
    hold.Move(Mathematics::WorldPosition{kPathLength, 0.0, 0.0}, {});
    hold.FrameDabs(Clock::time_point{} + std::chrono::milliseconds(16), kSpacing, dabs);

    ASSERT_EQ(dabs.size(), kMaxDabsPerFrame);
    EXPECT_NEAR(dabs.front().Point.X, kPathLength / static_cast<float>(kMaxDabsPerFrame), 1e-3);
    EXPECT_NEAR(dabs.back().Point.X, kPathLength, 1e-3) << "the frame's dabs stop short of the path's end";
}

TEST_F(TerrainBrushPointerTests, ATerrainLockedInTheHierarchyShowsNoRingAndAPressThereWritesNoModifier)
{
    const ECS::EntityHandle terrain = MakeTerrain(0.0f);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f));
    ASSERT_TRUE(RingShows()) << "the brush does not pick the terrain while it is not locked";

    m_Controller.SetIsEntityPickable([terrain](ECS::EntityHandle entity) { return entity != terrain; });
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 1.0f, 0.0f));
    EXPECT_FALSE(RingShows()) << "the ring shows on a locked terrain";
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Down, 1.0f, 0.0f));
    for (int frame = 0; frame < 10; ++frame)
        Frame(frame);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Up, 1.0f, 0.0f));
    EXPECT_TRUE(TerrainHandZones(m_World).ZonesOf(terrain, HandZoneKind::Sculpt).empty())
        << "a press on a locked terrain made a modifier";
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

TEST_F(TerrainBrushPointerTests, TheRingIsDashedOnASubscenesTerrainThatKeepsNoStroke)
{
    const ECS::EntityHandle terrain = MakeTerrain(0.0f);
    const auto ringIsDashed = [this]
    {
        Frame(0);
        GizmoCollector collector;
        m_Brush.GatherGizmos(collector);
        return static_cast<const TerrainBrushCursorGizmo*>(collector.GetGizmos().front())->Dimmed;
    };
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f));
    ASSERT_TRUE(RingShows());
    EXPECT_FALSE(ringIsDashed()) << "the ring says that a press on a terrain of the open scene paints nothing";

    const ECS::EntityHandle root = m_World.CreateEntity();
    m_World.AddComponentImmediate(root, Components::SceneSubsceneInstance{});
    m_World.AddComponentImmediate(root, Components::MakeSceneEntityTag("village"));
    m_World.AddComponentImmediate(terrain, Components::Parent{root});
    m_World.AddComponentImmediate(terrain, Components::MakeSceneEntityTag("field"));
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 2.0f, 0.0f));
    EXPECT_FALSE(ringIsDashed()) << "a terrain of the open scene under the subscene keeps its strokes";

    m_World.AddComponentImmediate(terrain, Components::MakeSceneEntityTag("village.field"));
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 1.0f, 0.0f));
    EXPECT_TRUE(ringIsDashed()) << "the ring does not say that a press paints nothing";
    EXPECT_EQ(m_Brush.NextStrokeTarget().Surface, TerrainStrokeSurface::Subscene);

    Components::Terrain planet = *m_World.GetComponent<Components::Terrain>(terrain);
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = 20.0f;
    m_World.AddComponentImmediate(terrain, planet);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f));
    ASSERT_TRUE(RingShows());
    EXPECT_TRUE(ringIsDashed()) << "the planet has no sculpt file";
    m_World.AddComponentImmediate(terrain, Components::MakeSceneEntityTag("field"));
    EXPECT_FALSE(ringIsDashed()) << "a planet of the open scene";
}

TEST_F(TerrainBrushPointerTests, APressOnALockedTerrainShowsHowToUnlockItAndAPressOverNoGroundShowsNoNotice)
{
    const ECS::EntityHandle terrain = MakeTerrain(0.0f);
    m_Controller.SetIsEntityPickable([terrain](ECS::EntityHandle entity) { return entity != terrain; });
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Down, 0.0f, 0.0f));
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Up, 0.0f, 0.0f));
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "The terrain is locked. To paint it, unlock it in the Hierarchy.");

    Editor::TestStubs::SceneViewNoticeCount() = 0;
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Down, 0.0f, 0.0f, /*overGround=*/false));
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Up, 0.0f, 0.0f, /*overGround=*/false));
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u) << "a press over no ground said the terrain is locked";
}

TEST_F(TerrainBrushPointerTests, APlanetLockedInTheHierarchyShowsNoRingAndAnAutomatedStrokeFindsNoSurfaceThere)
{
    const ECS::EntityHandle planet = MakePlanet(20.0f);
    const Mathematics::WorldPosition overPlanet{0.0, kEyeHeight, 0.0};
    Mathematics::WorldPosition hit{};
    Mathematics::Vector3 normal{};
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f));
    ASSERT_TRUE(RingShows()) << "the brush does not pick the planet while it is not locked";
    ASSERT_TRUE(m_Brush.ProbeSurfaceAt(overPlanet, hit, normal));

    m_Controller.SetIsEntityPickable([planet](ECS::EntityHandle entity) { return entity != planet; });
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 1.0f, 0.0f));
    EXPECT_FALSE(RingShows()) << "the ring shows on a locked planet";
    EXPECT_FALSE(m_Brush.ProbeSurfaceAt(overPlanet, hit, normal)) << "an automated stroke found a locked planet";
}

TEST_F(TerrainBrushPointerTests, TheRingHidesOffTheViewAndOverNoGroundAndShowsAgainOnTheGround)
{
    MakeTerrain(0.0f);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f));
    ASSERT_TRUE(RingShows()) << "the ring does not show on the ground";

    m_Brush.OnPointerLeft();
    EXPECT_FALSE(RingShows()) << "the ring shows while the pointer is off the view or on a control over it";
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 1.0f, 0.0f));
    EXPECT_TRUE(RingShows()) << "the ring did not come back on the ground";
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 1.0f, 0.0f, /*overGround=*/false));
    EXPECT_FALSE(RingShows()) << "the ring shows over no ground";
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 2.0f, 0.0f));
    EXPECT_TRUE(RingShows()) << "the ring did not come back on the ground";
}

TEST_F(TerrainBrushPointerTests, TheRingDrawsWhileTheViewHidesItsTransformGizmosAndAToolsHandlesDoNot)
{
    MakeTerrain(0.0f);
    SceneToolContext tools;
    tools.SetActiveTool(&m_Brush);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f));
    GizmoCollector brushGizmos;
    tools.GatherGizmos(brushGizmos, /*transformGizmosShown=*/false);
    ASSERT_EQ(brushGizmos.GetGizmos().size(), 1u) << "the ring does not draw while the transform gizmos are hidden";
    EXPECT_TRUE(static_cast<TerrainBrushCursorGizmo*>(brushGizmos.GetGizmos().front())->Active);

    HandleTool handles;
    tools.SetActiveTool(&handles);
    GizmoCollector handleGizmos;
    tools.GatherGizmos(handleGizmos, /*transformGizmosShown=*/false);
    EXPECT_TRUE(handleGizmos.Empty()) << "a tool's handles draw while the transform gizmos are hidden";
    tools.GatherGizmos(handleGizmos, /*transformGizmosShown=*/true);
    EXPECT_FALSE(handleGizmos.Empty());
    tools.SetActiveTool(nullptr);
}

TEST_F(TerrainBrushPointerTests, ADragFartherThanTheDabSpacingInOneFrameLaysDabsAlongItsPath)
{
    const ECS::EntityHandle terrain = MakeTerrain(0.0f);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Down, -16.0f, 0.0f));
    Frame(0);
    // 32 m in one frame: two brush diameters.
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 16.0f, 0.0f));
    Frame(1);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Up, 16.0f, 0.0f));

    for (const float x : {-12.0f, -4.0f, 0.0f, 4.0f, 12.0f})
        EXPECT_GT(HeightAt(terrain, x, 0.0f), 0.0f) << "the drag laid no dab at x = " << x;

    // Dabs a quarter of the radius apart raise an even ridge: half a radius off the drag's line, no dip between dabs.
    constexpr float kOffLine = 0.5f * TerrainBrushSettings::kDefaultRadius;
    float lowest = HeightAt(terrain, -8.0f, kOffLine);
    float highest = lowest;
    for (float x = -8.0f; x <= 8.0f; x += 0.5f)
    {
        lowest = std::min(lowest, HeightAt(terrain, x, kOffLine));
        highest = std::max(highest, HeightAt(terrain, x, kOffLine));
    }
    EXPECT_GT(lowest, 0.95f * highest) << "the ridge dips between the dabs";
}

// The count covers the dabs between two gathers of the terrain modifier system: the test reads no texel while it
// counts. A gather marks the zone payload's chunk table shared, so the first dab after it copies the table and each
// chunk it touches.
TEST_F(TerrainBrushPointerTests, AWarmFastDragLaysItsDabsWithNoAllocationBetweenTwoGathers)
{
    // 32 m a frame, back and forth along one line: two brush diameters, 16 dabs a frame at the default radius.
    constexpr float kEnd = 16.0f;
    constexpr int kWarmFrames = 8;
    constexpr int kCountedFrames = 32;
    const ECS::EntityHandle terrain = MakeTerrain(0.0f);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Down, -kEnd, 0.0f));
    Frame(0);
    // The warm frames grow the stroke's zone over the whole line and the hold's storage to a frame's path. A read of
    // the texels holds them, so the next write copies the chunks it touches: the read comes before the last two warm
    // frames, which write every chunk of the line.
    float warmHeight = 0.0f;
    for (int frame = 1; frame <= kWarmFrames; ++frame)
    {
        if (frame == kWarmFrames - 1)
            warmHeight = HeightAt(terrain, 0.0f, 0.0f);
        m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, frame % 2 == 0 ? -kEnd : kEnd, 0.0f));
        Frame(frame);
    }

    Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (int frame = kWarmFrames + 1; frame <= kWarmFrames + kCountedFrames; ++frame)
    {
        m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, frame % 2 == 0 ? -kEnd : kEnd, 0.0f));
        Frame(frame);
    }
    const std::uint64_t counted = allocations.Count();
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Up, -kEnd, 0.0f));

    EXPECT_EQ(counted, 0u) << "a warm drag allocated while it laid its dabs between two gathers";
    EXPECT_GT(HeightAt(terrain, 0.0f, 0.0f), warmHeight) << "the counted frames laid no dab";
}

TEST_F(TerrainBrushPointerTests, APointerHeldOverNoGroundLaysNoDabAtTheLastGroundPoint)
{
    const ECS::EntityHandle terrain = MakeTerrain(0.0f);
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Down, 0.0f, 0.0f));
    Frame(0);
    Frame(1);
    const float heightOnGround = HeightAt(terrain, 0.0f, 0.0f);
    ASSERT_GT(heightOnGround, 0.0f) << "the held brush raised nothing on the ground";

    m_Brush.OnPointerEvent(Pointer(PointerPhase::Move, 0.0f, 0.0f, /*overGround=*/false));
    for (int frame = 2; frame < 30; ++frame)
        Frame(frame);
    EXPECT_EQ(HeightAt(terrain, 0.0f, 0.0f), heightOnGround)
        << "the brush kept raising the last ground point while the pointer was over no ground";
    m_Brush.OnPointerEvent(Pointer(PointerPhase::Up, 0.0f, 0.0f, /*overGround=*/false));
}
