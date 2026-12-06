#include <gtest/gtest.h>

#include "Editor/Hierarchy/HierarchyEmptyParent.h"
#include "Inspectors/ComponentPresets.h"
#include "TestTempDir.h"

#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

#include <cstddef>
#include <fstream>
#include <vector>

// A terrain area preset on a new terrain changes the ground inside its area at once: the preset's
// starting values reach the bake. The terrain is what Create > Terrain gives: flat ground at the
// entity's height under the default surface rules, which put grass (channel 0) on flat ground.
namespace
{
using namespace GameEngine;
using Editor::ComponentPreset;

constexpr uint32 kHeightmapDim = 129;
constexpr float32 kWorldSize = 256.0f;
constexpr float32 kHeightScale = 64.0f;
// The texel under the area's center: the terrain and the area both sit at the world origin.
constexpr uint32 kCenter = kHeightmapDim / 2;
constexpr std::size_t kCenterIndex = static_cast<std::size_t>(kCenter) * kHeightmapDim + kCenter;

struct GroundAfterBake
{
    float32 CenterHeightMeters = 0.0f;
    uint8 CenterSplat[4] = {};
};

// One terrain for one bake, on the service another suite may already run: the service is
// shut down only when this scope started it.
class ScopedBakeTerrain
{
  public:
    explicit ScopedBakeTerrain(const Terrain::TerrainConfig& config)
        : m_OwnsService(!TerrainECS::TerrainService::IsInitialized())
    {
        if (m_OwnsService)
            TerrainECS::TerrainService::Initialize();
        m_Handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
    }
    ~ScopedBakeTerrain()
    {
        TerrainECS::TerrainService::Get().DestroyTerrain(m_Handle);
        if (m_OwnsService)
            TerrainECS::TerrainService::Shutdown();
    }
    ScopedBakeTerrain(const ScopedBakeTerrain&) = delete;
    ScopedBakeTerrain& operator=(const ScopedBakeTerrain&) = delete;

    TerrainECS::TerrainHandle Handle() const { return m_Handle; }

  private:
    bool m_OwnsService = false;
    TerrainECS::TerrainHandle m_Handle{};
};

void CreateNewTerrain(ECS::World& world, TerrainECS::TerrainHandle handle)
{
    const ECS::EntityHandle terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = kWorldSize;
    terrain.SizeZ = kWorldSize;
    terrain.HeightScale = kHeightScale;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    world.AddComponentImmediate(terrainEntity, terrain);
    world.AddComponentImmediate(terrainEntity, Components::WorldTransform{});

    const ECS::EntityHandle rules = world.CreateEntity();
    Components::TerrainModifierVolume global{};
    global.Shape = Components::TerrainVolumeShape::Global;
    world.AddComponentImmediate(rules, global);
    world.AddComponentImmediate(rules, Components::WorldTransform{});
    world.AddComponentImmediate(rules, TerrainECS::MakeDefaultTerrainSurfaceRules(0.0f, kHeightScale));
}

// Bakes a new terrain, with `preset` applied to a new empty entity at the origin when one is given.
GroundAfterBake BakeNewTerrain(const ComponentPreset* preset)
{
    Terrain::TerrainConfig config{};
    config.HeightmapWidth = kHeightmapDim;
    config.HeightmapHeight = kHeightmapDim;
    config.WorldSizeX = kWorldSize;
    config.WorldSizeZ = kWorldSize;
    config.HeightScale = kHeightScale;
    config.LODLevels = 4;
    const ScopedBakeTerrain scope(config);
    TerrainECS::TerrainService& service = TerrainECS::TerrainService::Get();
    const TerrainECS::TerrainHandle handle = scope.Handle();
    TerrainECS::TerrainData* data = service.GetTerrainData(handle);
    data->MarkFullDirty();
    service.RebuildQuadtree(handle);
    data->ResetSplatmapAndCommitRange();

    ECS::World world;
    CreateNewTerrain(world, handle);
    if (preset)
    {
        const ECS::EntityHandle area = world.CreateEntity();
        world.AddComponentImmediate(area, Components::MakeName(Editor::kEmptyEntityName));
        world.AddComponentImmediate(area, Components::WorldTransform{});
        std::vector<uint8_t> firstAdd;
        Editor::ApplyTerrainAreaPreset(world, area, *Editor::FindTerrainAreaPreset(*preset), firstAdd);
    }

    TerrainECS::TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    GroundAfterBake ground;
    ground.CenterHeightMeters = data->Heightfield.GetSample(kCenter, kCenter) * kHeightScale;
    for (std::size_t channel = 0; channel < 4; ++channel)
        ground.CenterSplat[channel] = data->Splatmap[kCenterIndex * 4 + channel];
    return ground;
}

std::size_t HeaviestChannel(const GroundAfterBake& ground)
{
    std::size_t heaviest = 0;
    for (std::size_t channel = 1; channel < 4; ++channel)
        if (ground.CenterSplat[channel] > ground.CenterSplat[heaviest])
            heaviest = channel;
    return heaviest;
}

} // namespace

TEST(TerrainAreaPresetGround, APaintAreaChangesTheSurfaceInsideTheArea)
{
    constexpr uint32 kBrushChannel = 2;
    Editor::SceneTools::TerrainBrushTool::GetSettings().SetPaintLayer(kBrushChannel);
    const ComponentPreset paint = ComponentPreset::TerrainPaintArea;

    const GroundAfterBake before = BakeNewTerrain(nullptr);
    const GroundAfterBake after = BakeNewTerrain(&paint);

    ASSERT_EQ(HeaviestChannel(before), 0u) << "a new terrain is grass on flat ground";
    EXPECT_EQ(HeaviestChannel(after), kBrushChannel) << "the area paints the brush's material over the grass";
}

TEST(TerrainAreaPresetGround, AHeightOffsetAreaRaisesTheGroundInsideTheAreaByThreeMeters)
{
    const ComponentPreset offset = ComponentPreset::TerrainHeightOffsetArea;

    const GroundAfterBake before = BakeNewTerrain(nullptr);
    const GroundAfterBake after = BakeNewTerrain(&offset);

    EXPECT_NEAR(after.CenterHeightMeters - before.CenterHeightMeters, 3.0f, 1.0e-3f);
}

// A saved area keeps the values its scene holds. A field the scene does not name takes the
// component's default, which the presets do not change: their values are the presets' own.
TEST(TerrainAreaPresetGround, ASavedAreaLoadsWithItsSavedValues)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("ge_terrain_area_preset")};
    const auto scenePath = dir.Path() / "saved_areas.scene";
    {
        std::ofstream file(scenePath);
        file << "[scene name=\"SavedAreas\" version=1]\n"
                "\n"
                "[entity id=\"paint\"]\n"
                "TerrainModifierVolume.shape = 0\n"
                "TerrainPaintLayerEffect.layerIndex = 1\n"
                "\n"
                "[entity id=\"offset\"]\n"
                "TerrainModifierVolume.shape = 0\n"
                "TerrainHeightOffsetEffect.blend = 1\n"
                "\n"
                "[entity id=\"grass\"]\n"
                "TerrainModifierVolume.shape = 0\n"
                "TerrainGrassEffect.densityScale = 0.25\n";
    }

    ECS::World world;
    const auto result = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(result) << result.Error->message;

    std::size_t found = 0;
    world.Query<ECS::Read<Components::TerrainPaintLayerEffect>>().Each(
        [&found](const Components::TerrainPaintLayerEffect& paint) {
            ++found;
            EXPECT_EQ(paint.LayerIndex, 1u);
            EXPECT_FALSE(paint.Replace);
        });
    world.Query<ECS::Read<Components::TerrainHeightOffsetEffect>>().Each(
        [&found](const Components::TerrainHeightOffsetEffect& offset) {
            ++found;
            EXPECT_FLOAT_EQ(offset.Offset, 0.0f);
        });
    world.Query<ECS::Read<Components::TerrainGrassEffect>>().Each(
        [&found](const Components::TerrainGrassEffect& grass) {
            ++found;
            EXPECT_FLOAT_EQ(grass.DensityScale, 0.25f);
            EXPECT_FLOAT_EQ(grass.HeightScale, 1.0f);
        });
    EXPECT_EQ(found, 3u);
}
