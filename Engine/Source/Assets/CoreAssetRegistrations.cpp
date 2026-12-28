#include "Assets/CoreAssetRegistrations.h"

#include "AIECS/Assets/AiOptionSetAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/AnimationController.h"
#include "Animation/AnimationLibrary.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "Animation/SpriteFrames.h"
#include "Animation/TimelineAsset.h"
#include "Assets/AudioAsset.h"
#include "Assets/AnimationClip.h"
#include "Assets/BinaryAsset.h"
#include "Assets/ClipSetAsset.h"
#include "Assets/CubeLutAsset.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/RenderPipelineAsset.h"
#include "Assets/ScriptAsset.h"
#include "Assets/ShaderProgramAsset.h"
#include "Assets/ShaderSourceAsset.h"
#include "Assets/TextureAsset.h"
#include "Assets/AnimationGraphAsset.h"
#include "Assets/NavGridAsset.h"
#include "Assets/DayCycleProfile.h"
#include "Assets/NavSurfaceAsset.h"
#include "Assets/SceneAsset.h"
#include "Graph/GraphAsset.h"
#include "Ocean/OceanDepthCacheAsset.h"
#include "Ocean/OceanFFTCollisionAsset.h"
#include "Ocean/OceanPreset/OceanPresetAsset.h"
#include "Ocean/OceanSettingsAsset.h"
#include "Types/PathUtils.h"

#include "AssetCore/AssetTypes.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace GameEngine
{

namespace
{
constexpr int32 kCoreAssetTypePriority = 100;
constexpr int32 kScriptAssetTypePriority = 50;

template <typename TAsset>
SharedPtr<Asset> CreateAssetAtPath(const AssetMetadata& metadata)
{
    return std::make_shared<TAsset>(metadata.Guid, metadata.Path);
}

// A scene or a prefab: one text asset class, typed by the file's registered type.
SharedPtr<Asset> CreateSceneTextAsset(const AssetMetadata& metadata)
{
    return std::make_shared<SceneAsset>(metadata.Guid, metadata.Path, metadata.Type);
}

// BinaryAsset keeps the typed category with generic storage/path handling, for
// payloads their owning systems decode themselves.
SharedPtr<Asset> CreateBinaryAsset(const AssetMetadata& metadata)
{
    return std::make_shared<BinaryAsset>(metadata.Guid, metadata.Path, metadata.Type);
}

// A .shader file is a program description; every other shader extension is source text.
SharedPtr<Asset> CreateShaderAsset(const AssetMetadata& metadata)
{
    std::string ext = PathToNativeUtf8(metadata.Path.OnDisk().extension());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c)
                   { return static_cast<char>(std::tolower(c)); });

    if (ext == ".shader")
        return std::make_shared<ShaderProgramAsset>(metadata.Guid, metadata.Path);
    return std::make_shared<ShaderSourceAsset>(metadata.Guid, metadata.Path);
}

// Registers a factory for the type under the type's default extensions; the log line names
// the type (AssetTypeDisplayName). A type that is already registered keeps its registration.
void RegisterCoreType(AssetTypeRegistry& typeRegistry, AssetType type, AssetFactory factory,
                      int32 priority = kCoreAssetTypePriority)
{
    if (typeRegistry.IsAssetTypeRegistered(type))
        return;

    const String typeName = AssetTypeDisplayName(type);
    const AssetTypeRegistration registration(type, GetDefaultExtensionsForAssetType(type),
                                             std::move(factory), priority);
    if (typeRegistry.RegisterAssetType(registration))
        Logger::Log::Info("{} type registered successfully", typeName);
    else
        Logger::Log::Warning("Failed to register {} type", typeName);
}
} // namespace

void RegisterCoreAssetTypes(AssetTypeRegistry& typeRegistry)
{
    RegisterCoreType(typeRegistry, AssetType::Audio, &CreateAssetAtPath<AudioAsset>);

    // Not on wasm: model decode is the desktop import pipeline (see
    // ParserRegistry); wasm loads cooked meshes instead.
#if !defined(__EMSCRIPTEN__)
    RegisterCoreType(typeRegistry, AssetType::Model, &CreateAssetAtPath<ModelAsset>);
#endif

    RegisterCoreType(typeRegistry, AssetType::Texture, &CreateAssetAtPath<TextureAsset>);
    RegisterCoreType(typeRegistry, AssetType::CubeLut, &CreateAssetAtPath<CubeLutAsset>);
    RegisterCoreType(typeRegistry, AssetType::Animation, &CreateAssetAtPath<AnimationClip>);

    // Humanoid retargeting. The compound extensions (.profile.json /
    // .humanoidrig.json / .retargetmap.json) are recognized via AssetParser
    // subclasses; these factories construct the right Asset subclass once the
    // type is known.
    RegisterCoreType(typeRegistry, AssetType::SkeletonProfile,
                     &CreateAssetAtPath<Animation::SkeletonProfile>);

    // Animation libraries provide stable names for clip, timeline, montage, and
    // controller references.
    RegisterCoreType(typeRegistry, AssetType::AnimationLibrary,
                     &CreateAssetAtPath<Animation::AnimationLibrary>);
    RegisterCoreType(typeRegistry, AssetType::AnimationController,
                     &CreateAssetAtPath<Animation::AnimationController>);
    RegisterCoreType(typeRegistry, AssetType::SpriteFrames,
                     &CreateAssetAtPath<Animation::SpriteFrames>);
    RegisterCoreType(typeRegistry, AssetType::Timeline, &CreateAssetAtPath<Animation::TimelineAsset>);
    RegisterCoreType(typeRegistry, AssetType::AnimationGraph,
                     &CreateAssetAtPath<AnimationGraphAsset>);
    RegisterCoreType(typeRegistry, AssetType::ClipSet, &CreateAssetAtPath<ClipSetAsset>);
    RegisterCoreType(typeRegistry, AssetType::HumanoidRig,
                     &CreateAssetAtPath<Animation::HumanoidRig>);
    RegisterCoreType(typeRegistry, AssetType::RetargetMap,
                     &CreateAssetAtPath<Animation::RetargetMap>);

    RegisterCoreType(typeRegistry, AssetType::Material, &CreateAssetAtPath<MaterialAsset>);
    RegisterCoreType(typeRegistry, AssetType::Shader, &CreateShaderAsset);

    // Script compilation and hot-reload remain the responsibility of
    // ScriptManager; the asset system just loads script text.
    RegisterCoreType(typeRegistry, AssetType::Script, &CreateAssetAtPath<ScriptAsset>,
                     kScriptAssetTypePriority);

    // Text content for inspector and tooling (runtime loads via SceneIO).
    RegisterCoreType(typeRegistry, AssetType::Scene, &CreateSceneTextAsset);
    RegisterCoreType(typeRegistry, AssetType::Prefab, &CreateSceneTextAsset);

    RegisterCoreType(typeRegistry, AssetType::NavigationGrid, &CreateAssetAtPath<NavGridAsset>);
    RegisterCoreType(typeRegistry, AssetType::NavigationSurfaceData, &CreateAssetAtPath<NavSurfaceAsset>);
    RegisterCoreType(typeRegistry, AssetType::DayCycleProfile, &CreateAssetAtPath<DayCycleProfile>);
    RegisterCoreType(typeRegistry, AssetType::AiOptionSet, &CreateAssetAtPath<AIECS::AiOptionSetAsset>);
    RegisterCoreType(typeRegistry, AssetType::AiStateTree, &CreateAssetAtPath<AIECS::AiStateTreeAsset>);

    // The ocean decodes its wave spectrum payload itself.
    RegisterCoreType(typeRegistry, AssetType::OceanDepthCache, &CreateAssetAtPath<Ocean::OceanDepthCache>);
    RegisterCoreType(typeRegistry, AssetType::OceanWaveSpectrum, &CreateBinaryAsset);
    RegisterCoreType(typeRegistry, AssetType::OceanFFTCollision, &CreateAssetAtPath<Ocean::OceanFFTCollision>);
    RegisterCoreType(typeRegistry, AssetType::OceanSettings, &CreateAssetAtPath<Ocean::OceanSettings>);
    RegisterCoreType(typeRegistry, AssetType::OceanPreset, &CreateAssetAtPath<Ocean::OceanPreset>);

    // Raw terrain heightmaps (.r16/.r32). 16-bit PNG heightmaps import as
    // regular Texture assets; this type covers only the raw formats textures
    // don't own. The HeightfieldData loaders decode them at bake time (square
    // dims inferred from file size).
    RegisterCoreType(typeRegistry, AssetType::TerrainHeightmap, &CreateBinaryAsset);

    // One zone's brush-authored R32F offset field, R8 weight mask or RGBA32F
    // colour, GUID-referenced from a TerrainSculptZone / TerrainPaintZone /
    // TerrainColorZone component.
    // TerrainZonePayloadCodec decodes/encodes it in TerrainService at bake and
    // save time.
    RegisterCoreType(typeRegistry, AssetType::TerrainZoneData, &CreateBinaryAsset);

    // A terrain's authored height layer, GUID-referenced from the Terrain
    // component. TerrainService reads it (LoadHeightLayer); the editor's save writes it.
    RegisterCoreType(typeRegistry, AssetType::TerrainHeightLayer, &CreateBinaryAsset);

    RegisterCoreType(typeRegistry, AssetType::RenderPipeline, &CreateAssetAtPath<RenderPipelineAsset>);

    // Material and game-logic graphs.
    RegisterCoreType(typeRegistry, AssetType::Graph, &CreateAssetAtPath<GraphAsset>);
}

} // namespace GameEngine
