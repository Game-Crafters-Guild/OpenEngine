#pragma once

// A world with the recipe controllers over a headless device, and a streamed terrain under recipes that stand on it.
// Shared by the tests of the build states and of the wakes.

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Vector3.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/PageSampleRect.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PagedTiledTerrain.h"
#include "Scripting/ScriptsConfig.h"
#include "SharedHeadlessDevice.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeControllers.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine::SplineRecipes
{

using Mathematics::Vector3;

inline constexpr float32 kFrameSeconds = 0.3f;

class SplineRecipeBuildStateTests : public ::testing::Test
{
protected:
    // The builds load their materials through the engine's asset manager.
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAsyncHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scriptsConfig);
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    void SetUp() override
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device available";
        ASSERT_TRUE(m_RenderServices.Initialize(device));
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        m_OwnsTerrain = !TerrainECS::TerrainService::IsInitialized();
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Initialize();
    }

    void TearDown() override
    {
        ExpectNoMissedWake();
        m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Shutdown();
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    // One round of the audit: whatever the test changed, a signal told the recipe that reads it.
    void ExpectNoMissedWake()
    {
        if (!m_RenderServices.GetDevice() || m_ExpectsMissedWakes)
            return;
        for (size_t i = m_Controllers.AuditRound(); i > 0u; --i)
            Update();
        EXPECT_EQ(m_Controllers.WakeCounts().Missed, 0u) << "an input changed and woke no recipe";
    }

    // A straight spline entity along `pointCount` points 12 m apart, with no recipe yet.
    ECS::EntityHandle CreateSplineEntity(uint32 pointCount)
    {
        std::vector<Vector3> points;
        for (uint32 i = 0; i < pointCount; ++i)
            points.emplace_back(-6.0f + 12.0f * static_cast<float32>(i), 0.0f, 0.5f);
        return CreateSplineEntityAlong(points);
    }

    // A spline entity with straight segments between `points`, with no recipe yet.
    ECS::EntityHandle CreateSplineEntityAlong(std::span<const Vector3> points)
    {
        auto& splines = SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(Spline::SplineType::Linear, false);
        auto* data = splines.GetSplineData(handle);
        for (const Vector3& point : points)
            data->AddPoint(point, 1.0f);
        splines.RebuildCache(handle);

        const ECS::EntityHandle entity = m_World.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        m_World.AddComponentImmediate(entity, spline);
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    // A straight extrude recipe with the recipe's defaults, along `pointCount` points 12 m apart.
    ECS::EntityHandle CreateExtrude(uint32 pointCount)
    {
        const ECS::EntityHandle entity = CreateSplineEntity(pointCount);
        m_World.AddComponentImmediate(entity, Components::SplineExtrude{});
        return entity;
    }

    // A fence of one Span part with `mesh`, on two points, that does not conform: it needs no ground.
    ECS::EntityHandle CreateFence(const GUID& mesh)
    {
        const ECS::EntityHandle entity = CreateSplineEntity(2);
        Components::SplineFence fence{};
        fence.Parts[0].Mesh.Set(mesh);
        fence.ConformMode = Components::SplinePlacementConform::None;
        m_World.AddComponentImmediate(entity, fence);
        return entity;
    }

    // A resident model of one cube mesh with `halfExtent`. The fixture's teardown leaves it registered: each test makes
    // its own GUIDs.
    static GUID RegisterCubeModel(float32 halfExtent, const GUID& guid = GUID::Generate())
    {
        auto model = std::make_shared<ModelAsset>(guid, "cube.fbx");
        Vector<Mesh> meshes;
        meshes.push_back(Engine::Renderer::PrimitiveGenerator::GenerateCube(halfExtent));
        model->SetMeshesForTest(std::move(meshes));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(guid, model);
        return guid;
    }

    // Runs the controllers until `recipe` is Built, at most `maxUpdates` times.
    void UpdateUntilBuilt(ECS::EntityHandle recipe, uint32 maxUpdates)
    {
        for (uint32 i = 0; i < maxUpdates && StateOf(recipe) != BuildState::Built; ++i)
            Update();
    }

    void Update(float32 seconds = kFrameSeconds)
    {
        m_Controllers.Update(m_World, &m_RenderServices, nullptr, seconds);
        m_World.ProcessCommands();
    }

    // A terrain whose data is not loaded, centered at `center` with the default size.
    ECS::EntityHandle CreateUnloadedTerrain(const Vector3& center)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, Components::Terrain{});
        Components::WorldTransform transform{};
        transform.Position = Mathematics::WorldPosition::FromVector3(center);
        m_World.AddComponentImmediate(entity, transform);
        return entity;
    }

    // A mesh entity at `position` whose model is not loaded.
    ECS::EntityHandle CreateUnloadedModel(const Vector3& position, const GUID& model)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(model);
        m_World.AddComponentImmediate(entity, renderer);
        Components::WorldTransform transform{};
        transform.Position = Mathematics::WorldPosition::FromVector3(position);
        m_World.AddComponentImmediate(entity, transform);
        return entity;
    }

    uint32 ChunkCount()
    {
        uint32 count = 0;
        m_World.Query<ECS::Read<Components::RuntimeOnlyEntity>>().Each(
            [&](ECS::EntityHandle, const Components::RuntimeOnlyEntity&) { ++count; });
        return count;
    }

    float32 ChunkTop(ECS::EntityHandle chunk)
    {
        const Mathematics::BoundingBox& box = m_World.GetComponent<Components::LocalBounds>(chunk)->Box;
        return box.center.y + box.halfExtents.y;
    }

    BuildState StateOf(ECS::EntityHandle recipe)
    {
        return m_Controllers.BuildStates().StateOf(m_World, recipe).State;
    }

    ECS::World m_World;
    Engine::Renderer::RenderServices m_RenderServices;
    RecipeControllers m_Controllers{m_RenderServices.GetMeshGPURegistry()};
    bool m_OwnsSplines = false;
    bool m_OwnsTerrain = false;
    // The test changes an input behind the signals on purpose.
    bool m_ExpectsMissedWakes = false;
};

// The recipes that stand on the ground their conform rays read.
enum class GroundedRecipe
{
    Extrude,
    Fence,
    Placement,
    Wall
};

inline std::string GroundedRecipeNameOf(GroundedRecipe recipe)
{
    switch (recipe)
    {
    case GroundedRecipe::Extrude:
        return "Extrude";
    case GroundedRecipe::Fence:
        return "Fence";
    case GroundedRecipe::Placement:
        return "Placement";
    case GroundedRecipe::Wall:
        return "Wall";
    }
    return "Unknown";
}

// A 2048 x 1024 m tiled terrain with its corner at the origin, whose height pages stream as the test moves its
// camera, under 12 m recipes. By default a recipe runs along X around (kRunX, kRunZ).
class StreamedGroundFixture : public SplineRecipeBuildStateTests
{
protected:
    static constexpr float32 kRunX = 1500.0f;
    static constexpr float32 kRunZ = 300.0f;
    static constexpr float32 kTerrainEdgeX = 2048.0f;
    // Far enough that no page of the camera's CPU window is under the run.
    static constexpr float32 kFarCameraX = kRunX - 1000.0f;
    static constexpr float32 kHeightScale = 4.0f;
    static constexpr float32 kRaiseMeters = 2.0f;

    void CreateStreamedTerrain()
    {
        m_Paged = TerrainECS::Test::CreatePagedTiledTerrain(TerrainECS::TerrainService::Get(), kTerrainEdgeX, 1024.0f,
                                                            kHeightScale);
        m_Paged.Request.GpuPages = false; // only the CPU windows want level 0
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, m_Paged.Component);
        Components::WorldTransform transform{};
        transform.Position.X = m_Paged.Component.SizeX * 0.5f;
        transform.Position.Z = m_Paged.Component.SizeZ * 0.5f;
        m_World.AddComponentImmediate(entity, transform);
    }

    // Streams the pages with the camera at `cameraX`, until the page under the camera lands.
    bool StreamWithCameraAt(float32 cameraX)
    {
        return TerrainECS::Test::StreamPagesUntilTheCameraPageLands(TerrainECS::TerrainService::Get(), m_Paged,
                                                                    Vector3(cameraX, 50.0f, kRunZ));
    }

    // One frame of the height pages with the camera far from the run: it starts the loads that the recipes asked for,
    // lands those that are done, and gives the workers time. Nothing without a streamed terrain.
    void StreamOneFrame()
    {
        if (!m_Paged.Request.Source.Generated)
            return;
        TerrainECS::Test::StreamOneFrame(TerrainECS::TerrainService::Get(), m_Paged, Vector3(kFarCameraX, 50.0f, kRunZ),
                                         ++m_StreamedFrame);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Updates until `recipe` is built. The heights that it asks for stream between the updates.
    void StreamUntilBuilt(ECS::EntityHandle recipe)
    {
        constexpr uint32 kMostFrames = 2000;
        for (uint32 frame = 0; frame < kMostFrames; ++frame)
        {
            Update();
            if (StateOf(recipe) == BuildState::Built)
                return;
            StreamOneFrame();
        }
        ADD_FAILURE() << "the recipe is not built after " << kMostFrames << " frames";
    }

    // Whether the finest page over (x, z) is on the CPU.
    bool IsFinestPageLoadedAt(float32 x, float32 z)
    {
        const Mathematics::WorldPosition point{x, 0.0, z};
        TerrainECS::SurfaceHeightSample sample;
        return TerrainECS::ResolveSurfaceHeightQuery(m_World, point)
            .SampleHeight(point, TerrainECS::SurfaceHeightPolicy::RequireFinest, sample);
    }

    // Raises the ground by kRaiseMeters with an edit of `rect`, in level-0 samples: 1 m apart, from the origin.
    bool RaiseGround(const PageStreaming::PageSampleRect& rect)
    {
        TerrainECS::PagedTerrainRequest& request = m_Paged.Request;
        auto layer = std::make_shared<PageStreaming::HeightPageLayer>(
            1u, PageStreaming::BuildPageStoreLevels(request.Shape.SamplesX, request.Shape.SamplesZ));
        layer->WriteLevel0(0, rect, std::vector<float32>(static_cast<size_t>(rect.Width()) * rect.Height(),
                                                         kRaiseMeters / kHeightScale));
        request.Overlay = std::move(layer);
        request.OverlayChanged = rect;
        request.OverlayChangedSince = request.OverlayVersion;
        ++request.OverlayVersion;
        return StreamWithCameraAt(kFarCameraX);
    }

    // Loads the finest page over (x, z). False when it was loaded before or does not load.
    bool LandFinestPageAt(float32 x, float32 z)
    {
        return !IsFinestPageLoadedAt(x, z) &&
               TerrainECS::FetchFinestSurfaceHeightPage(m_World, Mathematics::WorldPosition{x, 0.0, z});
    }

    // A recipe of `kind` that conforms by height to the terrain only, its placer at `position`.
    ECS::EntityHandle CreateGroundedRecipe(GroundedRecipe kind, const Mathematics::WorldPosition& position =
                                                                    Mathematics::WorldPosition{kRunX, 0.0, kRunZ})
    {
        const ECS::EntityHandle entity = CreateSplineEntity(2);
        AddGroundedRecipe(entity, kind, position);
        return entity;
    }

    // A recipe as CreateGroundedRecipe makes it, on a run that turns around `corner`: from the quadrant (+X, -Z) through
    // (+X, +Z) to (-X, +Z). The box of the run holds the quadrant (-X, -Z) too, and no part of the run reaches it.
    ECS::EntityHandle CreateTurningGroundedRecipe(GroundedRecipe kind, const Mathematics::WorldPosition& corner)
    {
        constexpr float32 kPastTheReach = 20.0f; // an extrude reads the ground up to 16 m from its run
        const Vector3 points[] = {Vector3(kPastTheReach, 0.0f, -kPastTheReach),
                                  Vector3(kPastTheReach, 0.0f, kPastTheReach),
                                  Vector3(-kPastTheReach, 0.0f, kPastTheReach)};
        const ECS::EntityHandle entity = CreateSplineEntityAlong(points);
        AddGroundedRecipe(entity, kind, corner);
        return entity;
    }

    void AddGroundedRecipe(ECS::EntityHandle entity, GroundedRecipe kind, const Mathematics::WorldPosition& position)
    {
        m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position = position;
        switch (kind)
        {
        case GroundedRecipe::Extrude:
            AddGrounded(entity, Components::SplineExtrude{});
            break;
        case GroundedRecipe::Fence:
        {
            Components::SplineFence fence{};
            fence.Parts[0].Mesh.Set(RegisterCubeModel(0.5f));
            AddGrounded(entity, fence);
            break;
        }
        case GroundedRecipe::Placement:
        {
            Components::SplinePlacement placement{};
            placement.StraightPool[0].Set(RegisterCubeModel(0.5f));
            AddGrounded(entity, placement);
            break;
        }
        case GroundedRecipe::Wall:
            AddGrounded(entity, Components::SplineWall{});
            break;
        }
    }

    // The mean height of the pieces or chunks under `recipe`, in its local space.
    float64 MeanPieceHeight(ECS::EntityHandle recipe)
    {
        float64 sum = 0.0;
        uint32 count = 0;
        m_World.Query<ECS::Read<Components::Parent>, ECS::Read<Components::Transform>, ECS::Read<Components::LocalBounds>>().Each(
            [&](ECS::EntityHandle, const Components::Parent& parent, const Components::Transform& local,
                const Components::LocalBounds& bounds)
            {
                if (parent.Entity != recipe)
                    return;
                sum += local.Position.Y + bounds.Box.center.y;
                ++count;
            });
        EXPECT_GT(count, 0u) << "the recipe has no pieces";
        return count > 0u ? sum / count : 0.0;
    }

    TerrainECS::Test::PagedTiledTerrain m_Paged;
    uint64 m_StreamedFrame = 10000; // past the frames of StreamPagesUntilTheCameraPageLands

private:
    template <typename RecipeT>
    void AddGrounded(ECS::EntityHandle entity, RecipeT recipe)
    {
        recipe.ConformMode = Components::SplinePlacementConform::Height;
        recipe.ConformTarget = Components::SplineConformTarget::TerrainOnly;
        m_World.AddComponentImmediate(entity, recipe);
    }
};

} // namespace GameEngine::SplineRecipes
