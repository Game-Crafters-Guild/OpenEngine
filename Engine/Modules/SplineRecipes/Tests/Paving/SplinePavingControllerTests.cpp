// The paving through the recipe controllers, over a headless device: what a square and a road
// build, and the state each reports.
#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Extrude/ExtrudeBuild.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Paving/PavingApproachGround.h"
#include "PagedTiledTerrain.h"
#include "PendingBvhGrid.h"
#include "PlanarGroundSnapshot.h"
#include "Scripting/ScriptsConfig.h"
#include "SharedHeadlessDevice.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/Paving/PavingPlan.h"
#include "SplineRecipes/Paving/PavingSources.h"
#include "SplineRecipes/Paving/PavingStatus.h"
#include "SplineRecipes/Paving/SplinePavingController.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeControllers.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"
#include "Types/Fnv1a.h"
#include "WorkerBlocker.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;

constexpr float32 kFrameSeconds = 0.3f;
constexpr uint32 kMaxUpdates = 8;
// Vertices this close along a road's axis, in meters, lie on one ring.
constexpr float32 kRingToleranceMeters = 1.0e-3f;
// Two vertices this close on the ground plane, in meters, stand on one point.
constexpr float32 kSamePointMeters = 1.0e-2f;
// UVs this close, in tiles, read as one grid.
constexpr float32 kSameUVTiles = 5.0e-3f;
// Inside the top of any road the tests build, in meters from its centerline.
constexpr float32 kNearCenterlineMeters = 0.5f;
// 300 km out on X and Z, off the sector grid, where one 32-bit step is 31.25 mm.
const Mathematics::WorldPosition kFarPavings{300000.012, 0.0, 299999.987};
// A vertex of a far lid lies this close to the same vertex of the lid built at the origin, in meters.
constexpr float64 kFarLidToleranceMeters = 0.25e-3;
// Two heights this close, in meters, read as one.
constexpr float32 kHeightToleranceMeters = 1.0e-4f;
// Heightmap samples along each side of a terrain that CreateHeightfieldTerrain makes.
constexpr uint32 kTerrainSamples = 65;
// The wide ramp terrain: 2048 m between samples, and a ramp that rises its full height scale over the two sample
// spans around the center sample 32, a slope of 1 in 1.
constexpr float32 kWideRampTerrainMeters = 131072.0f;
constexpr float32 kWideRampHeightScale = 4096.0f;
constexpr uint32 kWideRampFirstSample = 31;
constexpr int32 kWideRampSampleSpan = 2;

// A material reference no asset holds, told apart by `tag`.
Components::MaterialRef TestMaterial(uint8 tag)
{
    GUID::Data data{};
    data[0] = tag;
    return Components::MaterialRef(GUID(data));
}

// The pavings of `world` with their curves, as the plan reads them.
PavingWorld GatherSampled(ECS::World& world)
{
    PavingWorld pavings = GatherPavings(world);
    SamplePavingRoads(pavings);
    return pavings;
}

// The border edges of `plan` that round a road's mouth.
std::size_t CountMouthEdges(const PavingPlan& plan)
{
    std::size_t count = 0;
    for (const SplineGeometry::PavedRegion& region : plan.Footprint.Regions)
    {
        for (const SplineGeometry::PavedBoundaryRun& run : region.Runs)
        {
            count += static_cast<std::size_t>(std::count_if(run.Edges.begin(), run.Edges.end(), [](const auto& edge) {
                return edge.Source == SplineGeometry::PavedEdgeSource::Mouth;
            }));
        }
    }
    return count;
}

// The largest distance, in meters, from a vertex of `from` to the nearest vertex of `to`.
float64 FarthestFromNearest(const std::vector<Vertex>& from, const std::vector<Vertex>& to)
{
    float64 farthest = 0.0;
    for (const Vertex& a : from)
    {
        float64 nearest = std::numeric_limits<float64>::max();
        for (const Vertex& b : to)
        {
            const float64 dx = static_cast<float64>(a.Position[0]) - b.Position[0];
            const float64 dy = static_cast<float64>(a.Position[1]) - b.Position[1];
            const float64 dz = static_cast<float64>(a.Position[2]) - b.Position[2];
            nearest = std::min(nearest, std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        farthest = std::max(farthest, nearest);
    }
    return farthest;
}

// The height of the highest vertex of `mesh`, in meters.
float32 HighestY(const Mesh& mesh)
{
    float32 highest = std::numeric_limits<float32>::lowest();
    for (const Vertex& vertex : mesh.Vertices)
        highest = std::max(highest, vertex.Position[1]);
    return highest;
}

class SplinePavingControllerTests : public ::testing::Test
{
protected:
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
        m_OwnsNetwork = !SplineECS::SplineNetwork::IsInitialized();
        if (m_OwnsNetwork)
            SplineECS::SplineNetwork::Initialize();
        m_OwnsTerrain = !TerrainECS::TerrainService::IsInitialized();
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Initialize();
    }

    void TearDown() override
    {
        m_World.SetJobSystem(nullptr); // a test that stopped at a failed ASSERT leaves the pool of its own scope here
        // One round of the audit: whatever the test changed, a signal told the recipe that reads it.
        for (size_t i = m_RenderServices.GetDevice() ? m_Controllers.AuditRound() : 0u; i > 0u; --i)
            Update();
        EXPECT_EQ(m_Controllers.WakeCounts().Missed, m_ExpectedMisses) << "an input changed and woke no recipe";
        m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Shutdown();
        if (m_OwnsNetwork)
            SplineECS::SplineNetwork::Shutdown();
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    // A linear network member through `points`, closed when `closed`, its width channel 2 m.
    ECS::EntityHandle CreateMember(std::initializer_list<Vector3> points, bool closed,
                                   Components::SplineNetworkMemberKind kind)
    {
        auto& splines = SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(Spline::SplineType::Linear, closed);
        auto* data = splines.GetSplineData(handle);
        for (const Vector3& point : points)
            data->AddPoint(point, 2.0f);
        splines.RebuildCache(handle);
        const ECS::EntityHandle entity = m_World.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        m_World.AddComponentImmediate(entity, spline);
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        m_World.AddComponentImmediate(entity, Components::SplineNetworkMember{kind});
        return entity;
    }

    // Sets every knot of `member`'s width channel to `radius` meters.
    void SetRadius(ECS::EntityHandle member, float32 radius)
    {
        auto& splines = SplineECS::SplineService::Get();
        const auto* spline = m_World.GetComponent<Components::SplineComponent>(member);
        const SplineECS::SplineHandle handle(spline->SplineDataIndex, spline->SplineDataGeneration);
        auto* data = splines.GetSplineData(handle);
        for (uint32 knot = 0; knot < data->Points.size(); ++knot)
            data->SetPointRadius(knot, radius);
        splines.RebuildCache(handle);
    }

    // Moves the first knots of `member` to `points`; the other knots stay.
    void MovePoints(ECS::EntityHandle member, std::span<const Vector3> points)
    {
        auto& splines = SplineECS::SplineService::Get();
        const auto* spline = m_World.GetComponent<Components::SplineComponent>(member);
        const SplineECS::SplineHandle handle(spline->SplineDataIndex, spline->SplineDataGeneration);
        for (uint32 point = 0; point < points.size(); ++point)
            splines.GetSplineData(handle)->SetPointPosition(point, points[point]);
        splines.RebuildCache(handle);
    }

    ECS::EntityHandle CreateSquare()
    {
        return CreateMember({Vector3(-10.0f, 0.0f, -10.0f), Vector3(10.0f, 0.0f, -10.0f), Vector3(10.0f, 0.0f, 10.0f),
                             Vector3(-10.0f, 0.0f, 10.0f)},
                            true, Components::SplineNetworkMemberKind::Area);
    }

    // Flat terrain at y = 0, 40 m square about the origin.
    void CreateFlatTerrain()
    {
        Terrain::TerrainConfig config{};
        config.HeightmapWidth = 9;
        config.HeightmapHeight = 9;
        config.WorldSizeX = 40.0f;
        config.WorldSizeZ = 40.0f;
        config.HeightScale = 1.0f;
        config.LODLevels = 1;
        config.PatchGridSize = 8;
        const auto handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
        ASSERT_NE(handle.Generation, 0u);
        Components::Terrain terrain{};
        terrain.SizeX = config.WorldSizeX;
        terrain.SizeZ = config.WorldSizeZ;
        terrain.HeightScale = config.HeightScale;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, terrain);
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
    }

    void Update(float32 seconds = kFrameSeconds)
    {
        SplineECS::SplineNetwork::Get().Update(m_World);
        m_Controllers.Update(m_World, &m_RenderServices, nullptr, seconds);
        m_World.ProcessCommands();
    }

    // Past the settle window and the rebuild it gates.
    void UpdateFrames()
    {
        for (uint32 i = 0; i < kMaxUpdates; ++i)
            Update();
    }

    RecipeStatus Status(ECS::EntityHandle recipe) { return m_Controllers.BuildStates().StateOf(m_World, recipe); }
    std::string_view ReasonOf(ECS::EntityHandle recipe) { return m_Controllers.BuildStates().ReasonOf(m_World, recipe); }

    uint32 ChunkCount()
    {
        uint32 count = 0;
        m_World.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>>().Each(
            [&count](ECS::EntityHandle, const Components::RuntimeOnlyEntity&, const Components::MeshRenderer&) { ++count; });
        return count;
    }

    // The chunk entities under `parent`.
    uint32 ChunkCountUnder(ECS::EntityHandle parent)
    {
        uint32 count = 0;
        m_World.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>,
                      ECS::Read<Components::Parent>>()
            .Each([&count, parent](ECS::EntityHandle, const Components::RuntimeOnlyEntity&, const Components::MeshRenderer&,
                      const Components::Parent& link) { count += link.Entity == parent ? 1u : 0u; });
        return count;
    }

    // One approach piece under a paving, as the tests read it.
    struct ApproachPiece
    {
        // The spline's points in world meters, from the node outward.
        std::vector<Spline::SplineControlPoint> Points;
        Components::TerrainModifierVolume Volume{};
        // It carries a flatten and a ground claim: the paving grades the arm.
        bool Grades = false;
    };

    std::vector<ApproachPiece> ApproachesUnder(ECS::EntityHandle parent)
    {
        std::vector<ApproachPiece> pieces;
        m_World.Query<ECS::Read<Components::TerrainModifierVolume>, ECS::Read<Components::Parent>>().Each(
            [this, parent, &pieces](ECS::EntityHandle entity, const Components::TerrainModifierVolume&,
                                     const Components::Parent& link)
            {
                if (link.Entity == parent)
                    AppendApproachPiece(entity, pieces);
            });
        return pieces;
    }

    // Reads the runtime-only piece `entity` into `pieces`.
    void AppendApproachPiece(ECS::EntityHandle entity, std::vector<ApproachPiece>& pieces)
    {
        const auto* spline = m_World.GetComponent<Components::SplineComponent>(entity);
        if (!spline || !m_World.GetComponent<Components::RuntimeOnlyEntity>(entity))
            return;
        const auto* volume = m_World.GetComponent<Components::TerrainModifierVolume>(entity);
        EXPECT_EQ(volume->Shape, Components::TerrainVolumeShape::SplinePath);
        const auto* grass = m_World.GetComponent<Components::TerrainGrassEffect>(entity);
        EXPECT_TRUE(grass && grass->DensityScale == 0.0f) << "a piece clears the grass";
        EXPECT_NE(m_World.GetComponent<Components::TerrainPaintLayerEffect>(entity), nullptr) << "and paints";
        const auto* data = SplineECS::SplineService::Get().GetSplineData(
            SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
        ApproachPiece& piece = pieces.emplace_back();
        piece.Points = data ? data->Points : std::vector<Spline::SplineControlPoint>{};
        piece.Volume = *volume;
        piece.Grades = m_World.GetComponent<Components::TerrainFlattenEffect>(entity) != nullptr
                       && m_World.GetComponent<Components::TerrainGroundClaimEffect>(entity) != nullptr;
    }

    // One frame of `ground` alone: its update, then the world's queued commands.
    void UpdateApproachGround(PavingApproachGround& ground, std::span<const PavingApproach> approaches,
                              uint64 approachesVersion)
    {
        ground.Update(m_World, approaches, approachesVersion);
        m_World.ProcessCommands();
    }

    // The bound center height of the one chunk under `parent`.
    float32 ChunkCenterYUnder(ECS::EntityHandle parent)
    {
        float32 y = 0.0f;
        m_World.Query<ECS::Read<Components::LocalBounds>, ECS::Read<Components::Parent>>().Each(
            [&](ECS::EntityHandle, const Components::LocalBounds& bounds, const Components::Parent& link)
            {
                if (link.Entity == parent)
                    y = bounds.Box.center.y;
            });
        return y;
    }

    // The meshes of the chunks under `parent` whose name holds `part`, in name order.
    std::vector<const Mesh*> ChunkMeshesUnder(ECS::EntityHandle parent, std::string_view part)
    {
        std::vector<const Mesh*> meshes;
        const Rendering::MeshGPURegistry& registry = m_RenderServices.GetMeshGPURegistry();
        m_World.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::Parent>>().Each(
            [&](ECS::EntityHandle, const Components::MeshRenderer& renderer, const Components::Parent& link)
            {
                const auto* entry = link.Entity == parent
                                        ? registry.Find(Rendering::MeshGPUHandle(renderer.meshGpuHandleId))
                                        : nullptr;
                if (entry && entry->cpuMesh && entry->cpuMesh->Name.find(part) != std::string::npos)
                    meshes.push_back(entry->cpuMesh.get());
            });
        std::sort(meshes.begin(), meshes.end(), [](const Mesh* a, const Mesh* b) { return a->Name < b->Name; });
        return meshes;
    }

    // The renderer of the first chunk under `parent` whose mesh name holds `part`; none when no chunk does.
    std::optional<Components::MeshRenderer> ChunkRendererUnder(ECS::EntityHandle parent, std::string_view part)
    {
        std::optional<Components::MeshRenderer> found;
        const Rendering::MeshGPURegistry& registry = m_RenderServices.GetMeshGPURegistry();
        m_World.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::Parent>>().Each(
            [&found, &registry, parent, part](ECS::EntityHandle, const Components::MeshRenderer& renderer,
                                               const Components::Parent& link)
            {
                const auto* entry = link.Entity == parent
                                        ? registry.Find(Rendering::MeshGPUHandle(renderer.meshGpuHandleId))
                                        : nullptr;
                if (!found && entry && entry->cpuMesh && entry->cpuMesh->Name.find(part) != std::string::npos)
                    found = renderer;
            });
        return found;
    }

    // The top vertices (y at or above 0) of `road`'s strip on its ring nearest the node at the origin,
    // measured along world axis `axis` (0 = x, 2 = z). The paving's meshes under it are skipped.
    std::vector<Vertex> StripTopVerticesNearestNode(ECS::EntityHandle road, uint32 axis)
    {
        float32 nearest = std::numeric_limits<float32>::max();
        std::vector<Vertex> ring;
        for (const Mesh* mesh : ChunkMeshesUnder(road, ""))
        {
            if (IsPavingMesh(*mesh))
                continue;
            for (const Vertex& vertex : mesh->Vertices)
            {
                if (vertex.Position[1] < 0.0f)
                    continue;
                const float32 along = std::abs(vertex.Position[axis]);
                if (along < nearest - kRingToleranceMeters)
                {
                    nearest = along;
                    ring.clear();
                }
                if (std::abs(along - nearest) <= kRingToleranceMeters)
                    ring.push_back(vertex);
            }
        }
        return ring;
    }

    static bool IsPavingMesh(const Mesh& mesh)
    {
        for (const std::string_view part : {"_Lid", "_Border", "_Band", "_Course"})
        {
            if (mesh.Name.find(part) != std::string::npos)
                return true;
        }
        return false;
    }

    // The lid's meshes under `owner`: the lid, and the seam bands cut from it.
    std::vector<const Mesh*> LidAndBandMeshesUnder(ECS::EntityHandle owner)
    {
        std::vector<const Mesh*> meshes = ChunkMeshesUnder(owner, "_Lid");
        const std::vector<const Mesh*> bands = ChunkMeshesUnder(owner, "_Band");
        meshes.insert(meshes.end(), bands.begin(), bands.end());
        return meshes;
    }

    std::vector<Vector3> StripTopNearestNode(ECS::EntityHandle road, uint32 axis)
    {
        std::vector<Vector3> ring;
        for (const Vertex& vertex : StripTopVerticesNearestNode(road, axis))
            ring.emplace_back(vertex.Position[0], vertex.Position[1], vertex.Position[2]);
        return ring;
    }

    // Places the placer `entity` at `position`.
    void PlaceAt(ECS::EntityHandle entity, const Mathematics::WorldPosition& position)
    {
        m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position = position;
    }

    // A paved square at `position` and a road with a strip that enters it from the west.
    ECS::EntityHandle CreatePavedSquareAndRoadAt(const Mathematics::WorldPosition& position)
    {
        const ECS::EntityHandle square = CreateSquare();
        m_World.AddComponentImmediate(square, Components::SplinePaving{});
        PlaceAt(square, position);
        const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                    Components::SplineNetworkMemberKind::Road);
        m_World.AddComponentImmediate(road, Components::SplineExtrude{});
        PlaceAt(road, position);
        return square;
    }

    // A paved square at `position` with no road.
    ECS::EntityHandle CreatePavedSquareAt(const Mathematics::WorldPosition& position)
    {
        const ECS::EntityHandle square = CreateSquare();
        m_World.AddComponentImmediate(square, Components::SplinePaving{});
        PlaceAt(square, position);
        return square;
    }

    // The vertices of the lid chunks under `owner`, in chunk name order.
    std::vector<Vertex> LidVerticesUnder(ECS::EntityHandle owner)
    {
        std::vector<Vertex> vertices;
        for (const Mesh* mesh : ChunkMeshesUnder(owner, "_Lid"))
            vertices.insert(vertices.end(), mesh->Vertices.begin(), mesh->Vertices.end());
        return vertices;
    }

    // Whether `owner`'s lid covers the point (x, z).
    bool LidCovers(ECS::EntityHandle owner, float32 x, float32 z)
    {
        for (const Mesh* mesh : ChunkMeshesUnder(owner, "_Lid"))
        {
            for (size_t i = 0; i + 2u < mesh->Indices.size(); i += 3u)
            {
                std::array<Mathematics::Vector2, 3> triangle;
                for (size_t corner = 0; corner < triangle.size(); ++corner)
                {
                    const Vertex& vertex = mesh->Vertices[mesh->Indices[i + corner]];
                    triangle[corner] = Mathematics::Vector2(vertex.Position[0], vertex.Position[2]);
                }
                if (Mathematics::PointInPolygon(Mathematics::Vector2(x, z), triangle))
                    return true;
            }
        }
        return false;
    }

    // Expects the lid of each of `squares` within kFarLidToleranceMeters of the lid of a paved square and its road
    // (CreatePavedSquareAndRoadAt) at the origin. Every one of `pavings` stops being a paving first, so the pair at the
    // origin plans in a frame of its own.
    void ExpectTheLidOfThePairAtTheOrigin(std::initializer_list<ECS::EntityHandle> squares,
                                          std::initializer_list<ECS::EntityHandle> pavings)
    {
        std::vector<std::vector<Vertex>> lids;
        for (const ECS::EntityHandle square : squares)
            lids.push_back(LidVerticesUnder(square));
        for (const ECS::EntityHandle paving : pavings)
            m_World.RemoveComponentImmediate<Components::SplinePaving>(paving);
        const ECS::EntityHandle originSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{});
        UpdateFrames();
        ASSERT_EQ(Status(originSquare).State, BuildState::Built);
        const std::vector<Vertex> originLid = LidVerticesUnder(originSquare);
        ASSERT_FALSE(originLid.empty());
        for (const std::vector<Vertex>& lid : lids)
        {
            // The lid's vertex order follows its plan, so each vertex is compared with the nearest vertex of the other lid.
            ASSERT_EQ(lid.size(), originLid.size());
            EXPECT_LE(FarthestFromNearest(lid, originLid), kFarLidToleranceMeters)
                << "a lid vertex of a far pair is off the same lid at the origin";
            EXPECT_LE(FarthestFromNearest(originLid, lid), kFarLidToleranceMeters)
                << "a lid vertex at the origin has no vertex of a far lid on it";
        }
    }

    // The sum of the bound centers of the chunks under `parent`: moves when they rebuild.
    Vector3 ChunkCentersUnder(ECS::EntityHandle parent)
    {
        Vector3 sum(0.0f, 0.0f, 0.0f);
        m_World.Query<ECS::Read<Components::LocalBounds>, ECS::Read<Components::Parent>>().Each(
            [&sum, parent](ECS::EntityHandle, const Components::LocalBounds& bounds, const Components::Parent& link)
            {
                if (link.Entity == parent)
                    sum = sum + bounds.Box.center;
            });
        return sum;
    }

    // Updates until no recipe is observed.
    void SettleEveryRecipe()
    {
        for (uint32 i = 0; i < 40u; ++i)
        {
            const uint64 before = m_Controllers.WakeCounts().Observed;
            Update();
            if (m_Controllers.WakeCounts().Observed == before && m_Controllers.BuildStates().IsSceneSettled(m_World))
                return;
        }
        FAIL() << "the recipes never came to rest";
    }

    void StepPavingController(SplinePavingController& controller, RecipeBuildStates& states)
    {
        SplineECS::SplineNetwork::Get().Update(m_World);
        states.BeginUpdate(m_World);
        m_Signals.BeginUpdate(m_World, controller.RecipeCount());
        controller.Update(m_World, &m_RenderServices, m_RenderServices.GetMeshGPURegistry(), kFrameSeconds, states,
                          m_Signals);
        m_Signals.EndUpdate(m_World);
        states.EndUpdate(false);
        m_World.ProcessCommands();
    }

    static void DrainPool(JobSystem::WorkStealingThreadPool& pool)
    {
        // The builds are Background jobs: a job that is more urgent runs before them.
        pool.Submit([] {}, JobSystem::JobPriority::Background).Wait();
    }

    // Advances frames until `entity` reaches BuildState::Built or the timeout expires.
    bool PumpUntilBuilt(ECS::EntityHandle entity, std::chrono::seconds timeout = std::chrono::seconds(10))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            Update();
            if (Status(entity).State == BuildState::Built)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // Furthest X coordinate of the border mesh under `owner`.
    float32 BorderHalfExtentX(ECS::EntityHandle owner)
    {
        const std::vector<const Mesh*> borders = ChunkMeshesUnder(owner, "_Border");
        if (borders.empty())
            return 0.0f;
        float32 maxX = 0.0f;
        for (const Vertex& vertex : borders[0]->Vertices)
            maxX = std::max(maxX, std::abs(vertex.Position[0]));
        return maxX;
    }

    // A square terrain of kTerrainSamples per side at `position`; `normalizedHeight(sampleX, sampleZ)` gives each
    // sample in units of `heightScale`.
    ECS::EntityHandle CreateHeightfieldTerrain(float32 sizeMeters, float32 heightScale,
                                               float32 (*normalizedHeight)(uint32 sampleX, uint32 sampleZ),
                                               const Mathematics::WorldPosition& position)
    {
        Terrain::TerrainConfig config{};
        config.HeightmapWidth = kTerrainSamples;
        config.HeightmapHeight = kTerrainSamples;
        config.WorldSizeX = sizeMeters;
        config.WorldSizeZ = sizeMeters;
        config.HeightScale = heightScale;
        config.LODLevels = 1;
        config.PatchGridSize = 64;
        const auto handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
        EXPECT_NE(handle.Generation, 0u);
        auto* data = TerrainECS::TerrainService::Get().GetTerrainData(handle);
        EXPECT_NE(data, nullptr);
        if (data)
        {
            for (uint32 sampleZ = 0; sampleZ < config.HeightmapHeight; ++sampleZ)
            {
                for (uint32 sampleX = 0; sampleX < config.HeightmapWidth; ++sampleX)
                    data->Heightfield.SetSample(sampleX, sampleZ, normalizedHeight(sampleX, sampleZ));
            }
            data->Quadtree.Build(data->Heightfield, config.LODLevels);
            data->ResetSplatmapAndCommitRange();
            data->MarkFullDirty();
        }

        Components::Terrain terrain{};
        terrain.SizeX = config.WorldSizeX;
        terrain.SizeZ = config.WorldSizeZ;
        terrain.HeightScale = config.HeightScale;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, terrain);
        Components::WorldTransform placement{};
        placement.Position = position;
        m_World.AddComponentImmediate(entity, placement);
        return entity;
    }

    static float32 SlopedTerrainHeight(uint32 sampleX, uint32 sampleZ)
    {
        const float32 lastSample = static_cast<float32>(kTerrainSamples - 1u);
        return 0.2f * (static_cast<float32>(sampleX) / lastSample) + 0.1f * (static_cast<float32>(sampleZ) / lastSample);
    }

    // Sloped planar terrain, 160 m square, rising linearly along +X and +Z.
    ECS::EntityHandle CreateSlopedTerrain()
    {
        return CreateHeightfieldTerrain(160.0f, 10.0f, &SlopedTerrainHeight, {});
    }

    // 0 up to the ramp's first sample, 1 from its last, linear between.
    static float32 WideRampTerrainHeight(uint32 sampleX, uint32)
    {
        const int32 intoRamp = static_cast<int32>(sampleX) - static_cast<int32>(kWideRampFirstSample);
        return static_cast<float32>(std::clamp<int32>(intoRamp, 0, kWideRampSampleSpan)) /
               static_cast<float32>(kWideRampSampleSpan);
    }

    // A terrain 131 km wide centered on `center`, so its corner lies 65.5 km from a group anchor near the center:
    // there a 32-bit corner is off by millimeters, which a 1-in-1 ramp along X turns into a height error. The terrain
    // stands half its height scale low, so the ground under the center is at the center's height.
    ECS::EntityHandle CreateWideRampTerrain(const Mathematics::WorldPosition& center)
    {
        const float64 dropMeters = 0.5 * static_cast<float64>(kWideRampHeightScale);
        return CreateHeightfieldTerrain(kWideRampTerrainMeters, kWideRampHeightScale, &WideRampTerrainHeight,
                                        Mathematics::WorldPosition{center.X, center.Y - dropMeters, center.Z});
    }

    // 60 x 40 m plaza with four entering roads over the sloped terrain.
    ECS::EntityHandle CreatePlazaScene(ECS::EntityHandle* outTerrain = nullptr)
    {
        const ECS::EntityHandle terrainEntity = CreateSlopedTerrain();
        if (outTerrain)
            *outTerrain = terrainEntity;
        return CreatePlazaMembers({});
    }

    // The 60 x 40 m plaza and its four entering roads, every member at `at`.
    ECS::EntityHandle CreatePlazaMembers(const Mathematics::WorldPosition& at)
    {
        const ECS::EntityHandle plaza =
            CreateMember({Vector3(-30.0f, 0.0f, -20.0f), Vector3(30.0f, 0.0f, -20.0f), Vector3(30.0f, 0.0f, 20.0f),
                          Vector3(-30.0f, 0.0f, 20.0f)},
                         true, Components::SplineNetworkMemberKind::Area);
        Components::SplinePaving paving{};
        paving.ConformTarget = Components::SplineConformTarget::TerrainOnly;
        m_World.AddComponentImmediate(plaza, paving);
        PlaceAt(plaza, at);

        const std::initializer_list<std::pair<Vector3, Vector3>> roadRuns = {
            {Vector3(-55.0f, 0.0f, 0.0f), Vector3(-20.0f, 0.0f, 0.0f)},
            {Vector3(55.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)},
            {Vector3(0.0f, 0.0f, -45.0f), Vector3(0.0f, 0.0f, -12.0f)},
            {Vector3(0.0f, 0.0f, 45.0f), Vector3(0.0f, 0.0f, 12.0f)},
        };
        for (const auto& [from, to] : roadRuns)
        {
            const ECS::EntityHandle road =
                CreateMember({from, to}, false, Components::SplineNetworkMemberKind::Road);
            Components::SplineExtrude strip{};
            strip.ConformMode = Components::SplinePlacementConform::None;
            m_World.AddComponentImmediate(road, strip);
            PlaceAt(road, at);
        }
        return plaza;
    }

    // The height that `surface` gives under `point`, exact in X and Z; false where it gives none.
    static bool ExactHeightUnder(const TerrainECS::SurfaceHeightQuery& surface, const Mathematics::WorldPosition& point,
                                 float32& outHeight)
    {
        TerrainECS::SurfaceHeightSample sample;
        if (!surface.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample))
            return false;
        outHeight = sample.Height;
        return true;
    }

    // A digest of every vertex and index of the chunks under `parent`, in name order.
    uint64 ChunkDigestUnder(ECS::EntityHandle parent)
    {
        uint64 digest = Hashing::kFnv1a64OffsetBasis;
        for (const Mesh* mesh : ChunkMeshesUnder(parent, ""))
        {
            digest = Hashing::Fnv1a64(mesh->Vertices.data(), mesh->Vertices.size() * sizeof(Vertex), digest);
            digest = Hashing::Fnv1a64(mesh->Indices.data(), mesh->Indices.size() * sizeof(uint32), digest);
        }
        return digest;
    }

    ECS::World m_World;
    Engine::Renderer::RenderServices m_RenderServices;
    RecipeControllers m_Controllers{m_RenderServices.GetMeshGPURegistry()};
    // The signals of the controllers that a test steps by itself (StepPavingController).
    RecipeSignals m_Signals;
    bool m_OwnsSplines = false;
    bool m_OwnsNetwork = false;
    uint64 m_ExpectedMisses = 0;
    bool m_OwnsTerrain = false;
};

// A square with a road at rest: an update observes nothing and allocates nothing, the audit of the paving included.
TEST_F(SplinePavingControllerTests, AnUpdateInWhichNothingChangedObservesNoPavingAndAllocatesNothing)
{
    CreateFlatTerrain();
    m_World.AddComponentImmediate(CreateSquare(), Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-15.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(road, Components::SplineExtrude{});
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    constexpr uint32 kRound = 2; // the pavings are one unit, and the road's strip is the other
    for (uint32 i = 0; i < kRound; ++i)
        Update();

    const RecipeWakeCounts before = m_Controllers.WakeCounts();
    uint64 allocations = 0;
    for (uint32 i = 0; i < kRound; ++i)
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        m_Controllers.Update(m_World, &m_RenderServices, nullptr, kFrameSeconds);
        allocations += scope.Count();
    }
    EXPECT_EQ(m_Controllers.WakeCounts().Observed - before.Observed, 0u);
    EXPECT_EQ(m_Controllers.WakeCounts().Audited - before.Audited, kRound);
    if (Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(allocations, 0u);
}

// The change of one thing that the paving of a square reads, and of nothing else, schedules its rebuild in the next
// update: its own spline, the road that enters it, that road's place and strip, the junction's rule, a spline that it
// leaves out with its curve, its place and its deletion, the first load of its material and the terrain.
TEST_F(SplinePavingControllerTests, EachInputOfAPavingAloneSchedulesItsRebuild)
{
    CreateFlatTerrain();
    const GUID material = GUID::Generate();
    const ECS::EntityHandle square = CreateSquare();
    const ECS::EntityHandle hole = CreateMember(
        {Vector3(4.0f, 0.0f, 4.0f), Vector3(6.0f, 0.0f, 4.0f), Vector3(6.0f, 0.0f, 6.0f)}, true,
        Components::SplineNetworkMemberKind::Area);
    m_World.RemoveComponentImmediate<Components::SplineNetworkMember>(hole);
    const ECS::EntityHandle otherHole = CreateMember(
        {Vector3(-6.0f, 0.0f, 4.0f), Vector3(-4.0f, 0.0f, 4.0f), Vector3(-4.0f, 0.0f, 7.0f)}, true,
        Components::SplineNetworkMemberKind::Area);
    const Components::SplineComponent otherCurve = *m_World.GetComponent<Components::SplineComponent>(otherHole);
    m_World.DestroyEntityImmediate(otherHole);
    Components::SplinePaving paving{};
    paving.Material.Set(material);
    paving.Members[0] = {hole, Components::SplinePavingMemberMode::Exclude};
    paving.MemberCount = 1;
    m_World.AddComponentImmediate(square, paving);
    const ECS::EntityHandle road = CreateMember({Vector3(-15.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(road, Components::SplineExtrude{});
    // The road meets the rim 5 m along itself and 70 m along the square.
    Components::SplineNetworkOverrides overrides{};
    overrides.Records[0] = {square, 5.0f, 70.0f, Components::SplineNodeRule::AtGrade, {}};
    m_World.AddComponentImmediate(road, overrides);

    const auto expectARebuild = [this, square](const char* input)
    {
        SCOPED_TRACE(input);
        Update();
        EXPECT_EQ(Status(square).State, BuildState::Pending) << "the change scheduled no rebuild";
        ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
        EXPECT_EQ(Status(square).State, BuildState::Built);
    };
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    SetRadius(square, 2.5f);
    expectARebuild("the square's spline");
    SetRadius(road, 2.5f);
    expectARebuild("the road's spline");
    SetRadius(hole, 2.5f);
    expectARebuild("the spline it leaves out");
    *m_World.GetComponentForWrite<Components::SplineComponent>(hole) = otherCurve;
    expectARebuild("another curve of the spline it leaves out");
    m_World.GetComponentForWrite<Components::WorldTransform>(hole)->Position.X += 1.0;
    expectARebuild("the place of the spline it leaves out");
    m_World.GetComponentForWrite<Components::WorldTransform>(road)->Position.Z += 0.5;
    expectARebuild("the road's place");
    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->Width += 0.5f;
    expectARebuild("the road's strip");
    m_World.GetComponentForWrite<Components::SplineNetworkOverrides>(road)->Records[0].Rule =
        Components::SplineNodeRule::SplitLevel;
    expectARebuild("the junction's rule");

    const auto asset = MakeShared<MaterialAsset>(material, "wake_paving.material");
    const auto loadWithPattern = [&asset, &material](MaterialPatternSymmetry symmetry)
    {
        MaterialDocument document{};
        document.patternSymmetry = symmetry;
        const std::string text = SerializeMaterialDocument(document).dump();
        ASSERT_TRUE(asset->LoadFromData(std::span(reinterpret_cast<const uint8*>(text.data()), text.size())));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(material, asset);
    };
    ASSERT_NO_FATAL_FAILURE(loadWithPattern(MaterialPatternSymmetry::Square));
    expectARebuild("the first load of its material");
    ASSERT_NO_FATAL_FAILURE(loadWithPattern(MaterialPatternSymmetry::Rectangular));
    expectARebuild("another pattern of its material");

    m_World.Query<ECS::Write<Components::WorldTransform>, ECS::Read<Components::Terrain>>().Each(
        [](Components::WorldTransform& transform, const Components::Terrain&) { transform.Position.Y += 0.5; });
    expectARebuild("the terrain");

    m_World.DestroyEntityImmediate(hole);
    expectARebuild("the deletion of the spline it leaves out");

    ECS::EntityHandle piece{};
    m_World.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>,
                  ECS::Read<Components::Parent>>()
        .Each([&piece, square](ECS::EntityHandle entity, const Components::RuntimeOnlyEntity&,
                               const Components::MeshRenderer&, const Components::Parent& link)
              { piece = link.Entity == square ? entity : piece; });
    ASSERT_TRUE(piece.IsValid()) << "the square laid no piece";
    const uint32 chunks = ChunkCountUnder(square);
    m_World.DestroyEntityImmediate(piece);
    Update();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(ChunkCountUnder(square), chunks) << "the lost piece did not come back";
}

// A writer that changes a paving and grants no write leaves no signal: the audit finds the paving within one round and
// builds it again.
TEST_F(SplinePavingControllerTests, AnAuditFindsAPavingWhoseChangeNoSignalReported)
{
    CreateFlatTerrain();
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    const_cast<Components::SplinePaving*>(m_World.GetComponent<Components::SplinePaving>(square))->BorderWidth += 0.1f;
    m_ExpectedMisses = 1;
    for (size_t i = m_Controllers.AuditRound(); i > 0u && m_Controllers.WakeCounts().Missed == 0u; --i)
        Update();
    EXPECT_EQ(m_Controllers.WakeCounts().Missed, 1u) << "one round of the audit did not find the paving";
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(Status(square).State, BuildState::Built);
}

TEST_F(SplinePavingControllerTests, ASquareNoRoadEntersIsPavedWithALidAndABorder)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});

    UpdateFrames();

    EXPECT_EQ(Status(square).State, BuildState::Built);
    EXPECT_EQ(ChunkCount(), 2u);
}

TEST_F(SplinePavingControllerTests, TheLidSitsTheLiftAboveTheGroundUnderIt)
{
    CreateFlatTerrain();
    // The square's entity stands 5 m above the terrain: a ray that misses would put the lid there.
    const ECS::EntityHandle square = CreateSquare();
    constexpr float32 kSquareY = 5.0f;
    m_World.GetComponentForWrite<Components::WorldTransform>(square)->Position.Y = kSquareY;
    Components::SplinePaving recipe{};
    recipe.BorderWidth = 0.0f;
    recipe.ConformTarget = Components::SplineConformTarget::TerrainOnly;
    m_World.AddComponentImmediate(square, recipe);

    UpdateFrames();

    ASSERT_EQ(Status(square).State, BuildState::Built);
    uint32 lids = 0;
    m_World.Query<ECS::Read<Components::LocalBounds>, ECS::Read<Components::Parent>>().Each(
        [&](ECS::EntityHandle, const Components::LocalBounds& bounds, const Components::Parent& link)
        {
            if (link.Entity != square || bounds.Box.halfExtents.x <= 0.0f)
                return;
            ++lids;
            EXPECT_NEAR(bounds.Box.center.y + kSquareY, kGroundSurfaceLiftMeters, 1.0e-4f);
            EXPECT_NEAR(bounds.Box.halfExtents.y, 0.0f, 1.0e-4f);
        });
    EXPECT_EQ(lids, 1u);
}

// A road's strip that conforms sits the ground lift above the ground; a plain extrude beside it
// sits on the ground, so a road meets the paving at one height.
TEST_F(SplinePavingControllerTests, ARoadsStripSitsTheLiftAboveTheGroundAndAPlainExtrudeDoesNot)
{
    CreateFlatTerrain();
    const ECS::EntityHandle road = CreateMember({Vector3(-15.0f, 0.0f, -5.0f), Vector3(15.0f, 0.0f, -5.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle plain = CreateMember({Vector3(-15.0f, 0.0f, 5.0f), Vector3(15.0f, 0.0f, 5.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    m_World.RemoveComponentImmediate<Components::SplineNetworkMember>(plain);
    m_World.AddComponentImmediate(road, Components::SplineExtrude{});
    m_World.AddComponentImmediate(plain, Components::SplineExtrude{});

    UpdateFrames();

    ASSERT_EQ(Status(road).State, BuildState::Built);
    ASSERT_EQ(Status(plain).State, BuildState::Built);
    EXPECT_NEAR(ChunkCenterYUnder(road) - ChunkCenterYUnder(plain), kGroundSurfaceLiftMeters, 1.0e-4f);
}

TEST_F(SplinePavingControllerTests, AStripThatBecomesARoadAfterItsBuildRisesByTheLift)
{
    CreateFlatTerrain();
    const ECS::EntityHandle strip = CreateMember({Vector3(-15.0f, 0.0f, 5.0f), Vector3(15.0f, 0.0f, 5.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    m_World.RemoveComponentImmediate<Components::SplineNetworkMember>(strip);
    m_World.AddComponentImmediate(strip, Components::SplineExtrude{});
    UpdateFrames();
    ASSERT_EQ(Status(strip).State, BuildState::Built);
    const float32 plainY = ChunkCenterYUnder(strip);

    m_World.AddComponentImmediate(strip, Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Road});
    UpdateFrames();

    EXPECT_NEAR(ChunkCenterYUnder(strip) - plainY, kGroundSurfaceLiftMeters, 1.0e-4f);
}

TEST_F(SplinePavingControllerTests, ASquareARoadEntersIsOneRegionTheSquareBuilds)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(road, Components::SplinePaving{});

    UpdateFrames();

    EXPECT_EQ(Status(square).State, BuildState::Built);
    EXPECT_TRUE(ReasonOf(square).empty());
    // The road's own paving paves no crossing, and says so.
    EXPECT_EQ(Status(road).State, BuildState::Failed);
    EXPECT_EQ(ReasonOf(road), kNothingToPaveReason);
    EXPECT_EQ(ChunkCount(), 2u);
}

TEST_F(SplinePavingControllerTests, AFlaredMouthRoundsTheRoadsEntryAndAStraightOneMeetsItAtACorner)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                 Components::SplineNetworkMemberKind::Road);
    UpdateFrames();

    EXPECT_GT(CountMouthEdges(PlanPavings(GatherSampled(m_World).Sources)), 0u);
    m_World.GetComponentForWrite<Components::SplinePaving>(square)->Mouth = Components::SplinePavingMouth::Straight;
    EXPECT_EQ(CountMouthEdges(PlanPavings(GatherSampled(m_World).Sources)), 0u);
}

// The gate asks in each update while an edit settles, so the gather samples no curve. The sampling belongs to the plan.
TEST_F(SplinePavingControllerTests, AGatherSamplesNoCurveAndReadsEachRoadOnce)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    // It enters the square, and it carries a paving of its own that a second road crosses.
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(road, Components::SplinePaving{});
    const ECS::EntityHandle crossing = CreateMember({Vector3(-25.0f, 0.0f, -20.0f), Vector3(-25.0f, 0.0f, 20.0f)}, false,
                                                    Components::SplineNetworkMemberKind::Road);
    UpdateFrames();

    PavingWorld pavings = GatherPavings(m_World);
    ASSERT_EQ(pavings.Groups.size(), 1u);
    ASSERT_EQ(pavings.Sources.size(), 2u);
    std::vector<ECS::EntityHandle> roads;
    for (const PavingRoadRead& read : pavings.Groups[0].Roads)
        roads.push_back(read.Road);
    std::vector<ECS::EntityHandle> expected{square, road, crossing};
    std::ranges::sort(roads);
    std::ranges::sort(expected);
    EXPECT_EQ(roads, expected);
    EXPECT_EQ(pavings.Splines.size(), 3u);
    for (const PavingSource& source : pavings.Sources)
    {
        EXPECT_TRUE(source.Arms.empty());
        EXPECT_TRUE(source.Outline.empty());
    }

    SamplePavingRoads(pavings);
    const size_t arms = pavings.Sources[0].Arms.size() + pavings.Sources[1].Arms.size();
    EXPECT_EQ(arms, 6u) << "two where the road crosses the edge of the square and four at the crossing";
    EXPECT_EQ(pavings.Groups[0].RoadRanks.size(), 2u);
    SamplePavingRoads(pavings);
    EXPECT_EQ(pavings.Sources[0].Arms.size() + pavings.Sources[1].Arms.size(), arms) << "a second call adds arms";
    EXPECT_EQ(pavings.Groups[0].RoadRanks.size(), 2u);
}

// The paving states how far above it the bridge passes, so it follows the bridge and lays nothing under it.
TEST_F(SplinePavingControllerTests, APavedRoadHasNoArmFromABridgeAndFollowsItsHeight)
{
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(40.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(road, Components::SplinePaving{});
    const ECS::EntityHandle bridge = CreateMember({Vector3(20.0f, 3.0f, -20.0f), Vector3(20.0f, 3.0f, 20.0f)}, false,
                                                  Components::SplineNetworkMemberKind::Road);
    UpdateFrames();

    const PavingWorld pavings = GatherSampled(m_World);
    ASSERT_EQ(pavings.Sources.size(), 1u);
    EXPECT_TRUE(pavings.Sources[0].Arms.empty());
    EXPECT_EQ(pavings.Splines.size(), 2u);

    const auto expectAbove = [this, road](float32 meters)
    {
        const PavingStatus* status = m_Controllers.PavingStatusOf(road);
        ASSERT_NE(status, nullptr);
        ASSERT_EQ(status->Junctions.size(), 1u);
        EXPECT_EQ(status->Junctions[0].State, PavingJunctionState::HeightsDiffer);
        EXPECT_NEAR(status->Junctions[0].RoadAboveMeters, meters, 1.0e-3f);
    };
    ASSERT_NO_FATAL_FAILURE(expectAbove(3.0f));
    MovePoints(bridge, std::array{Vector3(20.0f, 5.0f, -20.0f), Vector3(20.0f, 5.0f, 20.0f)});
    UpdateFrames();
    ASSERT_NO_FATAL_FAILURE(expectAbove(5.0f));
}

// A drag writes the splines while the worker plans.
TEST_F(SplinePavingControllerTests, ThePlanReadsTheRoadsAsTheyWereWhenTheyWereCopied)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                 Components::SplineNetworkMemberKind::Road);
    UpdateFrames();
    PavingWorld copied = GatherPavings(m_World);
    PavingWorld before = copied;
    SamplePavingRoads(before);

    CopyRoads(copied);
    auto& splines = SplineECS::SplineService::Get();
    const auto* spline = m_World.GetComponent<Components::SplineComponent>(square);
    const SplineECS::SplineHandle handle(spline->SplineDataIndex, spline->SplineDataGeneration);
    splines.GetSplineData(handle)->SetPointPosition(0, Vector3(-30.0f, 0.0f, -30.0f));
    splines.RebuildCache(handle);
    SamplePavingRoads(copied);

    const SplineGeometry::AreaRing& expected = before.Sources[0].Outline;
    const SplineGeometry::AreaRing& outline = copied.Sources[0].Outline;
    ASSERT_EQ(expected.size(), 4u);
    ASSERT_EQ(outline.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
    {
        EXPECT_FLOAT_EQ(outline[i].x, expected[i].x) << i;
        EXPECT_FLOAT_EQ(outline[i].y, expected[i].y) << i;
    }
}

TEST_F(SplinePavingControllerTests, ARoadsArmIsAsWideAsTheTopOfItsStrip)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    // The default Bevel: Width 2 with a 0.15 m inset, so its top ends at 0.85 of the 2 m width channel.
    m_World.AddComponentImmediate(road, Components::SplineExtrude{});
    UpdateFrames();

    const PavingWorld bevel = GatherSampled(m_World);
    ASSERT_EQ(bevel.Sources.size(), 1u);
    ASSERT_FALSE(bevel.Sources[0].Arms.empty());
    for (const SplineGeometry::PavedArmStation& station : bevel.Sources[0].Arms[0].Stations)
    {
        EXPECT_NEAR(station.HalfWidthLeft, 1.7f, 1.0e-4f);
        EXPECT_NEAR(station.HalfWidthRight, 1.7f, 1.0e-4f);
    }

    // A flat profile has no inset: its top is the whole width channel.
    auto* strip = m_World.GetComponentForWrite<Components::SplineExtrude>(road);
    strip->EdgeDrop = 0.0f;
    strip->EdgeInset = 0.0f;
    const PavingWorld flat = GatherSampled(m_World);
    ASSERT_FALSE(flat.Sources[0].Arms.empty());
    for (const SplineGeometry::PavedArmStation& station : flat.Sources[0].Arms[0].Stations)
        EXPECT_NEAR(station.HalfWidthLeft, 2.0f, 1.0e-4f);
    EXPECT_NE(bevel.Splines, flat.Splines) << "the gate does not see the strip's profile";
}

TEST_F(SplinePavingControllerTests, ARoadsStripStopsUnderTheRegionAndGoesOnPastIt)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    // 40 m of road: one chunk whole, one chunk on each side of the square once the region takes
    // the crossing over.
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);

    UpdateFrames();

    EXPECT_EQ(Status(road).State, BuildState::Built);
    EXPECT_EQ(ChunkCountUnder(road), 2u);
    // The road's strip stops on the square's rim, so no band: the square's lid and its border.
    EXPECT_EQ(ChunkCountUnder(square), 2u);

    m_World.RemoveComponentImmediate<Components::SplinePaving>(square);
    UpdateFrames();

    EXPECT_EQ(ChunkCountUnder(road), 1u);
}

// A road runs through a square under the default Blend. Its strip stops on the square's rim, so the band
// has no depth and the seam draws as a hard cut: each junction says so, and only under Blend.
TEST_F(SplinePavingControllerTests, ARoadWhoseStripStopsOnTheRimReadsAHardCutSeamAtItsJunctions)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);

    UpdateFrames();

    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    ASSERT_FALSE(status->Junctions.empty());
    for (const PavingJunctionStatus& junction : status->Junctions)
    {
        EXPECT_EQ(junction.State, PavingJunctionState::Paved);
        EXPECT_TRUE(junction.SeamDrawsHardCut) << "junction " << junction.NodeId;
    }
    ASSERT_TRUE(status->SeamPatternSymmetry.has_value()) << "the road takes the square's Seam";
    EXPECT_EQ(*status->SeamPatternSymmetry, MaterialPatternSymmetry::None) << "an unset material has no symmetry";
    EXPECT_FALSE(status->SeamPatternMixed);
    EXPECT_EQ(status->SeamMaterialPaving, square) << "the square's Material draws the seams";

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->Seam = Components::SplinePavingSeam::JointLine;
    UpdateFrames();

    status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    for (const PavingJunctionStatus& junction : status->Junctions)
        EXPECT_FALSE(junction.SeamDrawsHardCut) << "a Joint Line is what the setting says";
}

// Road B ends on road A, and both carry a crown. Where each strip stops at the junction, its top
// lies at the lid's height across its whole width: the crown runs out before the paving.
TEST_F(SplinePavingControllerTests, ACrownedRoadMeetsTheJunctionLidFlushAcrossItsWidth)
{
    CreateFlatTerrain();
    const ECS::EntityHandle roadA = CreateMember({Vector3(-18.0f, 0.0f, 0.0f), Vector3(18.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle roadB = CreateMember({Vector3(0.0f, 0.0f, 18.0f), Vector3(0.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    m_World.AddComponentImmediate(roadA, crown);
    m_World.AddComponentImmediate(roadB, crown);
    m_World.AddComponentImmediate(roadA, Components::SplinePaving{});

    UpdateFrames();

    ASSERT_EQ(Status(roadA).State, BuildState::Built);
    ASSERT_EQ(Status(roadB).State, BuildState::Built);
    const std::vector<const Mesh*> lids = ChunkMeshesUnder(roadA, "_Lid");
    ASSERT_EQ(lids.size(), 1u);
    const float32 lidY = HighestY(*lids[0]);

    for (const auto& [road, axis] : {std::pair(roadA, 0u), std::pair(roadB, 2u)})
    {
        const std::vector<Vector3> ring = StripTopNearestNode(road, axis);
        ASSERT_GE(ring.size(), 3u) << "the crown's edges and its apex";
        for (const Vector3& point : ring)
            EXPECT_NEAR(point.y, lidY, 2.0e-3f) << "road " << road.ToString() << " at (" << point.x << ", " << point.z << ")";
    }
}

// Road B ends on road A, which paves the junction. Every strip cap vertex has a lid vertex on it with
// the strip's UV, and within half a meter of road A's centerline the lid's U is road A's arc length.
TEST_F(SplinePavingControllerTests, TheJunctionLidContinuesEachRoadsGridFromItsStrip)
{
    CreateFlatTerrain();
    const ECS::EntityHandle roadA = CreateMember({Vector3(-18.0f, 0.0f, 0.0f), Vector3(18.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle roadB = CreateMember({Vector3(0.0f, 0.0f, 18.0f), Vector3(0.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    crown.TilesPerMetreU = 0.5f;
    crown.TilesPerMetreV = 0.5f;
    m_World.AddComponentImmediate(roadA, crown);
    m_World.AddComponentImmediate(roadB, crown);
    m_World.AddComponentImmediate(roadA, Components::SplinePaving{});

    UpdateFrames();

    ASSERT_EQ(Status(roadA).State, BuildState::Built);
    ASSERT_EQ(Status(roadB).State, BuildState::Built);
    const std::vector<const Mesh*> lids = ChunkMeshesUnder(roadA, "_Lid");
    ASSERT_EQ(lids.size(), 1u);
    const std::vector<Vertex>& lid = lids[0]->Vertices;
    // Road B's band, 4 m deep at these tiles, is cut from the lid: it keeps road B's UV and mixes in
    // road A's by the weight in its vertex alpha.
    const std::vector<const Mesh*> bands = ChunkMeshesUnder(roadA, "_Band");
    ASSERT_EQ(bands.size(), 1u);
    const Mesh& band = *bands[0];
    ASSERT_EQ(band.Color0.size(), band.Vertices.size() * 4u);

    // Road A rises from x = -18, road B from z = 18.
    for (const auto& [road, axis, startAt, rises] :
         {std::tuple(roadA, 0u, -18.0f, 1.0f), std::tuple(roadB, 2u, 18.0f, -1.0f)})
    {
        const std::vector<Vertex> cap = StripTopVerticesNearestNode(road, axis);
        ASSERT_GE(cap.size(), 3u) << "the crown's edges and its apex";
        for (const Vertex& strip : cap)
        {
            const float32 arcLength = (strip.Position[axis] - startAt) * rises;
            EXPECT_NEAR(strip.TexCoords[0], arcLength * crown.TilesPerMetreU, kSameUVTiles)
                << "road " << road.ToString() << ": the strip's U is its arc length up to the cap";
            float32 closest = std::numeric_limits<float32>::max();
            for (const Vertex& vertex : lid)
            {
                if (std::hypot(vertex.Position[0] - strip.Position[0], vertex.Position[2] - strip.Position[2]) >
                    kSamePointMeters)
                    continue;
                closest = std::min(closest, std::hypot(vertex.TexCoords[0] - strip.TexCoords[0],
                                                       vertex.TexCoords[1] - strip.TexCoords[1]));
            }
            for (size_t v = 0; v < band.Vertices.size(); ++v)
            {
                const Vertex& vertex = band.Vertices[v];
                if (std::hypot(vertex.Position[0] - strip.Position[0], vertex.Position[2] - strip.Position[2]) >
                    kSamePointMeters)
                    continue;
                closest = std::min(closest, std::hypot(vertex.TexCoords[0] - strip.TexCoords[0],
                                                       vertex.TexCoords[1] - strip.TexCoords[1]));
                EXPECT_LE(band.Color0[v * 4u + 3u], kSameUVTiles)
                    << "the band reaches the strip at (" << strip.Position[0] << ", " << strip.Position[2]
                    << "): its other grid steps at the cap";
            }
            EXPECT_LE(closest, kSameUVTiles) << "road " << road.ToString() << " cap vertex at (" << strip.Position[0] << ", "
                                             << strip.Position[2] << ")";
        }
    }

    uint32 nearCenterline = 0;
    for (const Vertex& vertex : lid)
    {
        if (std::abs(vertex.Position[2]) > kNearCenterlineMeters)
            continue;
        ++nearCenterline;
        EXPECT_NEAR(vertex.TexCoords[0], (vertex.Position[0] + 18.0f) * crown.TilesPerMetreU, kSameUVTiles)
            << "lid vertex at x " << vertex.Position[0];
    }
    EXPECT_GT(nearCenterline, 0u);
}

// A road yields to a through road under the default Blend seam. The band cut from the lid draws with a
// copy of the lid's material that has the UV1 crossfade on, so its pixels mix in the through road's grid.
TEST_F(SplinePavingControllerTests, TheSeamBandDrawsTheLidsMaterialWithTheUV1Crossfade)
{
    CreateFlatTerrain();
    const ECS::EntityHandle roadA = CreateMember({Vector3(-18.0f, 0.0f, 0.0f), Vector3(18.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle roadB = CreateMember({Vector3(0.0f, 0.0f, 18.0f), Vector3(0.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    m_World.AddComponentImmediate(roadA, crown);
    m_World.AddComponentImmediate(roadB, crown);
    m_World.AddComponentImmediate(roadA, Components::SplinePaving{});

    UpdateFrames();

    ASSERT_EQ(Status(roadA).State, BuildState::Built);
    const std::optional<Components::MeshRenderer> lid = ChunkRendererUnder(roadA, "_Lid");
    const std::optional<Components::MeshRenderer> band = ChunkRendererUnder(roadA, "_Band");
    ASSERT_TRUE(lid.has_value());
    ASSERT_TRUE(band.has_value()) << "road B yields under Blend, so the lid has a band";
    const GUID lidMaterial = lid->materialAssetGuid.ToGuid();
    const GUID crossfade = GUID::Derive(lidMaterial, "spline-paving/seam-crossfade");
    EXPECT_EQ(band->materialAssetGuid.ToGuid(), crossfade);

    const Engine::Renderer::MaterialRegistry& materials = m_RenderServices.Materials().Registry();
    const Engine::Renderer::Material* lidEntry = materials.Find(lidMaterial);
    const Engine::Renderer::Material* bandEntry = materials.Find(crossfade);
    ASSERT_NE(lidEntry, nullptr);
    ASSERT_NE(bandEntry, nullptr) << "the band's material is registered";
    EXPECT_FALSE(Rendering::HasKeyword(lidEntry->GetVariantKey().materialKeywords, Rendering::MaterialKeyword::UV1Crossfade));
    EXPECT_TRUE(Rendering::HasKeyword(bandEntry->GetVariantKey().materialKeywords, Rendering::MaterialKeyword::UV1Crossfade));
}

// A world reset releases the meshes of the seam band with the lid's and the border's.
TEST_F(SplinePavingControllerTests, AWorldResetReleasesTheSeamBandsMesh)
{
    CreateFlatTerrain();
    const ECS::EntityHandle roadA = CreateMember({Vector3(-18.0f, 0.0f, 0.0f), Vector3(18.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle roadB = CreateMember({Vector3(0.0f, 0.0f, 18.0f), Vector3(0.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    m_World.AddComponentImmediate(roadA, crown);
    m_World.AddComponentImmediate(roadB, crown);
    m_World.AddComponentImmediate(roadA, Components::SplinePaving{});
    UpdateFrames();
    const std::optional<Components::MeshRenderer> lid = ChunkRendererUnder(roadA, "_Lid");
    const std::optional<Components::MeshRenderer> band = ChunkRendererUnder(roadA, "_Band");
    ASSERT_TRUE(lid.has_value());
    ASSERT_TRUE(band.has_value());

    m_World.Clear();
    UpdateFrames();

    const Rendering::MeshGPURegistry& registry = m_RenderServices.GetMeshGPURegistry();
    EXPECT_EQ(registry.Find(Rendering::MeshGPUHandle(lid->meshGpuHandleId)), nullptr);
    EXPECT_EQ(registry.Find(Rendering::MeshGPUHandle(band->meshGpuHandleId)), nullptr);
}

// A recipe's mesh keys derive from its entity's text form, so a rebuild finds the meshes again under the
// same keys and the same GPU handles.
TEST_F(SplinePavingControllerTests, ARebuildFindsTheMeshesAgainUnderKeysOfTheEntitysText)
{
    CreateFlatTerrain();
    const ECS::EntityHandle roadA = CreateMember({Vector3(-18.0f, 0.0f, 0.0f), Vector3(18.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle roadB = CreateMember({Vector3(0.0f, 0.0f, 18.0f), Vector3(0.0f, 0.0f, 0.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    m_World.AddComponentImmediate(roadA, crown);
    m_World.AddComponentImmediate(roadB, crown);
    m_World.AddComponentImmediate(roadA, Components::SplinePaving{});
    UpdateFrames();

    const Rendering::MeshGPUKey lidKey{
        GUID::Derive(GUID::Null(), "engine/mesh/spline-paving-lid/" + roadA.ToString()), 0u};
    const Rendering::MeshGPUKey stripKey{GUID::Derive(GUID::Null(), "engine/mesh/spline-extrude/" + roadA.ToString()),
                                         0u};
    const Rendering::MeshGPURegistry& registry = m_RenderServices.GetMeshGPURegistry();
    const std::optional<Components::MeshRenderer> lid = ChunkRendererUnder(roadA, "_Lid");
    ASSERT_TRUE(lid.has_value());
    const Rendering::MeshGPUHandle strip = registry.FindHandle(stripKey);
    ASSERT_TRUE(strip.IsValid()) << "the road's strip is keyed by " << roadA.ToString();
    EXPECT_EQ(static_cast<uint64>(registry.FindHandle(lidKey)), lid->meshGpuHandleId);
    const Rendering::MeshGPUEntry* builtStrip = registry.Find(strip);
    ASSERT_TRUE(builtStrip && builtStrip->cpuMesh);
    const float32 builtTop = HighestY(*builtStrip->cpuMesh);

    constexpr float32 kCrownRiseStep = 0.05f;
    m_World.GetComponentForWrite<Components::SplineExtrude>(roadA)->CrownRise += kCrownRiseStep;
    UpdateFrames();

    const std::optional<Components::MeshRenderer> rebuiltLid = ChunkRendererUnder(roadA, "_Lid");
    ASSERT_TRUE(rebuiltLid.has_value());
    EXPECT_EQ(rebuiltLid->meshGpuHandleId, lid->meshGpuHandleId);
    EXPECT_EQ(static_cast<uint64>(registry.FindHandle(lidKey)), lid->meshGpuHandleId);
    EXPECT_EQ(registry.FindHandle(stripKey), strip);
    const Rendering::MeshGPUEntry* rebuiltStrip = registry.Find(strip);
    ASSERT_TRUE(rebuiltStrip && rebuiltStrip->cpuMesh);
    EXPECT_NEAR(HighestY(*rebuiltStrip->cpuMesh), builtTop + kCrownRiseStep, kHeightToleranceMeters)
        << "the strip under its key holds the raised crown only after a rebuild";
}

// A road ends inside a square, which paves the mouth. The road's grid fills the mouth's arcs and is cut
// on the square's rim; inside the rim the lid keeps the square's own grid.
TEST_F(SplinePavingControllerTests, TheRoadsGridFillsTheSquaresMouthAndStopsOnItsRim)
{
    constexpr float32 kRimX = -10.0f;
    // Past the top of the road's strip (4/3 m from its centerline) and inside the mouth's arcs.
    constexpr float32 kBesideTopMeters = 1.5f;
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-30.0f, 0.0f, 0.0f), Vector3(-4.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    crown.ConformMode = Components::SplinePlacementConform::None;
    crown.TilesPerMetreU = 0.5f;
    crown.TilesPerMetreV = 0.5f;
    m_World.AddComponentImmediate(road, crown);

    UpdateFrames();

    ASSERT_EQ(Status(square).State, BuildState::Built);
    // The road's band beside the rim is cut from the lid.
    const std::vector<const Mesh*> lids = LidAndBandMeshesUnder(square);
    ASSERT_EQ(lids.size(), 2u);
    uint32 onRim = 0;
    uint32 inMouthArcs = 0;
    for (const Mesh* mesh : lids)
    {
        for (const Vertex& vertex : mesh->Vertices)
        {
            // The road rises from x = -30; the square's own U is x.
            const float32 x = vertex.Position[0];
            if (std::abs(vertex.TexCoords[0] - (x + 30.0f) * crown.TilesPerMetreU) > kSameUVTiles)
                continue;
            EXPECT_LE(x, kRimX + kSamePointMeters) << "the road's grid at (" << x << ", " << vertex.Position[2] << ")";
            onRim += std::abs(x - kRimX) <= kSamePointMeters ? 1u : 0u;
            inMouthArcs += x < kRimX - kSamePointMeters && std::abs(vertex.Position[2]) > kBesideTopMeters ? 1u : 0u;
        }
    }
    EXPECT_GT(onRim, 0u) << "the cut lies on the rim";
    EXPECT_GT(inMouthArcs, 0u) << "the road's grid fills the arcs beside its top";
    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    for (const PavingJunctionStatus& junction : status->Junctions)
        EXPECT_FALSE(junction.SeamDrawsHardCut) << "the band has depth inside the mouth";
}

// Two roads of equal width cross. Where their tops overlap, the lid takes the longer road's grid, in
// either creation order.
TEST_F(SplinePavingControllerTests, TheLongerOfTwoEqualRoadsGivesTheLidItsGridInEitherCreationOrder)
{
    constexpr float32 kSecondCrossingZ = 100.0f;
    const ECS::EntityHandle longerFirst = CreateMember({Vector3(-30.0f, 0.0f, 0.0f), Vector3(30.0f, 0.0f, 0.0f)},
                                                       false, Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle shorterAfter = CreateMember({Vector3(0.0f, 0.0f, -20.0f), Vector3(0.0f, 0.0f, 20.0f)},
                                                        false, Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle shorterFirst =
        CreateMember({Vector3(0.0f, 0.0f, kSecondCrossingZ - 20.0f), Vector3(0.0f, 0.0f, kSecondCrossingZ + 20.0f)},
                     false, Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle longerAfter =
        CreateMember({Vector3(-30.0f, 0.0f, kSecondCrossingZ), Vector3(30.0f, 0.0f, kSecondCrossingZ)}, false,
                     Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude crown{};
    crown.Profile = Components::SplineExtrudeProfile::Crown;
    crown.ConformMode = Components::SplinePlacementConform::None;
    crown.TilesPerMetreU = 0.5f;
    crown.TilesPerMetreV = 0.5f;
    for (const ECS::EntityHandle road : {longerFirst, shorterAfter, shorterFirst, longerAfter})
        m_World.AddComponentImmediate(road, crown);
    m_World.AddComponentImmediate(longerFirst, Components::SplinePaving{});
    m_World.AddComponentImmediate(longerAfter, Components::SplinePaving{});

    UpdateFrames();

    // Each longer road rises from x = -30 along its crossing's z.
    for (const auto& [longer, z] : {std::tuple(longerFirst, 0.0f), std::tuple(longerAfter, kSecondCrossingZ)})
    {
        ASSERT_EQ(Status(longer).State, BuildState::Built);
        const std::vector<const Mesh*> lids = ChunkMeshesUnder(longer, "_Lid");
        ASSERT_EQ(lids.size(), 1u);
        uint32 nearCenterline = 0;
        for (const Vertex& vertex : lids[0]->Vertices)
        {
            if (std::abs(vertex.Position[2] - z) > kNearCenterlineMeters)
                continue;
            ++nearCenterline;
            EXPECT_NEAR(vertex.TexCoords[0], (vertex.Position[0] + 30.0f) * crown.TilesPerMetreU, kSameUVTiles)
                << "road " << longer.ToString() << ": lid vertex at x " << vertex.Position[0];
        }
        EXPECT_GT(nearCenterline, 0u) << "road " << longer.ToString();
    }
}

// The square owns its approaches: a road that grades gets the square's grass clear and paint from the
// rim to the approach stop, and a road that owns its ground keeps its own.
TEST_F(SplinePavingControllerTests, ASquareOnOwnsClearsTheApproachesOfARoadThatGradesAndNotOfOneThatOwns)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    ASSERT_EQ(Components::ResolveGroundAuthority(strip), Components::SplineGroundAuthority::Grades);
    m_World.AddComponentImmediate(road, strip);

    UpdateFrames();

    const std::vector<ApproachPiece> approaches = ApproachesUnder(square);
    ASSERT_EQ(approaches.size(), 2u);
    for (const ApproachPiece& piece : approaches)
    {
        EXPECT_FALSE(piece.Grades) << "a road that grades keeps its own grade on its arm";
        const std::vector<Spline::SplineControlPoint>& points = piece.Points;
        ASSERT_GE(points.size(), 2u);
        EXPECT_NEAR(std::abs(points.front().Position.x), 10.0f, 1e-3f) << "an approach starts at the node on the rim";
        EXPECT_GT(std::abs(points.back().Position.x), 11.0f) << "and reaches out past the rim to the stop";
        EXPECT_LT(std::abs(points.back().Position.x), 20.0f);
        const Components::SplinePaving paving{};
        EXPECT_GE(points.front().Radius, 0.5f * strip.Width + paving.BorderWidth + paving.MouthRadius)
            << "and covers the curb and the mouth's arcs";
    }

    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->GroundAuthority =
        Components::SplineGroundAuthority::Owns;
    UpdateFrames();
    EXPECT_TRUE(ApproachesUnder(square).empty()) << "a road that owns its ground clears its own arm";

    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->GroundAuthority =
        Components::SplineGroundAuthority::Auto;
    UpdateFrames();
    EXPECT_EQ(ApproachesUnder(square).size(), 2u);
}

TEST_F(SplinePavingControllerTests, ASquareOnNoneLaysNoApproachPieces)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);
    UpdateFrames();
    ASSERT_EQ(ApproachesUnder(square).size(), 2u);

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->GroundAuthority =
        Components::SplineGroundAuthority::None;
    UpdateFrames();

    EXPECT_TRUE(ApproachesUnder(square).empty());
    EXPECT_EQ(ChunkCountUnder(square), 2u) << "the paving itself still builds";
}

// A ring road with a corner inside the square runs through the square and out along each leg: each
// arm's piece starts where the arm leaves the rim and runs to the arm's stop.
TEST_F(SplinePavingControllerTests, AnArmThatRunsThroughTheSquareGetsAPieceFromTheRimToItsStop)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle ring = CreateMember({Vector3(6.0f, 0.0f, 6.0f), Vector3(16.0f, 0.0f, 6.0f),
                                                 Vector3(16.0f, 0.0f, 16.0f), Vector3(6.0f, 0.0f, 16.0f)},
                                                true, Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(ring, strip);

    UpdateFrames();

    const std::vector<ApproachPiece> approaches = ApproachesUnder(square);
    ASSERT_EQ(approaches.size(), 2u);
    for (const ApproachPiece& piece : approaches)
    {
        ASSERT_GE(piece.Points.size(), 2u);
        const Vector3 start = piece.Points.front().Position;
        const Vector3 end = piece.Points.back().Position;
        // The leg along z = 6 leaves the rim at x = 10, and the leg along x = 6 at z = 10.
        const bool alongX = std::abs(start.z - 6.0f) < 1e-3f;
        EXPECT_NEAR(alongX ? start.x : start.z, 10.0f, 1e-3f) << "the piece starts on the rim";
        EXPECT_GT(alongX ? end.x : end.z, 13.0f) << "and reaches the stop past the mouth";
        EXPECT_NEAR(alongX ? end.z : end.x, 6.0f, 1e-3f);
    }
}

// A road that ends past the rim, before its stop, gets a piece from the rim to its end.
TEST_F(SplinePavingControllerTests, ARoadThatEndsPastTheRimGetsAPieceToItsEnd)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(12.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);

    UpdateFrames();

    const std::vector<ApproachPiece> approaches = ApproachesUnder(square);
    ASSERT_EQ(approaches.size(), 2u) << "the arm that ends the road has a piece too";
    const bool eastFirst = approaches[0].Points.back().Position.x > 0.0f;
    EXPECT_NEAR(approaches[eastFirst ? 0 : 1].Points.back().Position.x, 12.0f, 1e-3f);
}

// Under a road that does not grade its own ground, the square grades the arm: the piece carries the
// square's flatten and claim.
TEST_F(SplinePavingControllerTests, ASquareOnOwnsGradesTheApproachesOfARoadOnNone)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    strip.GroundAuthority = Components::SplineGroundAuthority::None;
    m_World.AddComponentImmediate(road, strip);

    UpdateFrames();

    const std::vector<ApproachPiece> approaches = ApproachesUnder(square);
    ASSERT_EQ(approaches.size(), 2u);
    for (const ApproachPiece& piece : approaches)
        EXPECT_TRUE(piece.Grades);
}

// The pieces take the square's volume fade, weight and priority, and follow an edit of them.
TEST_F(SplinePavingControllerTests, AnApproachPieceTakesTheSquaresFalloffWeightAndPriority)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);
    UpdateFrames();

    auto* volume = m_World.GetComponentForWrite<Components::TerrainModifierVolume>(square);
    ASSERT_NE(volume, nullptr);
    volume->Falloff = 1.0f;
    volume->Weight = 0.5f;
    volume->Priority = 12.0f;
    UpdateFrames();

    const std::vector<ApproachPiece> approaches = ApproachesUnder(square);
    ASSERT_EQ(approaches.size(), 2u);
    for (const ApproachPiece& piece : approaches)
    {
        EXPECT_EQ(piece.Volume.Falloff, 1.0f);
        EXPECT_EQ(piece.Volume.Weight, 0.5f);
        EXPECT_EQ(piece.Volume.Priority, 12.0f);
    }
}

// The pieces read the world only when the approaches or an effect that they copy changes.
TEST_F(SplinePavingControllerTests, ApproachPiecesReadTheWorldOnlyWhenTheirInputsChange)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    UpdateFrames();
    ASSERT_NE(m_World.GetComponent<Components::TerrainGrassEffect>(square), nullptr);
    const PavingApproach approach{.Owner = square,
                                  .Points = {Vector3(10.0f, 0.0f, 0.0f), Vector3(14.0f, 0.0f, 0.0f)},
                                  .HalfWidths = {3.0f, 3.0f}};
    const std::span<const PavingApproach> approaches(&approach, 1);
    PavingApproachGround ground;
    // The second frame sees the pieces that the first one laid.
    UpdateApproachGround(ground, approaches, 1);
    UpdateApproachGround(ground, approaches, 1);
    ASSERT_EQ(ApproachesUnder(square).size(), 1u);
    const uint32 reads = ground.ReadsForTests();

    for (uint32 i = 0; i < kMaxUpdates; ++i)
        UpdateApproachGround(ground, approaches, 1);
    EXPECT_EQ(ground.ReadsForTests(), reads) << "an idle frame reads nothing";

    m_World.GetComponentForWrite<Components::TerrainGrassEffect>(square)->HeightScale = 0.5f;
    UpdateApproachGround(ground, approaches, 1);
    EXPECT_GT(ground.ReadsForTests(), reads) << "an edit of the square's grass";
    UpdateApproachGround(ground, approaches, 1);
    UpdateApproachGround(ground, approaches, 1);
    const uint32 settled = ground.ReadsForTests();
    UpdateApproachGround(ground, approaches, 2);
    EXPECT_GT(ground.ReadsForTests(), settled) << "a new set of approaches";

    UpdateApproachGround(ground, approaches, 2);
    ECS::EntityHandle laid{};
    m_World.Query<ECS::Read<Components::TerrainModifierVolume>, ECS::Read<Components::Parent>>().Each(
        [&laid, square](ECS::EntityHandle entity, const Components::TerrainModifierVolume&, const Components::Parent& link)
        { laid = link.Entity == square ? entity : laid; });
    m_World.DestroyEntityImmediate(laid);
    UpdateApproachGround(ground, approaches, 2);
    EXPECT_EQ(ApproachesUnder(square).size(), 1u) << "a piece removed from the world is laid again";
    ground.Shutdown(m_World);
}

// A road with a verge builds it beside its strip, chunk for chunk, and the square's curb leaves out its
// end faces where the road leaves the square: two per mouth, four points each.
TEST_F(SplinePavingControllerTests, ARoadsVergeIsBuiltBesideItsStripAndTheCurbMeetsItWithNoEndFace)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);
    UpdateFrames();
    const std::vector<const Mesh*> cappedCurb = ChunkMeshesUnder(square, "_Border");
    ASSERT_EQ(cappedCurb.size(), 1u);
    const size_t cappedVertices = cappedCurb[0]->Vertices.size();
    EXPECT_TRUE(ChunkMeshesUnder(road, "_Verge_").empty());

    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->Verge = true;
    UpdateFrames();

    EXPECT_EQ(Status(road).State, BuildState::Built);
    EXPECT_EQ(ChunkMeshesUnder(road, "_Verge_").size(), 2u);
    EXPECT_EQ(ChunkCountUnder(road), 4u);
    const std::vector<const Mesh*> curb = ChunkMeshesUnder(square, "_Border");
    ASSERT_EQ(curb.size(), 1u);
    EXPECT_EQ(cappedVertices - curb[0]->Vertices.size(), 16u);

    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->Verge = false;
    UpdateFrames();
    EXPECT_EQ(ChunkCountUnder(road), 2u);
}

// A verge switched on beside two pavings takes the curb material of the first paving along the road;
// a verge whose Material is set keeps it.
TEST_F(SplinePavingControllerTests, AVergeTakesTheCurbMaterialOfTheFirstPavingAlongTheRoad)
{
    const ECS::EntityHandle near = CreateSquare();
    // The squares stand far apart, so each paving builds its own region and curb.
    const ECS::EntityHandle far = CreateMember({Vector3(100.0f, 0.0f, -10.0f), Vector3(120.0f, 0.0f, -10.0f),
                                                Vector3(120.0f, 0.0f, 10.0f), Vector3(100.0f, 0.0f, 10.0f)},
                                               true, Components::SplineNetworkMemberKind::Area);
    Components::SplinePaving nearPaving{};
    nearPaving.BorderMaterial = TestMaterial(1);
    m_World.AddComponentImmediate(near, nearPaving);
    Components::SplinePaving farPaving{};
    farPaving.BorderMaterial = TestMaterial(2);
    m_World.AddComponentImmediate(far, farPaving);
    const ECS::EntityHandle road = CreateMember({Vector3(130.0f, 0.0f, 0.0f), Vector3(-20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);
    UpdateFrames();

    Components::SplineExtrude empty{};
    m_Controllers.PrefillVergeMaterial(m_World, road, empty);
    EXPECT_EQ(empty.VergeMaterial, TestMaterial(2)) << "the road reaches the far square first";
    Components::SplineExtrude set{};
    set.VergeMaterial = TestMaterial(3);
    m_Controllers.PrefillVergeMaterial(m_World, road, set);
    EXPECT_EQ(set.VergeMaterial, TestMaterial(3));
}

// With the verge off, a road and the square it enters build these meshes, to the byte: the curb is
// capped at the throat and the road has no verge.
TEST_F(SplinePavingControllerTests, ARoadWithNoVergeBuildsACappedCurbAndNoVerge)
{
    // libm trigonometry rounds differently on arm64 and x86-64, so the square pins each architecture; the road pins one value.
#if defined(__aarch64__) || defined(_M_ARM64)
    constexpr uint64 kSquareDigest = 0xcc63a8f99fcd675eull;
#else
    constexpr uint64 kSquareDigest = 0x781ec98107ce2bb7ull;
#endif
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);
    UpdateFrames();

    EXPECT_EQ(ChunkDigestUnder(square), kSquareDigest) << std::hex << ChunkDigestUnder(square);
    EXPECT_EQ(ChunkDigestUnder(road), 0x973fd0a1fc5bb035ull) << std::hex << ChunkDigestUnder(road);
}

TEST_F(SplinePavingControllerTests, TwoRoadsCrossingPaveItOnceAndTheShorterReadsPavedByTheLonger)
{
    const ECS::EntityHandle longer = CreateMember({Vector3(-30.0f, 0.0f, 0.0f), Vector3(30.0f, 0.0f, 0.0f)}, false,
                                                  Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle shorter = CreateMember({Vector3(0.0f, 0.0f, -20.0f), Vector3(0.0f, 0.0f, 20.0f)}, false,
                                                   Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(longer, Components::SplinePaving{});
    m_World.AddComponentImmediate(shorter, Components::SplinePaving{});

    UpdateFrames();

    const PavingStatus* owner = m_Controllers.PavingStatusOf(longer);
    const PavingStatus* pavedBy = m_Controllers.PavingStatusOf(shorter);
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(pavedBy, nullptr);
    EXPECT_EQ(owner->Role, PavingRole::Owns);
    ASSERT_EQ(owner->Junctions.size(), 1u);
    EXPECT_EQ(owner->Junctions[0].State, PavingJunctionState::Paved);
    EXPECT_EQ(owner->Junctions[0].Road, shorter);
    EXPECT_NEAR(owner->Junctions[0].RoadMeters, 20.0f, 0.05f) << "the crossing lies halfway along the shorter road";
    EXPECT_EQ(pavedBy->Role, PavingRole::PavedBy);
    EXPECT_EQ(pavedBy->PavedBy, longer);
    ASSERT_EQ(pavedBy->Junctions.size(), 1u);
    EXPECT_EQ(pavedBy->Junctions[0].State, PavingJunctionState::PavedByOther);
    EXPECT_EQ(pavedBy->Junctions[0].PavedBy, longer);
    EXPECT_TRUE(pavedBy->Notices.empty());
}

TEST_F(SplinePavingControllerTests, ARoadLeftOutOfARoadsPavingReadsLeftOutAtTheCrossing)
{
    // The paved road's arm toward -Z comes first at the crossing, before either arm of the road left out.
    const ECS::EntityHandle paved = CreateMember({Vector3(0.0f, 0.0f, -30.0f), Vector3(0.0f, 0.0f, 30.0f)}, false,
                                                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle leftOut = CreateMember({Vector3(-20.0f, 0.0f, 0.0f), Vector3(20.0f, 0.0f, 0.0f)}, false,
                                                   Components::SplineNetworkMemberKind::Road);
    Components::SplinePaving paving{};
    paving.Members[0] = {leftOut, Components::SplinePavingMemberMode::Ignore};
    paving.MemberCount = 1;
    m_World.AddComponentImmediate(paved, paving);

    UpdateFrames();

    const PavingStatus* status = m_Controllers.PavingStatusOf(paved);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Junctions.size(), 1u);
    EXPECT_EQ(status->Junctions[0].Road, leftOut);
    EXPECT_EQ(status->Junctions[0].State, PavingJunctionState::Ignored);
}

TEST_F(SplinePavingControllerTests, ARoadAboveASquareThatOwnsItsGroundIsPavedIntoIt)
{
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.GroundAuthority = Components::SplineGroundAuthority::Owns;
    m_World.AddComponentImmediate(square, paving);
    // The road's end lies inside the square's rim, half a meter above it.
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.5f, 0.0f), Vector3(-4.0f, 0.5f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);

    UpdateFrames();

    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Junctions.size(), 1u);
    EXPECT_EQ(status->Junctions[0].Road, road);
    EXPECT_EQ(status->Junctions[0].State, PavingJunctionState::Paved);
    EXPECT_TRUE(status->Notices.empty());
    const PavingWorld paved = GatherSampled(m_World);
    ASSERT_EQ(paved.Sources.size(), 1u);
    EXPECT_TRUE(paved.Sources[0].UnpavedRoads.empty());
}

TEST_F(SplinePavingControllerTests, ARoadAboveASquareThatGradesItsGroundIsPavedIntoIt)
{
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.GroundAuthority = Components::SplineGroundAuthority::Grades;
    m_World.AddComponentImmediate(square, paving);
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.5f, 0.0f), Vector3(-4.0f, 0.5f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);

    UpdateFrames();

    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Junctions.size(), 1u);
    EXPECT_EQ(status->Junctions[0].Road, road);
    EXPECT_EQ(status->Junctions[0].State, PavingJunctionState::Paved);
    EXPECT_TRUE(status->Notices.empty());
}

TEST_F(SplinePavingControllerTests, ASplitLevelRuleKeepsARoadOutOfASquareThatOwnsItsGround)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.5f, 0.0f), Vector3(-4.0f, 0.5f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    // The road meets the rim 30 m along itself and 70 m along the square.
    Components::SplineNetworkOverrides overrides{};
    overrides.Records[0] = {square, 30.0f, 70.0f, Components::SplineNodeRule::SplitLevel, {}};
    m_World.AddComponentImmediate(road, overrides);

    UpdateFrames();

    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Junctions.size(), 1u);
    EXPECT_EQ(status->Junctions[0].Road, road);
    EXPECT_EQ(status->Junctions[0].State, PavingJunctionState::HeightsDiffer);
}

TEST_F(SplinePavingControllerTests, ARoadAboveASquareThatLeavesTheGroundIsNotPavedAndTheNoticeNamesBothFixes)
{
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.GroundAuthority = Components::SplineGroundAuthority::None;
    m_World.AddComponentImmediate(square, paving);
    // The road's end lies inside the square's rim, half a meter above it.
    CreateMember({Vector3(-40.0f, 0.5f, 0.0f), Vector3(-4.0f, 0.5f, 0.0f)}, false,
                 Components::SplineNetworkMemberKind::Road);

    UpdateFrames();

    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Junctions.size(), 1u);
    EXPECT_EQ(status->Junctions[0].State, PavingJunctionState::HeightsDiffer);
    EXPECT_NEAR(status->Junctions[0].RoadAboveMeters, 0.5f, 1.0e-3f);
    ASSERT_EQ(status->Notices.size(), 1u);
    EXPECT_NE(status->Notices[0].find("0.5 m above"), std::string::npos) << status->Notices[0];
    EXPECT_NE(status->Notices[0].find("Join at Grade to pave"), std::string::npos) << status->Notices[0];
}

TEST_F(SplinePavingControllerTests, ARoadAboveASquareThatLeavesTheGroundIsCutOutOfTheLidAlongItsStrip)
{
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.GroundAuthority = Components::SplineGroundAuthority::None;
    m_World.AddComponentImmediate(square, paving);
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.5f, 0.0f), Vector3(-4.0f, 0.5f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    UpdateFrames();

    const PavingWorld paved = GatherSampled(m_World);

    ASSERT_EQ(paved.Sources.size(), 1u);
    const PavingSource& source = paved.Sources[0];
    EXPECT_EQ(source.UnpavedRoads, std::vector<ECS::EntityHandle>{road});
    ASSERT_FALSE(source.Arms.empty());
    ASSERT_EQ(source.ArmRoads.size(), source.Arms.size());
    for (const ECS::EntityHandle armRoad : source.ArmRoads)
        EXPECT_EQ(armRoad, road);
    const PavingPlan plan = PlanPavings(paved.Sources);
    ASSERT_EQ(plan.SourceArms.size(), 1u);
    EXPECT_EQ(plan.SourceArms[0], std::vector<uint32>(source.Arms.size(), kNoPavedArm));
}

TEST_F(SplinePavingControllerTests, AClosedRoadCutOutIsCutAlongItsStripAndItsJunctionsReadCutOut)
{
    const ECS::EntityHandle square = CreateSquare();
    // A ring road across the square's west rim.
    const ECS::EntityHandle ring = CreateMember({Vector3(-15.0f, 0.0f, -4.0f), Vector3(-5.0f, 0.0f, -4.0f),
                                                 Vector3(-5.0f, 0.0f, 4.0f), Vector3(-15.0f, 0.0f, 4.0f)},
                                                true, Components::SplineNetworkMemberKind::Road);
    Components::SplinePaving paving{};
    paving.Members[0] = {ring, Components::SplinePavingMemberMode::Exclude};
    paving.MemberCount = 1;
    m_World.AddComponentImmediate(square, paving);
    UpdateFrames();

    const PavingWorld paved = GatherSampled(m_World);
    ASSERT_EQ(paved.Sources.size(), 1u);
    EXPECT_EQ(paved.Sources[0].UnpavedRoads, std::vector<ECS::EntityHandle>{ring});
    EXPECT_FALSE(paved.Sources[0].Arms.empty());
    const PavingStatus* status = m_Controllers.PavingStatusOf(square);
    ASSERT_NE(status, nullptr);
    ASSERT_FALSE(status->Junctions.empty());
    for (const PavingJunctionStatus& junction : status->Junctions)
        EXPECT_EQ(junction.State, PavingJunctionState::CutOut);
}

// The square paves the ground inside a closed road that lies in it, but not where it leaves that road out.
TEST_F(SplinePavingControllerTests, TheLidHasAHoleWhereItLeavesAClosedRoadOutFromTheStartOrAfterAnEdit)
{
    const ECS::EntityHandle square = CreateSquare();
    const auto createRingRoadAt = [this](float32 x)
    {
        return CreateMember({Vector3(x - 2.1f, 0.0f, -2.1f), Vector3(x + 2.1f, 0.0f, -2.1f),
                             Vector3(x + 2.1f, 0.0f, 2.1f), Vector3(x - 2.1f, 0.0f, 2.1f)},
                            true, Components::SplineNetworkMemberKind::Road);
    };
    const ECS::EntityHandle fromTheStart = createRingRoadAt(5.3f);
    const ECS::EntityHandle afterAnEdit = createRingRoadAt(-5.3f);
    Components::SplinePaving paving{};
    paving.Members[0] = {fromTheStart, Components::SplinePavingMemberMode::Exclude};
    paving.MemberCount = 1;
    m_World.AddComponentImmediate(square, paving);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    EXPECT_FALSE(LidCovers(square, 5.3f, 0.1f)) << "the first build paved the road that it leaves out";
    EXPECT_TRUE(LidCovers(square, -5.3f, 0.1f));
    EXPECT_TRUE(LidCovers(square, 0.2f, 0.1f));

    auto* edited = m_World.GetComponentForWrite<Components::SplinePaving>(square);
    edited->Members[1] = {afterAnEdit, Components::SplinePavingMemberMode::Exclude};
    edited->MemberCount = 2;
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    EXPECT_FALSE(LidCovers(square, 5.3f, 0.1f));
    EXPECT_FALSE(LidCovers(square, -5.3f, 0.1f)) << "the edit left the road paved";
    EXPECT_TRUE(LidCovers(square, 0.2f, 0.1f));
}

// Pavings that lie together far out share their frame, so a far lid has the precision of the same lid at the origin.
TEST_F(SplinePavingControllerTests, ASquareAndItsRoadFarOutBuildTheLidOfTheSamePairAtTheOrigin)
{
    const ECS::EntityHandle farSquare = CreatePavedSquareAndRoadAt(kFarPavings);
    UpdateFrames();
    ASSERT_EQ(Status(farSquare).State, BuildState::Built);
    const std::vector<Vertex> farLid = LidVerticesUnder(farSquare);

    // The far square stops being a paving, so the square at the origin plans in a frame of its own.
    m_World.RemoveComponentImmediate<Components::SplinePaving>(farSquare);
    const ECS::EntityHandle originSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{});
    UpdateFrames();
    ASSERT_EQ(Status(originSquare).State, BuildState::Built);
    const std::vector<Vertex> originLid = LidVerticesUnder(originSquare);

    // The lid's vertex order follows its plan, so each vertex is compared with the nearest vertex of the other lid.
    ASSERT_FALSE(originLid.empty());
    ASSERT_EQ(farLid.size(), originLid.size());
    EXPECT_LE(FarthestFromNearest(farLid, originLid), kFarLidToleranceMeters)
        << "a lid vertex of the far square is off the same lid at the origin";
    EXPECT_LE(FarthestFromNearest(originLid, farLid), kFarLidToleranceMeters)
        << "a lid vertex at the origin has no vertex of the far lid on it";
}

// A pair in the band keeps the bytes of its build in 32-bit world values beside a far pair, and the far pair builds
// the lid of the same pair at the origin: the literal is the band pair's digest at the base.
TEST_F(SplinePavingControllerTests, APairInTheBandKeepsItsBytesAndOneFarOutBuildsTheLidOfThePairAtTheOrigin)
{
    const ECS::EntityHandle bandSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{16000.37, 0.0, -9000.81});
    const ECS::EntityHandle farSquare = CreatePavedSquareAndRoadAt(kFarPavings);
    UpdateFrames();
    ASSERT_EQ(Status(bandSquare).State, BuildState::Built);
    ASSERT_EQ(Status(farSquare).State, BuildState::Built);

    const uint64 bandDigest = ChunkDigestUnder(bandSquare);
    EXPECT_EQ(bandDigest, 14718726823782973967ull) << "digest " << bandDigest;
    ExpectTheLidOfThePairAtTheOrigin({farSquare}, {bandSquare, farSquare});
}

// Far pavings on both sides of the origin do not meet, so each builds in a frame of its own.
TEST_F(SplinePavingControllerTests, FarPairsOnBothSidesOfTheOriginEachBuildTheLidOfThePairAtTheOrigin)
{
    const ECS::EntityHandle eastSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{300000.012, 0.0, 20.0});
    const ECS::EntityHandle westSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{-299999.987, 0.0, 20.0});
    UpdateFrames();
    ASSERT_EQ(Status(eastSquare).State, BuildState::Built);
    ASSERT_EQ(Status(westSquare).State, BuildState::Built);

    ExpectTheLidOfThePairAtTheOrigin({eastSquare, westSquare}, {eastSquare, westSquare});
}

// Two far squares 50 m apart on each side of the sector line at z = 300,544 m, each with its road, build the lid of
// the pair at the origin.
TEST_F(SplinePavingControllerTests, FarPairsOnEachSideOfASectorLineEachBuildTheLidOfThePairAtTheOrigin)
{
    const ECS::EntityHandle southSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{kFarPavings.X, 0.0, 300519.012});
    const ECS::EntityHandle northSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{kFarPavings.X, 0.0, 300569.012});
    UpdateFrames();
    ASSERT_EQ(Status(southSquare).State, BuildState::Built);
    ASSERT_EQ(Status(northSquare).State, BuildState::Built);

    ExpectTheLidOfThePairAtTheOrigin({southSquare, northSquare}, {southSquare, northSquare});
}

// A paving that moves across the origin does not change the frame of a far paving that it cannot meet.
TEST_F(SplinePavingControllerTests, APavingThatMovesAcrossTheOriginLeavesTheBytesOfAFarPavingItCannotMeet)
{
    const ECS::EntityHandle farSquare = CreatePavedSquareAt(kFarPavings);
    const ECS::EntityHandle movedSquare = CreatePavedSquareAt(Mathematics::WorldPosition{300000.012, 0.0, 290000.0});
    UpdateFrames();
    ASSERT_EQ(Status(farSquare).State, BuildState::Built);
    const uint64 before = ChunkDigestUnder(farSquare);

    PlaceAt(movedSquare, Mathematics::WorldPosition{-300000.012, 0.0, 290000.0});
    UpdateFrames();
    ASSERT_EQ(Status(movedSquare).State, BuildState::Built);

    EXPECT_EQ(ChunkDigestUnder(farSquare), before);
}

// Two far roads that cross on a sector line meet, so they plan in one frame: the crossing is paved once, by the
// longer road, as at the origin.
TEST_F(SplinePavingControllerTests, TwoFarRoadsCrossingOnASectorLinePaveItOnce)
{
    // The longer road spans x = 300,490 to 300,550 m; the shorter one crosses it at x = 300,544.012 m, in the next sector.
    const ECS::EntityHandle longer = CreateMember({Vector3(-30.0f, 0.0f, 0.0f), Vector3(30.0f, 0.0f, 0.0f)}, false,
                                                  Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle shorter = CreateMember({Vector3(-26.0f, 0.0f, -20.0f), Vector3(-26.0f, 0.0f, 20.0f)}, false,
                                                   Components::SplineNetworkMemberKind::Road);
    PlaceAt(longer, Mathematics::WorldPosition{300520.012, 0.0, 299999.987});
    PlaceAt(shorter, Mathematics::WorldPosition{300570.012, 0.0, 299999.987});
    m_World.AddComponentImmediate(longer, Components::SplinePaving{});
    m_World.AddComponentImmediate(shorter, Components::SplinePaving{});

    UpdateFrames();

    const PavingStatus* owner = m_Controllers.PavingStatusOf(longer);
    const PavingStatus* pavedBy = m_Controllers.PavingStatusOf(shorter);
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(pavedBy, nullptr);
    EXPECT_EQ(owner->Role, PavingRole::Owns);
    EXPECT_EQ(pavedBy->Role, PavingRole::PavedBy);
    EXPECT_EQ(pavedBy->PavedBy, longer);
}

// A pair in the band at x = 16,370 m meets a pair past it at x = 16,460 m, so the center of their ground lies in the
// sector at 16,384 m. The band pair still keeps the bytes of its build in 32-bit world values: the literal is its
// digest at the base.
TEST_F(SplinePavingControllerTests, APairInTheBandThatMeetsAPairPastItKeepsItsBytes)
{
    const ECS::EntityHandle bandSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{16370.37, 0.0, -9000.81});
    const ECS::EntityHandle pastSquare = CreatePavedSquareAndRoadAt(Mathematics::WorldPosition{16460.37, 0.0, -9000.81});
    UpdateFrames();
    ASSERT_EQ(Status(bandSquare).State, BuildState::Built);
    ASSERT_EQ(Status(pastSquare).State, BuildState::Built);
    const PavingWorld paved = GatherPavings(m_World);
    ASSERT_EQ(paved.Groups.size(), 1u) << "the two pairs meet";

    const uint64 bandDigest = ChunkDigestUnder(bandSquare);
    EXPECT_EQ(bandDigest, 17080105128711575690ull) << "digest " << bandDigest;
}

// A road's arm is as wide as its width channel. A far square that lies only inside that width, past
// kPavedArmReachMeters from the crossing, can meet the road's paving, so the two pavings are one group.
TEST_F(SplinePavingControllerTests, AFarSquareInsideAWideArmIsInOneGroupWithTheRoadsPaving)
{
    const ECS::EntityHandle wide = CreateMember({Vector3(-100.0f, 0.0f, 0.0f), Vector3(100.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle crossing = CreateMember({Vector3(0.0f, 0.0f, -30.0f), Vector3(0.0f, 0.0f, 30.0f)}, false,
                                                    Components::SplineNetworkMemberKind::Road);
    // The wide road's arms reach 100 m to each side of its centerline, over the square at z = 90 to 110 m.
    SetRadius(wide, 100.0f);
    PlaceAt(wide, kFarPavings);
    PlaceAt(crossing, kFarPavings);
    m_World.AddComponentImmediate(wide, Components::SplinePaving{});
    CreatePavedSquareAt(kFarPavings + Vector3(0.0f, 0.0f, 100.0f));
    SplineECS::SplineNetwork::Get().Update(m_World);

    const PavingWorld paved = GatherPavings(m_World);
    ASSERT_EQ(paved.Candidates.size(), 2u);
    EXPECT_EQ(paved.Groups.size(), 1u);
}

// A road's arm is as wide as its width channel times its scale. A far square that lies only inside that width
// can meet the road's paving, so the two pavings are one group.
TEST_F(SplinePavingControllerTests, AFarSquareInsideTheArmOfAScaledRoadIsInOneGroupWithTheRoadsPaving)
{
    const ECS::EntityHandle wide = CreateMember({Vector3(-12.5f, 0.0f, 0.0f), Vector3(12.5f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle crossing = CreateMember({Vector3(0.0f, 0.0f, -30.0f), Vector3(0.0f, 0.0f, 30.0f)}, false,
                                                    Components::SplineNetworkMemberKind::Road);
    // At scale 8 on the ground, the wide road's arms reach 120 m to each side, over the square at z = 105 to 125 m.
    SetRadius(wide, 15.0f);
    m_World.GetComponentForWrite<Components::WorldTransform>(wide)->Basis = Mathematics::Matrix3x3::FromRows(
        Vector3(8.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 8.0f));
    PlaceAt(wide, kFarPavings);
    PlaceAt(crossing, kFarPavings);
    m_World.AddComponentImmediate(wide, Components::SplinePaving{});
    CreatePavedSquareAt(kFarPavings + Vector3(0.0f, 0.0f, 115.0f));
    SplineECS::SplineNetwork::Get().Update(m_World);

    const PavingWorld paved = GatherPavings(m_World);
    ASSERT_EQ(paved.Candidates.size(), 2u);
    EXPECT_EQ(paved.Groups.size(), 1u);
}

TEST_F(SplinePavingControllerTests, RemovingThePavingRetiresItsChunks)
{
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    UpdateFrames();
    ASSERT_EQ(ChunkCount(), 2u);

    m_World.RemoveComponentImmediate<Components::SplinePaving>(square);
    Update();

    EXPECT_EQ(ChunkCount(), 0u);
}

// With a job system attached, an edit dispatches the paving rebuild onto a worker thread: Update
// returns with the previous chunks still drawn while the worker is busy, then commits the rebuilt
// meshes once the worker finishes.
TEST_F(SplinePavingControllerTests, AsyncRebuildRunsOnWorkerAndKeepsPreviousChunksDrawnUntilReady)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    CreateFlatTerrain();
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});

    ASSERT_TRUE(PumpUntilBuilt(square)) << "initial async paving build did not settle";
    ASSERT_EQ(ChunkCountUnder(square), 2u);
    const uint64 initialDigest = ChunkDigestUnder(square);

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->BorderWidth = 0.8f;
    {
        TestUtils::WorkerBlocker blocker(pool);
        // Past the settle window: must dispatch to the worker without building synchronously.
        Update();
        Update();
        EXPECT_EQ(Status(square).State, BuildState::Pending)
            << "rebuild ran synchronously on the main thread while the worker was blocked";
        EXPECT_EQ(ChunkCountUnder(square), 2u) << "previous chunks must stay drawn while the worker builds";
        EXPECT_EQ(ChunkDigestUnder(square), initialDigest)
            << "previous paving geometry changed before the worker finished";
    }

    ASSERT_TRUE(PumpUntilBuilt(square)) << "edited async paving build did not commit after the worker finished";
    EXPECT_EQ(ChunkCountUnder(square), 2u);
    EXPECT_NE(ChunkDigestUnder(square), initialDigest) << "rebuilt paving did not replace the previous meshes";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// An edit made while an earlier async paving build is in flight is not dropped: once the first
// build completes, the controller builds again for the newer authored state.
TEST_F(SplinePavingControllerTests, AsyncEditWhileBuildInFlightIsNotDropped)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    CreateFlatTerrain();
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});

    ASSERT_TRUE(PumpUntilBuilt(square));
    const float32 initialOuterX = BorderHalfExtentX(square);

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->BorderWidth = 0.6f;
    {
        TestUtils::WorkerBlocker blocker(pool);
        Update();
        Update();
        ASSERT_EQ(Status(square).State, BuildState::Pending);
        // Edit again while the 0.6 m build is still queued behind the blocker.
        m_World.GetComponentForWrite<Components::SplinePaving>(square)->BorderWidth = 1.5f;
        Update();
    }

    // Wait for both the in-flight build and the follow-up rebuild to settle on the 1.5 m border.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline)
    {
        Update();
        if (Status(square).State == BuildState::Built && BorderHalfExtentX(square) > initialOuterX + 1.0f)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(Status(square).State, BuildState::Built);
    EXPECT_NEAR(BorderHalfExtentX(square), 11.5f, 0.05f) << "the edit made while a build was in flight was dropped";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// The region can trim the strip of the road that crosses at its height, and never the strip of the bridge.
TEST_F(SplinePavingControllerTests, TheStripOfABridgeDoesNotWaitForTheRegionsOfTheRoadUnderIt)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(40.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    m_World.AddComponentImmediate(road, Components::SplinePaving{});
    CreateMember({Vector3(0.0f, 0.0f, -20.0f), Vector3(0.0f, 0.0f, 20.0f)}, false,
                 Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle crossing = CreateMember({Vector3(-20.0f, 0.0f, -50.0f), Vector3(-20.0f, 0.0f, -20.0f)},
                                                    false, Components::SplineNetworkMemberKind::Road);
    const ECS::EntityHandle bridge = CreateMember({Vector3(20.0f, 3.0f, -20.0f), Vector3(20.0f, 3.0f, 20.0f)}, false,
                                                  Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(crossing, strip);
    m_World.AddComponentImmediate(bridge, strip);
    ASSERT_TRUE(PumpUntilBuilt(road));
    ASSERT_TRUE(PumpUntilBuilt(crossing));
    ASSERT_TRUE(PumpUntilBuilt(bridge));

    // No region trimmed this road before.
    MovePoints(crossing, std::array{Vector3(-20.0f, 0.0f, -20.0f), Vector3(-20.0f, 0.0f, 20.0f)});
    MovePoints(bridge, std::array{Vector3(20.0f, 3.0f, -30.0f)});
    const uint64 regionBefore = ChunkDigestUnder(road);
    const uint64 crossingBefore = ChunkDigestUnder(crossing);
    const uint64 bridgeBefore = ChunkDigestUnder(bridge);
    uint32 bridgeLanded = 0;
    uint32 crossingLanded = 0;
    for (uint32 update = 1; update <= 4u * kMaxUpdates && crossingLanded == 0u; ++update)
    {
        DrainPool(pool);
        Update();
        if (bridgeLanded == 0u && ChunkDigestUnder(bridge) != bridgeBefore)
            bridgeLanded = update;
        if (ChunkDigestUnder(crossing) != crossingBefore)
            crossingLanded = update;
        EXPECT_EQ(ChunkDigestUnder(road) != regionBefore, crossingLanded != 0u) << "in update " << update;
    }
    EXPECT_GT(crossingLanded, 0u);
    EXPECT_GT(bridgeLanded, 0u);
    EXPECT_LT(bridgeLanded, crossingLanded) << "the strip of the bridge waited for the regions";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// A drag gives the road a new place in each update, so its strip never comes to rest. The region that was built before
// it changes all the same, and the strip with it.
TEST_F(SplinePavingControllerTests, ARegionAndItsStripLandInOneUpdateWhileTheRoadIsDragged)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-30.0f, 0.0f, 0.0f), Vector3(-5.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, recipe);
    ASSERT_TRUE(PumpUntilBuilt(square));
    ASSERT_TRUE(PumpUntilBuilt(road));
    const uint64 region = ChunkDigestUnder(square);
    const uint64 strip = ChunkDigestUnder(road);

    MovePoints(square, std::array{Vector3(-12.0f, 0.0f, -12.0f)});
    {
        TestUtils::WorkerBlocker blocker(pool);
        for (uint32 update = 0; update < 3u; ++update)
            Update();
        ASSERT_EQ(Status(square).State, BuildState::Pending);
    }
    bool changed = false;
    for (uint32 update = 0; update < 4u * kMaxUpdates && !changed; ++update)
    {
        MovePoints(road, std::array{Vector3(-31.0f - static_cast<float32>(update), 0.0f, 0.0f)});
        DrainPool(pool);
        Update();
        changed = ChunkDigestUnder(square) != region;
        ASSERT_EQ(ChunkDigestUnder(road) != strip, changed) << "in update " << update;
    }
    EXPECT_TRUE(changed) << "the region waits for a strip that never comes to rest";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// The meshes of the strip are done before the plan of the region says that it cuts the road.
TEST_F(SplinePavingControllerTests, AStripThatWasSweptBeforeARegionCutItIsSweptAgain)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-14.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, recipe);
    ASSERT_TRUE(PumpUntilBuilt(square));
    ASSERT_TRUE(PumpUntilBuilt(road));
    const uint64 region = ChunkDigestUnder(square);
    const auto step = [&]
    {
        DrainPool(pool);
        Update();
    };

    const uint64 before = ChunkDigestUnder(road);
    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->EdgeDrop += 0.05f;
    step();
    step(); // the centerline starts
    MovePoints(square, std::array{Vector3(-20.0f, 0.0f, -10.0f), Vector3(10.0f, 0.0f, -10.0f),
                                  Vector3(10.0f, 0.0f, 10.0f), Vector3(-20.0f, 0.0f, 10.0f)});
    step(); // the sweep starts
    step(); // the plan starts, and the strip has its meshes
    ASSERT_EQ(ChunkDigestUnder(road), before) << "the strip landed before the plan started: the case is void";
    for (uint32 update = 0; update < 4u * kMaxUpdates && ChunkDigestUnder(square) == region; ++update)
        step();
    ASSERT_NE(ChunkDigestUnder(square), region);
    const uint64 strip = ChunkDigestUnder(road);
    for (uint32 update = 0; update < kMaxUpdates; ++update)
        step();
    EXPECT_EQ(Status(road).State, BuildState::Built);
    EXPECT_EQ(ChunkDigestUnder(road), strip) << "the strip that landed with the region was not the one that it cuts";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

TEST_F(SplinePavingControllerTests, ARegionDoesNotWaitForAStripWhoseBuildThrows)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-40.0f, 0.0f, 0.0f), Vector3(-14.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, recipe);
    ASSERT_TRUE(PumpUntilBuilt(square));
    ASSERT_TRUE(PumpUntilBuilt(road));
    const uint64 before = ChunkDigestUnder(square);

    static std::atomic<uint32> s_Steps;
    s_Steps = 0;
    SetExtrudeStepHookForTests(
        []
        {
            ++s_Steps;
            throw std::runtime_error("no memory");
        });
    MovePoints(square, std::array{Vector3(-20.0f, 0.0f, -10.0f), Vector3(10.0f, 0.0f, -10.0f),
                                  Vector3(10.0f, 0.0f, 10.0f), Vector3(-20.0f, 0.0f, 10.0f)});
    for (uint32 update = 0; update < 4u * kMaxUpdates; ++update)
    {
        Update();
        DrainPool(pool);
    }
    SetExtrudeStepHookForTests(nullptr);
    EXPECT_NE(ChunkDigestUnder(square), before) << "the region waits for a strip that does not come";
    EXPECT_EQ(Status(square).State, BuildState::Built) << ReasonOf(square);
    EXPECT_EQ(Status(road).State, BuildState::Failed);
    EXPECT_EQ(s_Steps, 1u) << "the strip is built again for the same cut, or never needed it";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// A world reset, candidate removal, or controller shutdown while an async paving build is in flight
// cancels the pending job so the old payload never commits or advances ApproachesVersion.
TEST_F(SplinePavingControllerTests, AsyncWorldResetAndShutdownWhileInFlightCommitNoStaleChunks)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    SplinePavingController controller;
    RecipeBuildStates states;

    // 1. World reset while a build is queued cancels the pending build so no recycled entity inherits it.
    const ECS::EntityHandle square = CreateSquare();
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    uint64 versionAfterReset = 0;
    {
        TestUtils::WorkerBlocker blocker(pool);
        StepPavingController(controller, states);
        ASSERT_EQ(states.StateOf(m_World, square).State, BuildState::Pending);
        m_World.Clear();
        StepPavingController(controller, states);
        versionAfterReset = controller.ApproachesVersion();
    }
    DrainPool(pool);
    EXPECT_EQ(ChunkCount(), 0u) << "stale chunks landed after a world reset";

    const ECS::EntityHandle afterReset = CreateSquare();
    m_World.AddComponentImmediate(afterReset, Components::SplinePaving{});
    {
        TestUtils::WorkerBlocker blocker(pool);
        StepPavingController(controller, states);
        EXPECT_EQ(controller.ApproachesVersion(), versionAfterReset)
            << "stale pre-reset payload committed and bumped ApproachesVersion";
        EXPECT_EQ(ChunkCount(), 0u) << "stale pre-reset payload committed chunks onto recycled entity";
        EXPECT_EQ(states.StateOf(m_World, afterReset).State, BuildState::Pending);

        // 2. Removing the last candidate cancels the queued build so re-adding does not commit the stale payload.
        m_World.RemoveComponentImmediate<Components::SplinePaving>(afterReset);
        StepPavingController(controller, states);
    }
    const uint64 versionAfterEmpty = controller.ApproachesVersion();
    DrainPool(pool);
    EXPECT_EQ(ChunkCount(), 0u);

    m_World.AddComponentImmediate(afterReset, Components::SplinePaving{});
    {
        TestUtils::WorkerBlocker blocker(pool);
        StepPavingController(controller, states);
        EXPECT_EQ(controller.ApproachesVersion(), versionAfterEmpty)
            << "stale payload from before candidate removal committed and bumped ApproachesVersion";
        EXPECT_EQ(ChunkCount(), 0u) << "stale payload from before candidate removal committed chunks";
        EXPECT_EQ(states.StateOf(m_World, afterReset).State, BuildState::Pending);

        // 3. Shutdown cancels and joins cleanly while a build is queued behind a blocked worker.
        controller.Shutdown(m_World, &m_RenderServices.GetMeshGPURegistry());
    }

    EXPECT_EQ(ChunkCount(), 0u) << "chunks landed after Shutdown";
    m_World.SetJobSystem(nullptr);
}

// A 60 x 40 m plaza with four entering roads over a sloped planar terrain builds identically through
// the planar ground snapshot in synchronous and asynchronous modes and matches SurfaceHeightQuery.
TEST_F(SplinePavingControllerTests, AsyncPlazaOverSlopedTerrainMatchesSynchronousGeometry)
{
    // Synchronous baseline (no job system attached).
    const ECS::EntityHandle syncPlaza = CreatePlazaScene();
    UpdateFrames();
    ASSERT_EQ(Status(syncPlaza).State, BuildState::Built);
    const std::vector<const Mesh*> syncLids = ChunkMeshesUnder(syncPlaza, "_Lid");
    const std::vector<const Mesh*> syncBorders = ChunkMeshesUnder(syncPlaza, "_Border");
    ASSERT_EQ(syncLids.size(), 1u);
    ASSERT_EQ(syncBorders.size(), 1u);
    const uint64 syncDigest = ChunkDigestUnder(syncPlaza);
    const size_t syncLidVertices = syncLids[0]->Vertices.size();
    const size_t syncLidIndices = syncLids[0]->Indices.size();
    const size_t syncBorderVertices = syncBorders[0]->Vertices.size();
    const size_t syncApproaches = ApproachesUnder(syncPlaza).size();

    // Reset and build the same plaza asynchronously with a worker pool attached.
    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.Clear();
    JobSystem::WorkStealingThreadPool pool(2);
    m_World.SetJobSystem(&pool);
    ECS::EntityHandle asyncTerrain{};
    const ECS::EntityHandle asyncPlaza = CreatePlazaScene(&asyncTerrain);

    ASSERT_TRUE(PumpUntilBuilt(asyncPlaza, std::chrono::seconds(15)));
    const std::vector<const Mesh*> asyncLids = ChunkMeshesUnder(asyncPlaza, "_Lid");
    const std::vector<const Mesh*> asyncBorders = ChunkMeshesUnder(asyncPlaza, "_Border");
    ASSERT_EQ(asyncLids.size(), 1u);
    ASSERT_EQ(asyncBorders.size(), 1u);
    EXPECT_EQ(asyncLids[0]->Vertices.size(), syncLidVertices);
    EXPECT_EQ(asyncLids[0]->Indices.size(), syncLidIndices);
    EXPECT_EQ(asyncBorders[0]->Vertices.size(), syncBorderVertices);
    EXPECT_EQ(ChunkDigestUnder(asyncPlaza), syncDigest)
        << "async and synchronous TerrainOnly builds must produce byte-identical geometry";
    EXPECT_EQ(ApproachesUnder(asyncPlaza).size(), syncApproaches);

    // Every lid vertex matches exact bilinear SurfaceHeightQuery height + lift (not 8-step raymarch).
    const auto* terrain = m_World.GetComponent<Components::Terrain>(asyncTerrain);
    const auto* terrainXf = m_World.GetComponent<Components::WorldTransform>(asyncTerrain);
    ASSERT_NE(terrain, nullptr);
    ASSERT_NE(terrainXf, nullptr);
    const TerrainECS::SurfaceHeightQuery surface =
        TerrainECS::TerrainService::Get().SurfaceQuery(*terrain, *terrainXf);
    ASSERT_TRUE(surface.IsValid());
    for (const Vertex& vertex : asyncLids[0]->Vertices)
    {
        TerrainECS::SurfaceHeightSample sample;
        ASSERT_TRUE(surface.SampleHeight(Mathematics::WorldPosition{vertex.Position[0], 0.0f, vertex.Position[2]},
                                         TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample));
        EXPECT_NEAR(vertex.Position[1], sample.Height + kGroundSurfaceLiftMeters, 1.0e-5f);
    }

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// 300 km out the plaza's group builds in a frame whose anchor is not 0, and its planar ground snapshot is taken in
// that frame over a terrain whose corner is far from that anchor: the async build equals the synchronous one, and
// each lid vertex and each snapshot sample under it stand the lift above the exact height query within 1 mm.
TEST_F(SplinePavingControllerTests, AsyncPlazaOverSlopedTerrainFarOutStandsOnTheExactHeightQuery)
{
    constexpr float32 kMillimeter = 1.0e-3f;
    CreateWideRampTerrain(kFarPavings);
    const ECS::EntityHandle syncPlaza = CreatePlazaMembers(kFarPavings);
    UpdateFrames();
    ASSERT_EQ(Status(syncPlaza).State, BuildState::Built);
    const uint64 syncDigest = ChunkDigestUnder(syncPlaza);

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.Clear();
    JobSystem::WorkStealingThreadPool pool(2);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle terrainEntity = CreateWideRampTerrain(kFarPavings);
    const ECS::EntityHandle asyncPlaza = CreatePlazaMembers(kFarPavings);
    ASSERT_TRUE(PumpUntilBuilt(asyncPlaza, std::chrono::seconds(15)));
    EXPECT_EQ(ChunkDigestUnder(asyncPlaza), syncDigest) << "the async far build differs from the synchronous one";

    const auto* terrain = m_World.GetComponent<Components::Terrain>(terrainEntity);
    const auto* terrainXf = m_World.GetComponent<Components::WorldTransform>(terrainEntity);
    ASSERT_NE(terrain, nullptr);
    ASSERT_NE(terrainXf, nullptr);
    const TerrainECS::SurfaceHeightQuery surface = TerrainECS::TerrainService::Get().SurfaceQuery(*terrain, *terrainXf);
    ASSERT_TRUE(surface.IsValid());
    const std::vector<const Mesh*> lids = ChunkMeshesUnder(asyncPlaza, "_Lid");
    ASSERT_EQ(lids.size(), 1u);
    ASSERT_FALSE(lids[0]->Vertices.empty());
    // The lid's vertices are in the plaza's space, which has no turn or scale: its world point is the plaza plus the vertex.
    for (const Vertex& vertex : lids[0]->Vertices)
    {
        const Mathematics::WorldPosition point =
            kFarPavings + Vector3(vertex.Position[0], 0.0f, vertex.Position[2]);
        float32 height = 0.0f;
        ASSERT_TRUE(ExactHeightUnder(surface, point, height));
        EXPECT_NEAR(vertex.Position[1], height + kGroundSurfaceLiftMeters, kMillimeter);
    }

    // The snapshot itself, taken as the build takes it: a group whose anchor is not 0, its samples in that frame.
    const PavingWorld paved = GatherSampled(m_World);
    ASSERT_EQ(paved.Groups.size(), 1u);
    const PavingGroup& group = paved.Groups[0];
    ASSERT_NE(group.Anchor.X, 0.0) << "the far plaza's group has the anchor of the origin";
    const PavingPlan plan = PlanPavings(std::span<const PavingSource>(paved.Sources).subspan(group.First, group.Count));
    PlanarGroundSnapshot snapshot;
    size_t totalSamples = 0;
    ASSERT_TRUE(BuildPlanarGroundSnapshot(m_World, paved, group, plan, totalSamples, snapshot));
    ConformMissTally misses;
    for (const Vertex& vertex : lids[0]->Vertices)
    {
        const Mathematics::WorldPosition point =
            kFarPavings + Vector3(vertex.Position[0], 0.0f, vertex.Position[2]);
        const Vector3 frame = point - group.Anchor;
        bool incomplete = false;
        const float32 sampled = snapshot.Sample(Mathematics::Vector2(frame.x, frame.z), group.CeilingY, -1000.0f, misses,
                                                incomplete);
        float32 height = 0.0f;
        ASSERT_TRUE(ExactHeightUnder(surface, point, height));
        EXPECT_FALSE(incomplete) << "a lid point inside the terrain has no snapshot patch";
        EXPECT_NEAR(sampled, height + kGroundSurfaceLiftMeters, kMillimeter);
    }

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// A paving conforming to Scene (which samples live raycasts on the main thread) still runs its
// planning and lid meshing off the main thread while keeping the previous chunks drawn.
TEST_F(SplinePavingControllerTests, AsyncSceneConformBuildsMeshesOnWorker)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    CreateFlatTerrain();
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.ConformTarget = Components::SplineConformTarget::Scene;
    m_World.AddComponentImmediate(square, paving);

    ASSERT_TRUE(PumpUntilBuilt(square));
    const uint64 initialDigest = ChunkDigestUnder(square);

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->BorderWidth = 0.75f;
    {
        TestUtils::WorkerBlocker blocker(pool);
        Update();
        Update();
        EXPECT_EQ(Status(square).State, BuildState::Pending);
        EXPECT_EQ(ChunkDigestUnder(square), initialDigest);
    }

    EXPECT_TRUE(PumpUntilBuilt(square)); // no ASSERT: the world must give up the pool below
    EXPECT_NE(ChunkDigestUnder(square), initialDigest);

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// A cube comes under a paving in the update in which its plan is finished. The update does not do the work of the scene
// TLAS, the finished plan waits, and the build stands on the cube. A paving does not follow the meshes under it, so a
// build on the older tree would stay wrong.
TEST_F(SplinePavingControllerTests, AFinishedPlanWaitsForTheTreeWithTheMeshThatMovedUnderIt)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    CreateFlatTerrain();
    constexpr float32 kHalf = 20.0f;
    constexpr float32 kCubeTop = 1.0f;
    const GUID model = GUID::Generate();
    const SharedPtr<ModelAsset> cube = MakeShared<ModelAsset>(model, "cube_under_a_paving.glb");
    cube->SetMeshesForTest({Engine::Renderer::PrimitiveGenerator::GenerateCube(kHalf)});
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(model, cube);
    ASSERT_NE(Scene::MeshBvhCache::Instance().GetOrBuild(model, 0, cube->GetMesh(0)), nullptr);
    const ECS::EntityHandle prop = m_World.CreateEntity();
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(model);
    m_World.AddComponentImmediate(prop, renderer);
    Components::LocalBounds bounds{};
    bounds.Box.halfExtents = Vector3(kHalf, kHalf, kHalf);
    m_World.AddComponentImmediate(prop, bounds);
    // Beside the paving at first: a ray finds a mesh by the box of the tree, and reads the transform that the mesh has now.
    Components::WorldTransform beside{};
    beside.Position = Mathematics::WorldPosition{10.0 * kHalf, kCubeTop - kHalf, 0.0};
    beside.Version = 1u;
    m_World.AddComponentImmediate(prop, beside);
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.ConformTarget = Components::SplineConformTarget::Scene;
    m_World.AddComponentImmediate(square, paving);
    ASSERT_TRUE(PumpUntilBuilt(square));
    const uint64 builtDigest = ChunkDigestUnder(square);
    const float32 heightOnTerrain = ChunkCenterYUnder(square);

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->BorderWidth = 0.75f;
    const Scene::SceneTlas& tlas = Scene::GetSceneTlas(m_World);
    {
        TestUtils::WorkerBlocker blocker(pool);
        UpdateFrames();
    }
    // The one worker finishes the plan, and the tree of the last update, before this job.
    pool.Submit([] {}, JobSystem::JobPriority::Background).Wait();
    while (tlas.IsWorkInFlightForTesting())
        std::this_thread::yield();

    auto* transform = m_World.GetComponentForWrite<Components::WorldTransform>(prop);
    transform->Position.X = 0.0;
    ++transform->Version;
    {
        TestUtils::WorkerBlocker blocker(pool);
        Update();
        Update();
        EXPECT_TRUE(tlas.IsWorkInFlightForTesting()) << "an update did the work of the tree";
        EXPECT_EQ(Status(square).State, BuildState::Pending);
        EXPECT_EQ(ChunkDigestUnder(square), builtDigest);
    }
    ASSERT_TRUE(PumpUntilBuilt(square));
    EXPECT_NEAR(ChunkCenterYUnder(square) - heightOnTerrain, kCubeTop, 0.05f) << "the build does not stand on the cube";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
    Scene::MeshBvhCache::Instance().InvalidateAsset(model);
    Scene::ReleaseSceneTlas(m_World);
}

// A point inside a terrain footprint outside every copied patch marks PlanarGroundSnapshot incomplete,
// and an acute-corner mitered border over a sloped terrain conforms every vertex to the terrain.
TEST_F(SplinePavingControllerTests, AsyncAcuteCornerBorderOverSlopedTerrainMatchesSurfaceHeightQuery)
{
    // Direct check: a sample inside a terrain's footprint but outside its copied patch flags Incomplete.
    {
        PlanarGroundSnapshot snapshot;
        snapshot.TerrainFootprints.push_back(Mathematics::Rect{-80.0f, -80.0f, 160.0f, 160.0f});
        PlanarGroundPatch patch;
        patch.TerrainIndex = 0u;
        patch.OriginX = -5.0f;
        patch.OriginZ = -5.0f;
        patch.SpacingX = 5.0f;
        patch.SpacingZ = 5.0f;
        patch.Footprint = snapshot.TerrainFootprints[0];
        patch.CountX = 3u;
        patch.CountZ = 3u;
        patch.Heights.assign(9u, 1.0f);
        patch.Coarse.assign(9u, 0u);
        snapshot.Patches.push_back(std::move(patch));

        ConformMissTally tally;
        bool incomplete = false;
        const float32 insideHeight =
            snapshot.Sample(Mathematics::Vector2(0.0f, 0.0f), 10.0f, 5.0f, tally, incomplete);
        EXPECT_FALSE(incomplete);
        EXPECT_NEAR(insideHeight, 1.0f + kGroundSurfaceLiftMeters, 1.0e-5f);

        (void)snapshot.Sample(Mathematics::Vector2(30.0f, 0.0f), 10.0f, 5.0f, tally, incomplete);
        EXPECT_TRUE(incomplete) << "point inside terrain footprint outside copied patch must flag snapshot incomplete";
    }

    JobSystem::WorkStealingThreadPool pool(2);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle terrainEntity = CreateSlopedTerrain();

    // Sharp acute wedge elevated at y = 5 m so any missed ground sample would jump clear of the [0, 3] m terrain.
    const ECS::EntityHandle wedge = CreateMember(
        {Vector3(-35.0f, 0.0f, 0.0f), Vector3(15.0f, 0.0f, -2.5f), Vector3(15.0f, 0.0f, 2.5f)}, true,
        Components::SplineNetworkMemberKind::Area);
    constexpr float32 kElevatedY = 5.0f;
    m_World.GetComponentForWrite<Components::WorldTransform>(wedge)->Position.Y = kElevatedY;
    Components::SplinePaving paving{};
    paving.ConformTarget = Components::SplineConformTarget::TerrainOnly;
    paving.BorderWidth = 1.5f;
    paving.BorderHeight = 0.2f;
    paving.BorderCorner = Components::SplineWallCorner::Miter;
    m_World.AddComponentImmediate(wedge, paving);

    ASSERT_TRUE(PumpUntilBuilt(wedge));
    const std::vector<const Mesh*> lids = ChunkMeshesUnder(wedge, "_Lid");
    const std::vector<const Mesh*> borders = ChunkMeshesUnder(wedge, "_Border");
    ASSERT_EQ(lids.size(), 1u);
    ASSERT_EQ(borders.size(), 1u);
    ASSERT_FALSE(lids[0]->Vertices.empty());
    ASSERT_FALSE(borders[0]->Vertices.empty());

    const auto* terrain = m_World.GetComponent<Components::Terrain>(terrainEntity);
    const auto* terrainXf = m_World.GetComponent<Components::WorldTransform>(terrainEntity);
    ASSERT_NE(terrain, nullptr);
    ASSERT_NE(terrainXf, nullptr);
    const TerrainECS::SurfaceHeightQuery surface =
        TerrainECS::TerrainService::Get().SurfaceQuery(*terrain, *terrainXf);
    ASSERT_TRUE(surface.IsValid());

    for (const Vertex& vertex : lids[0]->Vertices)
    {
        const float32 worldY = vertex.Position[1] + kElevatedY;
        TerrainECS::SurfaceHeightSample sample;
        ASSERT_TRUE(surface.SampleHeight(Mathematics::WorldPosition{vertex.Position[0], 0.0f, vertex.Position[2]},
                                         TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample));
        EXPECT_NEAR(worldY, sample.Height + kGroundSurfaceLiftMeters, 1.0e-2f);
    }
    for (const Vertex& vertex : borders[0]->Vertices)
    {
        const float32 worldY = vertex.Position[1] + kElevatedY;
        TerrainECS::SurfaceHeightSample sample;
        ASSERT_TRUE(surface.SampleHeight(Mathematics::WorldPosition{vertex.Position[0], 0.0f, vertex.Position[2]},
                                         TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample));
        // Border vertices span from the sunk footing below ground up to BorderHeight above the lifted lid.
        EXPECT_LE(worldY, sample.Height + kGroundSurfaceLiftMeters + paving.BorderHeight + 0.1f)
            << "border vertex floated toward entity fallback altitude at (" << vertex.Position[0] << ", "
            << vertex.Position[2] << ")";
    }

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
}

// Twin of SplineConformHoldTests.ARoadEditedWhileItsPavedRegionIsHeldKeepsItsStripUntilTheRegionBuilds
// with a worker pool attached: the held roads and Held state persist across async retry frames until
// the pending BVH publishes and the paved region commits.
TEST_F(SplinePavingControllerTests, AsyncRoadEditedWhilePavedRegionIsHeldKeepsItsStripUntilTheRegionBuilds)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);

    const GUID gridGuid = GUID::Generate();
    SharedPtr<ModelAsset> gridModel = MakeShared<ModelAsset>(gridGuid, "async_pending_bvh_grid.glb");
    gridModel->SetMeshesForTest({PendingBvhGrid::MakeGrid()});
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(gridGuid, gridModel);

    const ECS::EntityHandle gridEntity = m_World.CreateEntity();
    Components::MeshRenderer gridRenderer{};
    gridRenderer.modelAssetGuid.Set(gridGuid);
    m_World.AddComponentImmediate(gridEntity, gridRenderer);
    m_World.AddComponentImmediate(gridEntity, Components::WorldTransform{});
    Components::LocalBounds gridBounds{};
    gridBounds.Box.center = Vector3(0.0f, 0.0f, 0.0f);
    gridBounds.Box.halfExtents = Vector3(PendingBvhGrid::kGridSize * 0.5f, 0.5f, PendingBvhGrid::kGridSize * 0.5f);
    m_World.AddComponentImmediate(gridEntity, gridBounds);

    // Build initially over terrain-only ground so the grid's BVH stays unasked.
    const ECS::EntityHandle square = CreateMember(
        {Vector3(-5.0f, 0.0f, -5.0f), Vector3(5.0f, 0.0f, -5.0f), Vector3(5.0f, 0.0f, 5.0f), Vector3(-5.0f, 0.0f, 5.0f)},
        true, Components::SplineNetworkMemberKind::Area);
    m_World.AddComponentImmediate(square, Components::SplinePaving{});
    const ECS::EntityHandle road = CreateMember({Vector3(-9.0f, 0.0f, 0.0f), Vector3(9.0f, 0.0f, 0.0f)}, false,
                                                Components::SplineNetworkMemberKind::Road);
    Components::SplineExtrude strip{};
    strip.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, strip);

    const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < settleDeadline)
    {
        Update();
        if (Status(square).State == BuildState::Built && Status(road).State == BuildState::Built)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(Status(square).State, BuildState::Built);
    ASSERT_EQ(Status(road).State, BuildState::Built);

    // Edit both: the square switches to Scene (reading the pending-BVH grid) and the road shifts 3 m,
    // moving every arc length along it.
    m_World.GetComponentForWrite<Components::SplinePaving>(square)->ConformTarget =
        Components::SplineConformTarget::Scene;
    const auto* roadSpline = m_World.GetComponent<Components::SplineComponent>(road);
    auto& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle(roadSpline->SplineDataIndex, roadSpline->SplineDataGeneration);
    splines.GetSplineData(handle)->SetPointPosition(0, Vector3(-12.0f, 0.0f, 0.0f));
    splines.RebuildCache(handle);

    // Step until the first hold lands, then hold the worker across retry frames while the BVH is still
    // pending so the controller must keep both HeldRoads and Held state while planning is in flight.
    bool roadHeld = false;
    bool heldDuringInFlightRetry = false;
    bool lidMoved = false;
    uint32 holdFrames = 0;
    const auto holdDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (uint32 step = 0; step < 200u && !lidMoved && std::chrono::steady_clock::now() < holdDeadline; ++step)
    {
        const Vector3 lidBefore = ChunkCentersUnder(square);
        const Vector3 roadBefore = ChunkCentersUnder(road);
        if (holdFrames == 1u)
        {
            // Keep the retry planning job in flight across two ticks while the BVH is still pending.
            TestUtils::WorkerBlocker blocker(pool);
            Update();
            EXPECT_EQ((ChunkCentersUnder(road) - roadBefore).LengthSquared(), 0.0f)
                << "the strip rebuilt on the old trims while the held retry was dispatched";
            EXPECT_EQ(Status(square).State, BuildState::Held) << "paving dropped Held state during retry dispatch";
            EXPECT_EQ(ReasonOf(road), kHeldForPickingDataReason)
                << "road dropped Held state while retry planning was in flight";
            Update();
            EXPECT_EQ((ChunkCentersUnder(road) - roadBefore).LengthSquared(), 0.0f)
                << "the strip rebuilt on the old trims while retry planning was in flight";
            EXPECT_EQ(Status(square).State, BuildState::Held) << "paving dropped Held state while retry ran";
            EXPECT_EQ(ReasonOf(road), kHeldForPickingDataReason)
                << "road dropped Held state across in-flight retry frames";
            heldDuringInFlightRetry =
                Status(square).State == BuildState::Held && ReasonOf(road) == kHeldForPickingDataReason;
            ++holdFrames;
            ASSERT_NE(Scene::MeshBvhCache::Instance().GetOrBuild(gridGuid, 0, gridModel->GetMesh(0)), nullptr);
            continue;
        }
        Update();
        lidMoved = (ChunkCentersUnder(square) - lidBefore).LengthSquared() > 0.0f;
        if (!lidMoved)
        {
            EXPECT_EQ((ChunkCentersUnder(road) - roadBefore).LengthSquared(), 0.0f)
                << "the strip rebuilt on the old trims on update " << step;
        }
        if (ReasonOf(road) == kHeldForPickingDataReason)
        {
            roadHeld = true;
            ++holdFrames;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_TRUE(roadHeld) << "the region never held, so the test saw no pending BVH";
    EXPECT_TRUE(heldDuringInFlightRetry) << "the test did not observe an in-flight retry during the hold";
    EXPECT_TRUE(lidMoved) << "the region never built once the BVH was published";

    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.SetJobSystem(nullptr);
    (void)Scene::MeshBvhCache::Instance().GetOrBuild(gridGuid, 0, gridModel->GetMesh(0));
    Scene::MeshBvhCache::Instance().InvalidateAsset(gridGuid);
    Scene::ReleaseSceneTlas(m_World);
}

// A paving whose plan is made on a worker (true) or in the update (false), over a terrain whose height pages stream.
class PavingOverStreamedGroundTests : public SplinePavingControllerTests, public ::testing::WithParamInterface<bool>
{
protected:
    static constexpr float32 kCenterX = 1500.0f;
    static constexpr float32 kCenterZ = 300.0f;

    // A terrain whose height pages have no source until their first frame.
    void CreatePagedTerrain()
    {
        m_Paged = TerrainECS::Test::CreatePagedTiledTerrain(TerrainECS::TerrainService::Get(), 2048.0f, 1024.0f, 4.0f);
        m_Paged.Request.GpuPages = false; // only the CPU windows want level 0
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, m_Paged.Component);
        Components::WorldTransform transform{};
        transform.Position = {m_Paged.Component.SizeX * 0.5, 0.0, m_Paged.Component.SizeZ * 0.5};
        m_World.AddComponentImmediate(entity, transform);
    }

    void CreateStreamedTerrain()
    {
        CreatePagedTerrain();
        ASSERT_TRUE(TerrainECS::Test::StreamPagesUntilTheCameraPageLands(TerrainECS::TerrainService::Get(), m_Paged,
                                                                         kFarCamera));
    }

    // A paved 10 m square around (x, z).
    ECS::EntityHandle CreateSquareAt(float32 x, float32 z)
    {
        const Vector3 center(x, 0.0f, z);
        const ECS::EntityHandle square =
            CreateMember({center + Vector3(-5.0f, 0.0f, -5.0f), center + Vector3(5.0f, 0.0f, -5.0f),
                          center + Vector3(5.0f, 0.0f, 5.0f), center + Vector3(-5.0f, 0.0f, 5.0f)},
                         true, Components::SplineNetworkMemberKind::Area);
        m_World.AddComponentImmediate(square, Components::SplinePaving{});
        return square;
    }

    // The square, and a road that runs into it on X, `length` meters long. Its strip stands on the terrain only.
    void CreateSquareWithRoad(float32 length, float32 z = kCenterZ)
    {
        m_Square = CreateSquareAt(kCenterX, z);
        constexpr float32 kIntoTheSquare = 2.0f;
        const Vector3 center(kCenterX, 0.0f, z);
        m_Road = CreateMember({center - Vector3(length + kIntoTheSquare, 0.0f, 0.0f),
                               center - Vector3(kIntoTheSquare, 0.0f, 0.0f)},
                              false, Components::SplineNetworkMemberKind::Road);
        Components::SplineExtrude strip{};
        strip.ConformTarget = Components::SplineConformTarget::TerrainOnly;
        m_World.AddComponentImmediate(m_Road, strip);
    }

    // More updates than a build needs, with no frame of the height pages between them.
    void UpdateWithoutPages()
    {
        for (uint32 update = 0; update < 4u * kMaxUpdates; ++update)
        {
            Update();
            if (GetParam())
                m_Pool.Submit([] {}, JobSystem::JobPriority::Background).Wait();
        }
    }

    void StreamOneFrame()
    {
        TerrainECS::Test::StreamOneFrame(TerrainECS::TerrainService::Get(), m_Paged, kFarCamera, m_Frame++);
    }

    // Frames of the height pages and updates, until each of `recipes` is built.
    void StreamUntilBuilt(std::initializer_list<ECS::EntityHandle> recipes)
    {
        const auto isBuilt = [this](ECS::EntityHandle recipe) { return Status(recipe).State == BuildState::Built; };
        constexpr uint32 kMostFrames = 2000;
        for (uint32 frame = 0; frame < kMostFrames && !std::ranges::all_of(recipes, isBuilt); ++frame)
        {
            StreamOneFrame();
            Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (const ECS::EntityHandle recipe : recipes)
        {
            EXPECT_TRUE(isBuilt(recipe)) << ReasonOf(recipe);
            EXPECT_GT(ChunkCountUnder(recipe), 0u);
        }
    }

    bool IsGroundLoadedAt(float64 x, float64 z)
    {
        const Mathematics::WorldPosition point{x, 0.0, z};
        TerrainECS::SurfaceHeightSample sample;
        return TerrainECS::ResolveSurfaceHeightQuery(m_World, point)
            .SampleHeight(point, TerrainECS::SurfaceHeightPolicy::RequireFinest, sample);
    }
    bool IsTheGroundLoaded() { return IsGroundLoadedAt(kCenterX, kCenterZ); }

    bool LoadGroundAt(float64 x, float64 z)
    {
        return TerrainECS::FetchFinestSurfaceHeightPage(m_World, Mathematics::WorldPosition{x, 0.0, z});
    }

    static constexpr float32 kPageMeters = 128.0f; // at one sample a meter
    inline static const Vector3 kFarCamera{kCenterX - 1000.0f, 50.0f, kCenterZ};
    TerrainECS::Test::PagedTiledTerrain m_Paged;
    ECS::EntityHandle m_Square;
    ECS::EntityHandle m_Road;
    uint64 m_Frame = 10000; // past the frames of StreamPagesUntilTheCameraPageLands
    JobSystem::WorkStealingThreadPool m_Pool{1};
};

// A region with no strip, so that nothing but its own wait holds it.
TEST_P(PavingOverStreamedGroundTests, ARegionWaitsForTheHeightsUnderIt)
{
    if (GetParam())
        m_World.SetJobSystem(&m_Pool);
    ASSERT_NO_FATAL_FAILURE(CreateStreamedTerrain());
    m_Square = CreateSquareAt(kCenterX, kCenterZ);
    ASSERT_FALSE(IsTheGroundLoaded()) << "the case is void";

    UpdateWithoutPages();
    EXPECT_FALSE(IsTheGroundLoaded()) << "the build read a page on the frame thread";
    EXPECT_EQ(ChunkCount(), 0u) << "the region landed on coarse ground";
    EXPECT_NE(Status(m_Square).State, BuildState::Built);

    StreamUntilBuilt({m_Square});
}

// A read of a height page can take tens of milliseconds, so neither a region nor the strip that it trims makes one.
TEST_P(PavingOverStreamedGroundTests, ARegionAndItsStripWaitForTheHeightsUnderThem)
{
    if (GetParam())
        m_World.SetJobSystem(&m_Pool);
    ASSERT_NO_FATAL_FAILURE(CreateStreamedTerrain());
    CreateSquareWithRoad(16.0f);
    ASSERT_FALSE(IsTheGroundLoaded()) << "the case is void";

    UpdateWithoutPages();
    EXPECT_FALSE(IsTheGroundLoaded()) << "a build read a page on the frame thread";
    EXPECT_EQ(ChunkCount(), 0u) << "a build landed on coarse ground";
    EXPECT_NE(Status(m_Square).State, BuildState::Built);
    EXPECT_NE(Status(m_Road).State, BuildState::Built);
    EXPECT_NE(ReasonOf(m_Road), kHeldForPickingDataReason) << "no mesh is under the strip";

    StreamUntilBuilt({m_Square, m_Road});
    EXPECT_TRUE(IsTheGroundLoaded());
}

// The road starts on the page before the region's one. The ground of the region is loaded, and the far end of the strip
// is not: a region that builds alone lies on a strip with no cut.
TEST_P(PavingOverStreamedGroundTests, ARegionWaitsForTheHeightsUnderTheFarEndOfItsStrip)
{
    if (GetParam())
        m_World.SetJobSystem(&m_Pool);
    ASSERT_NO_FATAL_FAILURE(CreateStreamedTerrain());
    CreateSquareWithRoad(100.0f);
    ASSERT_TRUE(LoadGroundAt(kCenterX, kCenterZ));

    UpdateWithoutPages();
    EXPECT_EQ(ChunkCount(), 0u) << "a build landed before the heights under the whole strip";
    EXPECT_NE(Status(m_Square).State, BuildState::Built);
    EXPECT_NE(Status(m_Road).State, BuildState::Built);

    StreamUntilBuilt({m_Square, m_Road});
}

// More pages lie under the strip than one frame starts to load, and the worker takes many frames for the region. The strip
// was built on finest heights, so it does not follow the pages: after its edit settles, only the paving asks for them.
TEST_P(PavingOverStreamedGroundTests, TheHeightsUnderALongStripLoadWhileTheRegionIsMade)
{
    if (GetParam())
        m_World.SetJobSystem(&m_Pool);
    ASSERT_NO_FATAL_FAILURE(CreateStreamedTerrain());
    constexpr float32 kBetweenRows = 6.0f * kPageMeters; // the strip lies on two rows of pages, away from the camera
    CreateSquareWithRoad(16.0f, kBetweenRows);
    StreamUntilBuilt({m_Square, m_Road});
    const auto countLoaded = [this]
    {
        uint32 loaded = 0;
        for (float32 x = 0.5f * kPageMeters; x < kCenterX; x += kPageMeters)
            loaded += (IsGroundLoadedAt(x, kBetweenRows - 1.0f) ? 1u : 0u) +
                      (IsGroundLoadedAt(x, kBetweenRows + 1.0f) ? 1u : 0u);
        return loaded;
    };
    constexpr uint32 kUnderTheStrip = 24u; // two rows of 12 pages
    constexpr uint32 kLoadsOfOneFrame = PageStreaming::PageResidencyBudget{}.LoadsInFlight / 4u;
    ASSERT_GT(kUnderTheStrip - countLoaded(), kLoadsOfOneFrame) << "one frame starts every load: the case is void";

    MovePoints(m_Road, std::array{Vector3(kCenterX - 1400.0f, 0.0f, kBetweenRows)});
    {
        TestUtils::WorkerBlocker blocker(m_Pool); // the plan is one job, and the region is the next one
        UpdateFrames();
    }
    m_Pool.Submit([] {}, JobSystem::JobPriority::Background).Wait();
    TestUtils::WorkerBlocker blocker(m_Pool);
    constexpr uint32 kMostFrames = 500;
    for (uint32 frame = 0; frame < kMostFrames && countLoaded() < kUnderTheStrip; ++frame)
    {
        Update();
        StreamOneFrame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(countLoaded(), kUnderTheStrip) << "the heights stop loading while the region is made";
}

// No region reads a height between the two regions, where a page lands in each update of the build.
TEST_P(PavingOverStreamedGroundTests, PagesThatLandBesideTheRegionsWhileTheyAreMadeBuildNothingAgain)
{
    if (GetParam())
        m_World.SetJobSystem(&m_Pool);
    ASSERT_NO_FATAL_FAILURE(CreateStreamedTerrain());
    constexpr uint32 kPagesBetween = 5;
    constexpr float32 kNextX = kCenterX - (kPagesBetween + 1u) * kPageMeters;
    m_Square = CreateSquareAt(kCenterX, kCenterZ);
    CreateSquareAt(kNextX, kCenterZ);
    ASSERT_TRUE(LoadGroundAt(kCenterX, kCenterZ));
    ASSERT_TRUE(LoadGroundAt(kNextX, kCenterZ));

    Update();
    Update(); // the first build starts when the ground is at rest
    uint32 landed = 0;
    while (landed < kPagesBetween && Status(m_Square).State != BuildState::Built)
    {
        ++landed;
        const float32 between = kCenterX - static_cast<float32>(landed) * kPageMeters;
        ASSERT_FALSE(IsGroundLoadedAt(between, kCenterZ)) << "the case is void";
        m_Pool.Submit([] {}, JobSystem::JobPriority::Background).Wait();
        TestUtils::WorkerBlocker blocker(m_Pool);
        Update();
        ASSERT_TRUE(LoadGroundAt(between, kCenterZ));
    }
    ASSERT_EQ(Status(m_Square).State, BuildState::Built) << ReasonOf(m_Square);
    EXPECT_EQ(landed > 1u, GetParam()) << "only a worker takes more than one update for the regions";
    for (uint32 update = 0; update < kMaxUpdates; ++update)
    {
        Update();
        ASSERT_EQ(Status(m_Square).State, BuildState::Built) << "the regions are built again, update " << update;
    }
}

// The height store of a terrain can fail, and the terrain then never has a height.
TEST_P(PavingOverStreamedGroundTests, ARegionOverATerrainThatNeverGetsHeightsBuildsWhenTheWaitForItEnds)
{
    if (GetParam())
        m_World.SetJobSystem(&m_Pool);
    CreatePagedTerrain();
    CreateSquareWithRoad(16.0f);
    UpdateWithoutPages();
    ASSERT_EQ(ChunkCount(), 0u) << "a build did not wait for the terrain";

    Update(kFirstBuildDeferBudgetSeconds);
    UpdateWithoutPages();
    EXPECT_EQ(Status(m_Square).State, BuildState::Built) << ReasonOf(m_Square);
    EXPECT_EQ(Status(m_Road).State, BuildState::Built) << ReasonOf(m_Road);
}

INSTANTIATE_TEST_SUITE_P(EachThread, PavingOverStreamedGroundTests, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "PlannedOnAWorker" : "PlannedInTheUpdate"; });

// Only a worker gives a page the time to land between the snapshot of the ground and the landing of the regions.
class PageLandsWhileTheRegionsAreMadeTests : public PavingOverStreamedGroundTests
{
};

// A region that hangs over the terrain's edge missed ground, so the regions follow the pages in their box. The build
// before the edit missed none.
TEST_P(PageLandsWhileTheRegionsAreMadeTests, RegionsThatMissedGroundAreBuiltAgain)
{
    m_World.SetJobSystem(&m_Pool);
    ASSERT_NO_FATAL_FAILURE(CreateStreamedTerrain());
    constexpr float32 kEdgeX = 2048.0f;
    constexpr float32 kInsideX = kEdgeX - 20.0f;
    constexpr float32 kNextX = kInsideX - 3.0f * kPageMeters;
    m_Square = CreateSquareAt(kInsideX, kCenterZ);
    CreateSquareAt(kNextX, kCenterZ);
    ASSERT_TRUE(LoadGroundAt(kInsideX, kCenterZ));
    ASSERT_TRUE(LoadGroundAt(kEdgeX, kCenterZ)); // the last column of samples has a page of its own
    ASSERT_TRUE(LoadGroundAt(kNextX, kCenterZ));
    const auto step = [this]
    {
        DrainPool(m_Pool);
        TestUtils::WorkerBlocker blocker(m_Pool);
        Update();
    };
    const auto moveSquareTo = [this](float32 x)
    {
        const Vector3 center(x, 0.0f, kCenterZ);
        MovePoints(m_Square, std::array{center + Vector3(-5.0f, 0.0f, -5.0f), center + Vector3(5.0f, 0.0f, -5.0f),
                                        center + Vector3(5.0f, 0.0f, 5.0f), center + Vector3(-5.0f, 0.0f, 5.0f)});
    };
    const auto rest = [&]
    {
        for (uint32 update = 0; update < kMaxUpdates; ++update)
            step();
        ASSERT_EQ(Status(m_Square).State, BuildState::Built) << ReasonOf(m_Square);
    };
    ASSERT_NO_FATAL_FAILURE(rest());

    // An edit that stays on the loaded ground tells in which update the regions land.
    const uint64 first = ChunkDigestUnder(m_Square);
    moveSquareTo(kInsideX - 2.0f);
    uint32 landsIn = 0;
    for (; landsIn < kMaxUpdates && ChunkDigestUnder(m_Square) == first; ++landsIn)
        step();
    ASSERT_NO_FATAL_FAILURE(rest());

    const uint64 before = ChunkDigestUnder(m_Square);
    moveSquareTo(kEdgeX);
    for (uint32 update = 1; update < landsIn; ++update)
        step();
    ASSERT_EQ(ChunkDigestUnder(m_Square), before) << "the region landed before the page: the case is void";
    ASSERT_FALSE(IsGroundLoadedAt(kInsideX - kPageMeters, kCenterZ)) << "the case is void";
    ASSERT_TRUE(LoadGroundAt(kInsideX - kPageMeters, kCenterZ));
    step();
    ASSERT_NE(ChunkDigestUnder(m_Square), before) << "the snapshot was not taken in the update before: the case is void";
    step();
    EXPECT_EQ(Status(m_Square).State, BuildState::Pending) << "the page that landed is lost";
    ASSERT_TRUE(PumpUntilBuilt(m_Square));
}

INSTANTIATE_TEST_SUITE_P(OnAWorker, PageLandsWhileTheRegionsAreMadeTests, ::testing::Values(true));

// Pavings over a world in which a mesh moves in every update, so that the scene TLAS gets work in every update.
class PavingWhileAMeshMovesTests : public SplinePavingControllerTests
{
protected:
    void SetUp() override
    {
        SplinePavingControllerTests::SetUp();
        if (IsSkipped())
            return;
        m_World.SetJobSystem(&m_Pool);
        m_Prop = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(Engine::Renderer::PrimitiveGenerator::CubeGuid());
        m_World.AddComponentImmediate(m_Prop, renderer);
        m_World.AddComponentImmediate(m_Prop, Components::LocalBounds{});
        Components::WorldTransform farAway{};
        farAway.Position.X = 1000.0;
        m_World.AddComponentImmediate(m_Prop, farAway);
    }

    void TearDown() override
    {
        SplinePavingControllerTests::TearDown();
        Scene::ReleaseSceneTlas(m_World);
    }

    // One update after the jobs of the update before, in which no job ends. With `treeAtWork` another reader asked for
    // the tree just before it.
    void UpdateWhileTheMeshMoves(bool treeAtWork)
    {
        m_Pool.Submit([] {}, JobSystem::JobPriority::Background).Wait();
        Scene::SceneTlas& tlas = Scene::GetSceneTlas(m_World);
        while (tlas.IsWorkInFlightForTesting())
            std::this_thread::yield();
        auto* transform = m_World.GetComponentForWrite<Components::WorldTransform>(m_Prop);
        transform->Position.Y += 1.0;
        ++transform->Version;
        TestUtils::WorkerBlocker blocker(m_Pool);
        if (treeAtWork)
            tlas.RequestCurrent(m_World);
        Update();
    }

    void ComeToRest()
    {
        for (uint32 update = 0; update < 4u * kMaxUpdates; ++update)
            UpdateWhileTheMeshMoves(false);
    }

    // A square with the default paving, which reads the terrain only, and a road that ends in it with the default strip,
    // which lands on the meshes of the scene.
    void CreateASquareAndItsRoad()
    {
        m_Square = CreateMember({kSmallSquare[0], kSmallSquare[1], kSmallSquare[2], kSmallSquare[3]}, true,
                                Components::SplineNetworkMemberKind::Area);
        m_World.AddComponentImmediate(m_Square, Components::SplinePaving{});
        m_Road = CreateMember({kRoadPoints[0], kRoadPoints[1]}, false, Components::SplineNetworkMemberKind::Road);
        const Components::SplineExtrude strip{};
        ASSERT_EQ(strip.ConformTarget, Components::SplineConformTarget::Scene) << "the default changed: the case is void";
        m_World.AddComponentImmediate(m_Road, strip);
    }

    // The tree is at work in every second update, from the first one when `treeAtWorkFirst`.
    void ExpectBothChangeInOneUpdate(bool treeAtWorkFirst)
    {
        const uint64 region = ChunkDigestUnder(m_Square);
        const uint64 strip = ChunkDigestUnder(m_Road);
        for (uint32 update = 0; update < 8u * kMaxUpdates; ++update)
        {
            UpdateWhileTheMeshMoves((update % 2u == 0u) == treeAtWorkFirst);
            const bool regionChanged = ChunkDigestUnder(m_Square) != region;
            ASSERT_EQ(ChunkDigestUnder(m_Road) != strip, regionChanged)
                << "in update " << update << " only the " << (regionChanged ? "region" : "strip") << " changed";
            if (regionChanged)
                return ComeToRest();
        }
        FAIL() << "the region never changed";
    }

    inline static const std::vector<Vector3> kSmallSquare{{-5.0f, 0.0f, -5.0f}, {5.0f, 0.0f, -5.0f}, {5.0f, 0.0f, 5.0f}, {-5.0f, 0.0f, 5.0f}};
    inline static const std::vector<Vector3> kLargeSquare{{-9.0f, 0.0f, -9.0f}, {9.0f, 0.0f, -9.0f}, {9.0f, 0.0f, 9.0f}, {-9.0f, 0.0f, 9.0f}};
    inline static const std::vector<Vector3> kRoadPoints{{-18.0f, 0.0f, 0.0f}, {-2.0f, 0.0f, 0.0f}};
    ECS::EntityHandle m_Square{};
    ECS::EntityHandle m_Road{};

private:
    JobSystem::WorkStealingThreadPool m_Pool{1};
    ECS::EntityHandle m_Prop{};
};

// A strip with the default conform target lands on the meshes of the scene. It changes in the update in which the region
// that trims it changes: when the region grows and shrinks, when the whole network moves, and when the paving goes and
// comes back.
TEST_F(PavingWhileAMeshMovesTests, AStripOnTheSceneChangesInTheUpdateOfItsRegion)
{
    CreateFlatTerrain();
    ASSERT_NO_FATAL_FAILURE(CreateASquareAndItsRoad());
    ComeToRest();
    ASSERT_EQ(Status(m_Square).State, BuildState::Built);
    ASSERT_EQ(Status(m_Road).State, BuildState::Built);

    const Vector3 aside(0.0f, 0.0f, 4.0f);
    for (const bool treeAtWorkFirst : {true, false})
    {
        SCOPED_TRACE(treeAtWorkFirst ? "the tree is at work in the even updates" : "the tree is at work in the odd updates");
        MovePoints(m_Square, kLargeSquare);
        ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(treeAtWorkFirst)) << "the region grew";
        MovePoints(m_Square, kSmallSquare);
        ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(treeAtWorkFirst)) << "the region shrank";

        std::vector<Vector3> squareAside = kSmallSquare;
        std::vector<Vector3> roadAside = kRoadPoints;
        for (std::vector<Vector3>* points : {&squareAside, &roadAside})
            for (Vector3& point : *points)
                point = point + aside;
        MovePoints(m_Square, squareAside);
        MovePoints(m_Road, roadAside);
        ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(treeAtWorkFirst)) << "the network moved";
        MovePoints(m_Square, kSmallSquare);
        MovePoints(m_Road, kRoadPoints);
        ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(treeAtWorkFirst)) << "the network moved back";

        m_World.RemoveComponentImmediate<Components::SplinePaving>(m_Square);
        ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(treeAtWorkFirst)) << "the paving went";
        m_World.AddComponentImmediate(m_Square, Components::SplinePaving{});
        ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(treeAtWorkFirst)) << "the paving came back";
    }
}

// Where no terrain is, a first build waits for no ground: a strip and the region that trims it come in one update.
TEST_F(PavingWhileAMeshMovesTests, AStripAndItsRegionComeInOneUpdateWhereNoTerrainIs)
{
    ASSERT_NO_FATAL_FAILURE(CreateASquareAndItsRoad());
    ASSERT_NO_FATAL_FAILURE(ExpectBothChangeInOneUpdate(/*treeAtWorkFirst*/ true));
    EXPECT_EQ(Status(m_Square).State, BuildState::Built);
    EXPECT_EQ(Status(m_Road).State, BuildState::Built);
}

// A road that is switched off has no strip to wait for. Its region builds without it, and no recipe asks for a tree.
TEST_F(PavingWhileAMeshMovesTests, ARegionDoesNotWaitForTheStripOfARoadThatIsSwitchedOff)
{
    CreateFlatTerrain();
    ASSERT_NO_FATAL_FAILURE(CreateASquareAndItsRoad());
    ComeToRest();
    const uint64 regionWithTheRoad = ChunkDigestUnder(m_Square);
    const uint64 requests = Scene::GetSceneTlas(m_World).GetRequestCountForTesting();

    m_World.SetEntityEnabledImmediate(m_Road, false);
    ComeToRest();
    EXPECT_NE(ChunkDigestUnder(m_Square), regionWithTheRoad) << "the region still waits";
    EXPECT_EQ(Status(m_Square).State, BuildState::Built);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
    EXPECT_EQ(Scene::GetSceneTlas(m_World).GetRequestCountForTesting(), requests);
}

// A square is deleted while its new region waits for the tree: the region goes with it, and the strip loses its trims.
TEST_F(PavingWhileAMeshMovesTests, ASquareThatIsDeletedWhileItsRegionWaitsLeavesAnUntrimmedStrip)
{
    CreateFlatTerrain();
    ASSERT_NO_FATAL_FAILURE(CreateASquareAndItsRoad());
    m_World.RemoveComponentImmediate<Components::SplinePaving>(m_Square);
    ComeToRest();
    const uint64 untrimmed = ChunkDigestUnder(m_Road);
    m_World.AddComponentImmediate(m_Square, Components::SplinePaving{});
    ComeToRest();
    const uint64 region = ChunkDigestUnder(m_Square);
    ASSERT_NE(ChunkDigestUnder(m_Road), untrimmed) << "the region trims no strip: the case is void";

    MovePoints(m_Square, kLargeSquare);
    for (uint32 update = 0; update < kMaxUpdates; ++update)
        UpdateWhileTheMeshMoves(true);
    ASSERT_EQ(ChunkDigestUnder(m_Square), region) << "the region did not wait: the case is void";
    ASSERT_EQ(Status(m_Square).State, BuildState::Pending);

    m_World.DestroyEntityImmediate(m_Square);
    ComeToRest();
    EXPECT_EQ(ChunkDigestUnder(m_Road), untrimmed);
    EXPECT_EQ(Status(m_Road).State, BuildState::Built);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
}

// A paving reads the meshes of the scene only when it builds. At rest it asks for no tree, and an edit builds it again.
TEST_F(PavingWhileAMeshMovesTests, APavingAtRestAsksForNoTree)
{
    CreateFlatTerrain();
    const ECS::EntityHandle square = CreateSquare();
    Components::SplinePaving paving{};
    paving.ConformTarget = Components::SplineConformTarget::Scene;
    m_World.AddComponentImmediate(square, paving);
    ComeToRest();
    ASSERT_EQ(Status(square).State, BuildState::Built);
    const uint64 builtDigest = ChunkDigestUnder(square);
    const uint64 requests = Scene::GetSceneTlas(m_World).GetRequestCountForTesting();
    ASSERT_GT(requests, 0u) << "the paving did not build on the meshes: the case is void";

    for (uint32 update = 0; update < 4u; ++update)
        UpdateWhileTheMeshMoves(false);
    EXPECT_EQ(Scene::GetSceneTlas(m_World).GetRequestCountForTesting(), requests);

    m_World.GetComponentForWrite<Components::SplinePaving>(square)->BorderWidth = 0.75f;
    ComeToRest();
    EXPECT_EQ(Status(square).State, BuildState::Built);
    EXPECT_NE(ChunkDigestUnder(square), builtDigest);
}

// Pure-headless paving test (no SharedHeadlessDevice / no Vulkan / no RenderServices):
// never skips on GPU-less headless servers.
TEST(SplinePavingHeadless, BuildsLidAndBorderCpuMeshesWithoutRenderServices)
{
    const bool ownsSplines = !SplineECS::SplineService::IsInitialized();
    if (ownsSplines)
        SplineECS::SplineService::Initialize();
    const bool ownsNetwork = !SplineECS::SplineNetwork::IsInitialized();
    if (ownsNetwork)
        SplineECS::SplineNetwork::Initialize();
    const bool ownsTerrain = !TerrainECS::TerrainService::IsInitialized();
    if (ownsTerrain)
        TerrainECS::TerrainService::Initialize();
    struct ServiceGuard
    {
        bool OwnsTerrain = false;
        bool OwnsNetwork = false;
        bool OwnsSplines = false;
        SplineECS::SplineHandle Handle{};
        ~ServiceGuard()
        {
            if (Handle.IsValid() && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Get().DestroySpline(Handle);
            if (OwnsTerrain && TerrainECS::TerrainService::IsInitialized())
                TerrainECS::TerrainService::Shutdown();
            if (OwnsNetwork && SplineECS::SplineNetwork::IsInitialized())
                SplineECS::SplineNetwork::Shutdown();
            if (OwnsSplines && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
        }
    } guard{ownsTerrain, ownsNetwork, ownsSplines};

    ECS::World world;
    auto& splines = SplineECS::SplineService::Get();
    guard.Handle = splines.CreateSpline(Spline::SplineType::Linear, /*closed=*/true);
    auto* data = splines.GetSplineData(guard.Handle);
    data->AddPoint(Vector3(-5.0f, 0.0f, -5.0f), 1.0f);
    data->AddPoint(Vector3(5.0f, 0.0f, -5.0f), 1.0f);
    data->AddPoint(Vector3(5.0f, 0.0f, 5.0f), 1.0f);
    data->AddPoint(Vector3(-5.0f, 0.0f, 5.0f), 1.0f);
    splines.RebuildCache(guard.Handle);

    const ECS::EntityHandle square = world.CreateEntity();
    Components::SplineComponent spline{};
    spline.SplineDataIndex = guard.Handle.Index();
    spline.SplineDataGeneration = guard.Handle.Generation();
    Components::SplineNetworkMember member{};
    member.Kind = Components::SplineNetworkMemberKind::Area;
    world.AddComponentImmediate(square, spline);
    world.AddComponentImmediate(square, member);
    world.AddComponentImmediate(square, Components::WorldTransform{});
    world.AddComponentImmediate(square, Components::SplinePaving{});

    Rendering::MeshGPURegistry headlessRegistry;
    RecipeControllers headlessControllers(headlessRegistry);
    SplineECS::SplineNetwork::Get().Update(world);
    headlessControllers.Update(world, nullptr, nullptr, kFrameSeconds);
    world.ProcessCommands();

    EXPECT_EQ(headlessControllers.BuildStates().StateOf(world, square).State, BuildState::Built);

    uint32 chunks = 0u;
    world.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>,
                ECS::Read<Components::Parent>>()
        .Each([square, &chunks, &headlessRegistry](ECS::EntityHandle, const Components::RuntimeOnlyEntity&,
                                                   const Components::MeshRenderer& mr,
                                                   const Components::Parent& link) {
            if (link.Entity != square)
                return;
            ++chunks;
            const Rendering::MeshGPUEntry* entry =
                headlessRegistry.Find(Rendering::MeshGPUHandle(mr.meshGpuHandleId));
            ASSERT_NE(entry, nullptr);
            EXPECT_EQ(entry->uploadSeq, 0u);
            EXPECT_NE(entry->contentHash, 0u);
            ASSERT_NE(entry->cpuMesh, nullptr);
            EXPECT_FALSE(entry->cpuMesh->Vertices.empty());
            EXPECT_FALSE(entry->cpuMesh->Indices.empty());
        });
    EXPECT_EQ(chunks, 2u);
    EXPECT_EQ(headlessRegistry.GetEntryCount(), 2u);

    headlessControllers.ReleaseSceneScoped(world, nullptr);
    world.ProcessCommands();
    EXPECT_EQ(headlessRegistry.GetEntryCount(), 0u);
}

} // namespace
} // namespace GameEngine::SplineRecipes
