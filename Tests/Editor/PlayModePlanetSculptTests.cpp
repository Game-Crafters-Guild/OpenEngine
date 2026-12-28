// A play session leaves the sculpt of a planet as it was. TerrainService holds the sculpt, not the world, so the world
// restore of Stop alone does not bring it back.

#include <gtest/gtest.h>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "CBTTerrainECS/Systems/CBTUpdateSystem.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/RenderServices.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PlayMode/PlayModeManager.h"
#include "SceneView/SceneViewController.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "TerrainECS/TerrainService.h"
#include "UndoRedo/UndoRedoService.h"

#include <array>

namespace GameEngine::Editor
{
namespace
{

using SceneTools::TerrainBrushSettings;
using SceneTools::TerrainBrushTool;
using SceneTools::TerrainStrokePhase;
using TerrainECS::TerrainService;

class PlayModePlanetSculptTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();

        // The brush writes to the drawn terrain, and only a terrain with data is drawn.
        const TerrainECS::TerrainHandle data = TerrainService::Get().CreateTerrain(
            GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(64.0f, 64.0f, 16.0f, 1.0f));
        Components::Terrain planet{};
        planet.TerrainDataHandle = data.Index;
        planet.TerrainDataGeneration = data.Generation;
        planet.Domain = Components::TerrainDomain::Spherical;
        planet.PlanetRadius = kPlanetRadius;
        planet.SamplesPerMeter = 1.0f;
        m_Planet = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Planet, planet);
        m_World.AddComponentImmediate(m_Planet, Components::Transform{});
        m_World.AddComponentImmediate(m_Planet, Components::WorldTransform{});

        TerrainBrushTool::GetSettings() = TerrainBrushSettings{};
        m_Brush.SetUndoRedoService(&m_History);
        m_Brush.OnActivated();
        m_PlayMode.SetWorld(&m_World);
        m_PlayMode.SetUndoRedo(&m_History);
        m_PlayMode.SetChangeNotifications(&m_Notifications);
    }

    void TearDown() override
    {
        m_Brush.OnDeactivated();
        TerrainBrushTool::GetSettings() = TerrainBrushSettings{};
        TerrainService::Shutdown();
        TerrainService::Initialize();
    }

    // Holds the brush for a quarter second on the north pole. The pointer of the Scene View and the debug stroke run the
    // same phases with the point that they pick.
    void StrokeThePole()
    {
        const Mathematics::WorldPosition pole{0.0, kPlanetRadius, 0.0};
        m_Brush.ApplyStrokePhase(TerrainStrokePhase::Begin, pole, 0.0f);
        m_Brush.ApplyStrokePhase(TerrainStrokePhase::Continue, pole, 0.25f);
        m_Brush.ApplyStrokePhase(TerrainStrokePhase::End, pole, 0.0f);
    }

    // The sculpt in meters at the center of each cube face; all zero without a sculpt.
    std::array<float32, PageStreaming::kPageStoreMaxFaces> FaceCenters() const
    {
        std::array<float32, PageStreaming::kPageStoreMaxFaces> meters{};
        const TerrainService::PlanetPageOverlay* overlay = TerrainService::Get().FindPlanetPageOverlay(m_Planet);
        if (!overlay || !overlay->Layer)
            return meters;
        const float64 center = 0.5 * (overlay->Layer->Levels()[0].SamplesX - 1u);
        for (uint8 face = 0; face < meters.size(); ++face)
            meters[face] = overlay->Layer->SampleLevel0(face, center, center);
        return meters;
    }

    bool NeedsSave() const
    {
        const auto* terrain = m_World.GetComponent<Components::Terrain>(m_Planet);
        const GUID layer = terrain ? terrain->HeightLayerGuid.ToGuid() : GUID::Null();
        return TerrainService::Get().PlanetHeightLayerNeedsSave(m_Planet, layer);
    }

    void StartPlay()
    {
        m_PlayMode.EnterPlayMode();
        ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    }

    static constexpr float32 kPlanetRadius = 500.0f;
    static constexpr std::array<float32, PageStreaming::kPageStoreMaxFaces> kNoSculpt{};

    ECS::World m_World;
    ECS::EntityHandle m_Planet;
    EditorChangeNotifications m_Notifications;
    UndoRedoService m_History;
    SceneViewController m_Controller{nullptr, m_World};
    TerrainBrushTool m_Brush{m_Controller};
    PlayModeManager m_PlayMode;
};

TEST_F(PlayModePlanetSculptTests, StopTakesBackAStrokeOfPlayAndKeepsTheOneBeforeIt)
{
    StrokeThePole();
    const auto authored = FaceCenters();
    ASSERT_NE(authored, kNoSculpt) << "the stroke does not reach the planet";
    StartPlay();
    StrokeThePole();
    ASSERT_NE(FaceCenters(), authored) << "the brush does not work in Play";

    m_PlayMode.ExitPlayMode();
    EXPECT_EQ(FaceCenters(), authored) << "the scene keeps the stroke of Play, and the next save writes it";
    EXPECT_TRUE(NeedsSave())
        << "the stroke before Play is not saved yet";
}

// The first stroke of a planet can come in Play. It reaches the scene only when the user keeps it in the change review.
TEST_F(PlayModePlanetSculptTests, AFirstStrokeInPlayReachesTheSceneOnlyWhenTheUserKeepsIt)
{
    StartPlay();
    StrokeThePole();
    const auto sculpted = FaceCenters();
    ASSERT_NE(sculpted, kNoSculpt) << "the brush does not work in Play";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::ChangeReview);
    EXPECT_EQ(FaceCenters(), kNoSculpt) << "the stroke is in the scene before the user keeps it";
    EXPECT_FALSE(NeedsSave())
        << "a scene with no change asks for a save";

    m_PlayMode.ApplyPendingChanges({});
    EXPECT_EQ(FaceCenters(), sculpted) << "the kept stroke is lost";
    EXPECT_TRUE(NeedsSave());
}

// The game puts another planet in the place of this one, so the active planet changes in Play and again after Stop.
TEST_F(PlayModePlanetSculptTests, StopBringsBackAnUnsavedSculptOfAPlanetThatTheGameReplaced)
{
    constexpr float32 kFrameSeconds = 1.0f / 60.0f;
    Engine::Renderer::RenderServices services;
    CBTTerrainECS::CBTUpdateSystem frame(&services);
    frame.Update(m_World, kFrameSeconds);
    StrokeThePole();
    const auto authored = FaceCenters();
    ASSERT_NE(authored, kNoSculpt);
    StartPlay();
    const Components::Terrain planet = *m_World.GetComponent<Components::Terrain>(m_Planet);
    m_World.DestroyEntityImmediate(m_Planet);
    m_World.AddComponentImmediate(m_World.CreateEntity(), planet);
    frame.Update(m_World, kFrameSeconds);

    m_PlayMode.ExitPlayMode();
    frame.Update(m_World, kFrameSeconds);
    EXPECT_EQ(FaceCenters(), authored) << "the stroke from before Play is lost";
    EXPECT_TRUE(NeedsSave());
}

// A sculpt that the user cleared has no layer, and the scene still has to save that.
TEST_F(PlayModePlanetSculptTests, AClearedSculptStillNeedsItsSaveWhenPlayDroppedThePlanet)
{
    StrokeThePole();
    TerrainService::Get().ClearPlanetPageLayer(m_Planet);
    ASSERT_TRUE(NeedsSave());
    StartPlay();
    TerrainService::Get().ResetPlanetSculpt();

    m_PlayMode.ExitPlayMode();
    EXPECT_TRUE(NeedsSave());
}

// The change review keeps strokes, not pages: two strokes on one page are two choices.
TEST_F(PlayModePlanetSculptTests, AKeptStrokeDoesNotBringBackTheOneThatWasNotKept)
{
    StrokeThePole();
    const auto authored = FaceCenters();
    StartPlay();
    StrokeThePole();
    const auto withOneStroke = FaceCenters();
    StrokeThePole();
    ASSERT_NE(FaceCenters(), withOneStroke);
    m_PlayMode.ExitPlayMode();

    m_PlayMode.ApplyPendingChanges({false, true});
    EXPECT_EQ(FaceCenters(), withOneStroke) << "the scene does not hold the kept stroke alone";
    m_History.Undo();
    EXPECT_EQ(FaceCenters(), authored) << "undo does not give back the sculpt from before Play";
}

TEST_F(PlayModePlanetSculptTests, AStrokeKeptAfterPlayDroppedThePlanetKeepsTheOneBeforePlay)
{
    StrokeThePole();
    const auto authored = FaceCenters();
    StartPlay();
    TerrainService::Get().ResetPlanetSculpt();
    StrokeThePole();
    ASSERT_EQ(FaceCenters(), authored) << "the stroke in Play is not the same stroke on no sculpt";
    m_PlayMode.ExitPlayMode();

    m_PlayMode.ApplyPendingChanges({});
    auto twoStrokes = authored;
    for (float32& meters : twoStrokes)
        meters *= 2.0f;
    EXPECT_EQ(FaceCenters(), twoStrokes) << "the stroke from before Play is lost";
    m_History.Undo();
    EXPECT_EQ(FaceCenters(), authored);
}

TEST_F(PlayModePlanetSculptTests, AKeptFirstStrokeReachesAPlanetThatPlayDropped)
{
    StartPlay();
    StrokeThePole();
    const auto sculpted = FaceCenters();
    TerrainService::Get().ResetPlanetSculpt();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::ChangeReview);

    m_PlayMode.ApplyPendingChanges({});
    EXPECT_EQ(FaceCenters(), sculpted) << "the kept stroke is lost";
}

// A new Terrain without a sculpt file took the place of the one whose saved sculpt is still in memory. The kept stroke
// goes onto the new Terrain, which has no sculpt.
TEST_F(PlayModePlanetSculptTests, AKeptStrokeDoesNotBringBackTheSculptOfAReplacedTerrain)
{
    StrokeThePole();
    const auto oneStroke = FaceCenters();
    auto& service = TerrainService::Get();
    service.MarkPlanetHeightLayerSaved(m_Planet, GUID::Generate(),
                                       service.FindPlanetPageOverlay(m_Planet)->SculptVersion);
    StartPlay();
    service.EnsurePlanetHeightLayerLoaded(m_Planet, "Planet", 0u, 1.0f, GUID::Null()); // a frame of Play
    ASSERT_EQ(FaceCenters(), kNoSculpt);
    StrokeThePole();
    m_PlayMode.ExitPlayMode();

    m_PlayMode.ApplyPendingChanges({});
    EXPECT_EQ(FaceCenters(), oneStroke) << "the kept stroke is on the sculpt of the old Terrain";
}

// The scene holds the entity, and it is no planet there: a sculpt for it would ask for a save that nothing can write.
TEST_F(PlayModePlanetSculptTests, AKeptStrokeIsNotForAnEntityThatIsAPlanetOnlyInPlay)
{
    const Components::Terrain planet = *m_World.GetComponent<Components::Terrain>(m_Planet);
    for (const bool flatTerrain : {false, true})
    {
        SCOPED_TRACE(flatTerrain ? "flat terrain" : "no terrain");
        m_World.RemoveComponentImmediate<Components::Terrain>(m_Planet);
        if (flatTerrain)
        {
            Components::Terrain flat = planet;
            flat.Domain = Components::TerrainDomain::Planar;
            m_World.AddComponentImmediate(m_Planet, flat);
        }
        StartPlay();
        m_World.AddComponentImmediate(m_Planet, planet);
        StrokeThePole();
        ASSERT_NE(FaceCenters(), kNoSculpt);
        m_PlayMode.ExitPlayMode();

        m_PlayMode.ApplyPendingChanges({});
        EXPECT_FALSE(NeedsSave());
    }
}

// A shortcut or the game can stop Play while the brush is held.
TEST_F(PlayModePlanetSculptTests, AStrokeHeldAtStopEndsInTheChangeReview)
{
    const Mathematics::WorldPosition pole{0.0, kPlanetRadius, 0.0};
    StartPlay();
    m_Brush.ApplyStrokePhase(TerrainStrokePhase::Begin, pole, 0.0f);
    m_Brush.ApplyStrokePhase(TerrainStrokePhase::Continue, pole, 0.25f);
    const auto sculpted = FaceCenters();
    ASSERT_NE(sculpted, kNoSculpt);

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::ChangeReview) << "the held stroke is lost";
    EXPECT_EQ(FaceCenters(), kNoSculpt);
    m_PlayMode.ApplyPendingChanges({});
    EXPECT_EQ(FaceCenters(), sculpted);
}

TEST_F(PlayModePlanetSculptTests, ASculptThatPlayDidNotChangeRewritesNoPage)
{
    StrokeThePole();
    ASSERT_NE(FaceCenters(), kNoSculpt);
    const uint64 version = TerrainService::Get().PlanetLayerVersion();
    const PageStreaming::HeightPageLayer* layer = TerrainService::Get().FindPlanetPageOverlay(m_Planet)->Layer.get();
    StartPlay();
    EXPECT_EQ(TerrainService::Get().FindPlanetPageOverlay(m_Planet)->Layer.get(), layer)
        << "Play start copies the sculpt";
    m_PlayMode.ExitPlayMode();
    EXPECT_EQ(TerrainService::Get().PlanetLayerVersion(), version);
    EXPECT_EQ(TerrainService::Get().FindPlanetPageOverlay(m_Planet)->Layer.get(), layer);
}

} // namespace
} // namespace GameEngine::Editor
