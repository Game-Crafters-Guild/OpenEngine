// The asset picker's placeholder names its one accepted type by the type's name, for every asset type.

#include <gtest/gtest.h>

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetSearchProvider.h"
#include "Core/Engine.h"

#include <map>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

EngineCore& StartedEngine()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
    {
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        EXPECT_TRUE(engine.Initialize(config));
    }
    return engine;
}

std::string PlaceholderFor(const std::vector<AssetType>& types)
{
    AssetSearchProvider provider(&StartedEngine().GetAssetManager().GetRegistry());
    provider.SetTypeFilter(types);
    return provider.GetPlaceholderText();
}

// Every type the engine declares: the enum's values run from 0 without a gap (GE_ASSET_TYPE_LIST).
std::vector<AssetType> EveryAssetType()
{
    std::vector<AssetType> types;
    for (int value = 0; IsRecognizedAssetType(static_cast<AssetType>(value)); ++value)
        types.push_back(static_cast<AssetType>(value));
    return types;
}

// The placeholder of a picker for each one type. Unknown is no type a user picks: it names none.
const std::map<AssetType, std::string>& ExpectedPlaceholders()
{
    static const std::map<AssetType, std::string> kExpected = {
        {AssetType::Unknown, "Search assets..."},
        {AssetType::Texture, "Search Texture assets..."},
        {AssetType::CubeLut, "Search Cube LUT assets..."},
        {AssetType::Model, "Search Model assets..."},
        {AssetType::Audio, "Search Audio assets..."},
        {AssetType::Script, "Search Script assets..."},
        {AssetType::Scene, "Search Scene assets..."},
        {AssetType::Material, "Search Material assets..."},
        {AssetType::Shader, "Search Shader assets..."},
        {AssetType::RenderPipeline, "Search Render Pipeline assets..."},
        {AssetType::Font, "Search Font assets..."},
        {AssetType::Animation, "Search Animation assets..."},
        {AssetType::AnimationLibrary, "Search Animation Library assets..."},
        {AssetType::AnimationController, "Search Animation Controller assets..."},
        {AssetType::SpriteFrames, "Search Sprite Frames assets..."},
        {AssetType::Timeline, "Search Timeline assets..."},
        {AssetType::ClipSet, "Search Clip Set assets..."},
        {AssetType::UILayout, "Search UI Layout assets..."},
        {AssetType::UIStyle, "Search Style Sheet assets..."},
        {AssetType::Graph, "Search Graph assets..."},
        {AssetType::XML, "Search XML assets..."},
        {AssetType::Video, "Search Video assets..."},
        {AssetType::NavigationGrid, "Search Navigation Grid assets..."},
        {AssetType::OceanDepthCache, "Search Ocean Depth Cache assets..."},
        {AssetType::OceanWaveSpectrum, "Search Ocean Wave Spectrum assets..."},
        {AssetType::OceanFFTCollision, "Search Ocean FFT Collision assets..."},
        {AssetType::OceanSettings, "Search Ocean Settings assets..."},
        {AssetType::OceanPreset, "Search Ocean Preset assets..."},
        {AssetType::SkeletonProfile, "Search Skeleton Profile assets..."},
        {AssetType::HumanoidRig, "Search Humanoid Rig assets..."},
        {AssetType::RetargetMap, "Search Retarget Map assets..."},
        {AssetType::NativeSource, "Search C++ Source assets..."},
        {AssetType::FlareAtlas, "Search Flare Atlas assets..."},
        {AssetType::LensFlareDefinition, "Search Lens Flare assets..."},
        {AssetType::TerrainHeightmap, "Search Terrain Heightmap assets..."},
        {AssetType::TerrainZoneData, "Search Terrain Zone Data assets..."},
        {AssetType::TerrainHeightLayer, "Search Terrain Height Layer assets..."},
        {AssetType::TerrainMaterialLibrary, "Search Terrain Material Library assets..."},
        {AssetType::AnimationGraph, "Search Animation Graph assets..."},
        {AssetType::ParticleStack, "Search Particle Stack assets..."},
        {AssetType::NavigationSurfaceData, "Search Navigation Surface Data assets..."},
        {AssetType::DayCycleProfile, "Search Day Cycle Profile assets..."},
        {AssetType::Prefab, "Search Prefab assets..."},
        {AssetType::AiOptionSet, "Search AI Option Set assets..."},
        {AssetType::AiStateTree, "Search AI Program assets..."},
        {AssetType::ParticleSheet, "Search Particle Sheet assets..."},
    };
    return kExpected;
}

} // namespace

// One row per declared type: a type added to the list with no row here fails, so its name is read.
TEST(AssetPickerPlaceholder, NamesEveryTypeByItsName)
{
    const std::vector<AssetType> types = EveryAssetType();
    EXPECT_EQ(types.size(), ExpectedPlaceholders().size()) << "a type has no expected placeholder";
    for (const AssetType type : types)
    {
        const auto expected = ExpectedPlaceholders().find(type);
        if (expected == ExpectedPlaceholders().end())
        {
            ADD_FAILURE() << AssetTypeToString(type) << " has no expected placeholder";
            continue;
        }
        EXPECT_EQ(PlaceholderFor({type}), expected->second) << AssetTypeToString(type);
    }
}

TEST(AssetPickerPlaceholder, APickerForSeveralTypesReadsSearchAssets)
{
    EXPECT_EQ(PlaceholderFor({AssetType::Texture, AssetType::Model}), "Search assets...");
}
