#include "EZTreeECS/Systems/EZTreeExtractionSystem.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/WorldTemplateImplementations.inl"
#include "EZTree/EZTreeOptions.h"
#include "EZTreeECS/Components/EZTreeComponent.h"
#include "EZTreeECS/EZTreeDefaultTextures.h"
#include "EZTreeECS/EZTreeRuntimeMaterials.h"
#include "EZTreeECS/EZTreeService.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowCasterChangeStage.h"
#include "Engine/Rendering/WindVolumeResolver.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Materials/MaterialDocument.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>


namespace GameEngine::EZTreeECS
{
namespace
{

GUID DeriveTreeRuntimeGuid(uint64 worldId, ECS::EntityHandle entity, std::string_view suffix)
{
    std::string key;
    key.reserve(48u + suffix.size());
    key += "engine/ez-tree/world/";
    key += std::to_string(worldId);
    key += "/entity/";
    key += std::to_string(entity.Bits());
    key += '/';
    key.append(suffix.data(), suffix.size());
    return GUID::Derive(GUID::Null(), key);
}

GUID RuntimeGuidFromComponent(uint64 worldId, ECS::EntityHandle entity, uint64 hash)
{
    return DeriveTreeRuntimeGuid(worldId, entity, std::to_string(hash));
}

GUID RuntimeMaterialGuidFromComponent(uint64 worldId, ECS::EntityHandle entity)
{
    return DeriveTreeRuntimeGuid(worldId, entity, "material/bark");
}

GUID RuntimeFallbackMaterialGuidFromComponent(uint64 worldId, ECS::EntityHandle entity)
{
    return DeriveTreeRuntimeGuid(worldId, entity, "material/bark-static");
}

GUID RuntimeLeafMaterialGuidFromComponent(uint64 worldId, ECS::EntityHandle entity)
{
    return DeriveTreeRuntimeGuid(worldId, entity, "material/leaves");
}

GUID RuntimeLeafFallbackMaterialGuidFromComponent(uint64 worldId, ECS::EntityHandle entity)
{
    return DeriveTreeRuntimeGuid(worldId, entity, "material/leaves-static");
}

GUID RuntimeTrellisMaterialGuidFromComponent(uint64 worldId, ECS::EntityHandle entity)
{
    return DeriveTreeRuntimeGuid(worldId, entity, "material/trellis");
}

GUID GuidFromArray(const std::array<uint8, 16>& bytes)
{
    GUID::Data data{};
    std::copy(bytes.begin(), bytes.end(), data.begin());
    return GUID(data);
}

void WriteGuidToBytes(const GUID& guid, uint8 (&out)[16])
{
    std::memcpy(out, guid.GetData().data(), 16);
}

GUID MaterialOrDefault(const std::array<uint8, 16>& materialBytes)
{
    GUID material = GuidFromArray(materialBytes);
    if (material.IsNull())
        material = Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid();
    return material;
}

std::vector<float> ColorFromHex(uint32 rgb, float alpha = 1.0f)
{
    return {
        static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(rgb & 0xFFu) / 255.0f,
        alpha};
}

uint32 DefaultBarkTint(EZTree::BarkType type)
{
    switch (type)
    {
    case EZTree::BarkType::Birch:  return 0xB8B2A3u;
    case EZTree::BarkType::Pine:   return 0x5A3A24u;
    case EZTree::BarkType::Willow: return 0x6B5A3Au;
    case EZTree::BarkType::Oak:
    default:                       return 0x6E4A2Fu;
    }
}

uint32 DefaultLeafTint(EZTree::LeafType type)
{
    switch (type)
    {
    case EZTree::LeafType::Ash:   return 0x6F8F3Au;
    case EZTree::LeafType::Aspen: return 0x89A84Bu;
    case EZTree::LeafType::Pine:  return 0x254D2Eu;
    case EZTree::LeafType::Oak:
    default:                      return 0x4C7A2Eu;
    }
}

// Default textures ship inside the eztree package mount. Their GUIDs are the
// pre-extraction editor-mount originals, carried by the package's
// stored-identity .assetmanifest.
GUID ResolvePackageTextureGuid(std::filesystem::path relativePath)
{
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    GUID guid = assets.ResolveAssetGuid(relativePath, EZTree::kPackageAlias);
    if (!guid.IsNull())
        return guid;
    guid = assets.ResolveAssetGuid(relativePath, kAssetSourceAliasEditor);
    if (guid.IsNull())
        assets.ReportAssetNotInBuild(relativePath.generic_string());
    return guid;
}

GUID DefaultLeafTextureGuid(EZTree::LeafType type, const char* suffix = "color")
{
    return ResolvePackageTextureGuid(DefaultLeafTextureRelativePath(type, suffix));
}

GUID DefaultBarkTextureGuid(EZTree::BarkType type, const char* suffix)
{
    return ResolvePackageTextureGuid(DefaultBarkTextureRelativePath(type, suffix));
}

// Asks for a material asset and does not wait for its load. A resident asset whose payload is not
// loaded (a reload between its unload and its load, or a reload that failed) answers Loading, so the
// tree asks again. A null id cannot load.
AssetRequestResult RequestMaterial(const GUID& materialGuid)
{
    if (materialGuid.IsNull())
        return {nullptr, AssetRequestState::CannotLoad};

    AssetRequestResult request = EngineCore::GetInstance().GetAssetManager().GetAssetOrRequestLoad(materialGuid);
    if (request.State == AssetRequestState::Resident && !request.Instance->IsLoaded())
        return {nullptr, AssetRequestState::Loading};
    return request;
}

// Asks for a tree part's authored material and does not wait for its load. Fills `outDoc`
// only when the answer is Resident. An asset that is not a material cannot load.
AssetRequestState RequestMaterialDocument(const GUID& materialGuid, MaterialDocument& outDoc)
{
    const AssetRequestResult request = RequestMaterial(materialGuid);
    if (request.State != AssetRequestState::Resident)
        return request.State;

    const auto* materialAsset = dynamic_cast<const MaterialAsset*>(request.Instance.get());
    if (!materialAsset)
        return AssetRequestState::CannotLoad;

    outDoc = materialAsset->GetDocument();
    return AssetRequestState::Resident;
}

// True while one of the tree's authored materials loads.
bool AnyAuthoredMaterialLoading(const EZTree::TreeOptions& options)
{
    for (const auto* materialBytes : {&options.barkMaterialGuid, &options.leafMaterialGuid, &options.trellisMaterialGuid})
    {
        if (RequestMaterial(GuidFromArray(*materialBytes)).State == AssetRequestState::Loading)
            return true;
    }
    return false;
}

void ApplyRuntimeWindProperties(MaterialDocument& doc,
                                const EZTree::TreeOptions& options,
                                const Components::LocalBounds* bounds,
                                float strengthScale,
                                const Engine::Renderer::ResolvedWind& wind)
{
    doc.vertexModifier = "VertexModifiers/ez_tree_wind.glsl";

    const float windHeight = bounds
        ? std::max(0.25f, bounds->Box.halfExtents.y * 2.0f)
        : 20.0f;
    const float windBaseY = bounds
        ? (bounds->Box.center.y - bounds->Box.halfExtents.y)
        : 0.0f;

    doc.properties["windStrength"] = std::vector<float>{
        wind.VelocityX * strengthScale,
        wind.VelocityY * strengthScale,
        wind.VelocityZ * strengthScale,
        options.wind.enabled ? 1.0f : 0.0f};
    doc.properties["windParams"] = std::vector<float>{
        std::max(wind.GustFrequency, 0.0f),
        std::max(0.001f, wind.GustScale),
        windHeight,
        windBaseY};
}

void SetVectorIfChanged(Engine::Renderer::Material& material,
                        StringId name,
                        const float* values,
                        uint32_t componentCount)
{
    if (!values || componentCount == 0)
        return;

    Mathematics::Vector4 current{};
    if (componentCount <= 4 && material.GetVector(name, current.v, componentCount))
    {
        bool changed = false;
        for (uint32_t component = 0; component < componentCount; ++component)
        {
            if (std::fabs(current[component] - values[component]) > 0.00001f)
            {
                changed = true;
                break;
            }
        }
        if (!changed)
            return;
    }

    material.SetVector(name, values, componentCount);
}

void ApplyRuntimeWindToMaterial(Engine::Renderer::RenderServices& renderServices,
                                const GUID& materialGuid,
                                const EZTree::TreeOptions& options,
                                const Components::LocalBounds* bounds,
                                float strengthScale,
                                const Engine::Renderer::ResolvedWind& wind)
{
    auto* material = renderServices.Materials().Registry().Find(materialGuid);
    if (!material)
        return;

    const float windHeight = bounds
        ? std::max(0.25f, bounds->Box.halfExtents.y * 2.0f)
        : 20.0f;
    const float windBaseY = bounds
        ? (bounds->Box.center.y - bounds->Box.halfExtents.y)
        : 0.0f;

    const Mathematics::Vector4 windStrength(
        wind.VelocityX * strengthScale,
        wind.VelocityY * strengthScale,
        wind.VelocityZ * strengthScale,
        options.wind.enabled ? 1.0f : 0.0f);
    const Mathematics::Vector4 windParams(
        std::max(wind.GustFrequency, 0.0f),
        std::max(0.001f, wind.GustScale),
        windHeight,
        windBaseY);

    SetVectorIfChanged(*material, HashStringId("windStrength"), windStrength.v, 4);
    SetVectorIfChanged(*material, HashStringId("windParams"), windParams.v, 4);
}

void PreloadMaterialDocumentTextures(Engine::Renderer::RenderServices& renderServices,
                                     const MaterialDocument& doc)
{
    for (const auto& [_, texGuidStr] : doc.textures)
    {
        if (texGuidStr.empty())
            continue;
        const GUID texGuid(texGuidStr);
        if (!texGuid.IsNull())
            (void)renderServices.Textures().GetOrUpload(texGuid);
    }
}

MaterialDocument BuildRuntimeBarkMaterialDocument(const EZTree::TreeOptions& options,
                                                  const Components::LocalBounds* bounds,
                                                  const Engine::Renderer::ResolvedWind& wind,
                                                  AssetRequestState& outAuthoredMaterial)
{
    MaterialDocument doc{};
    outAuthoredMaterial = RequestMaterialDocument(GuidFromArray(options.barkMaterialGuid), doc);
    const bool hasAuthoredMaterial = outAuthoredMaterial == AssetRequestState::Resident;

    if (!hasAuthoredMaterial)
        doc = MakeBarkRuntimeMaterialShape();
    else
        doc.materialName = doc.materialName.empty() ? "Tree Generator Bark" : (doc.materialName + " (Tree Generator)");

    // The generated tree combines branch tubes and leaf billboards into one
    // renderable today. Keep it double-sided so leaf quads and any imported
    // EZ-Tree winding differences cannot disappear under backface culling.
    doc.doubleSided = true;

    const bool hasExplicitBarkTint = options.bark.tint != 0xFFFFFFu;
    if (!hasAuthoredMaterial || hasExplicitBarkTint)
        doc.properties["baseColor"] = ColorFromHex(hasExplicitBarkTint ? options.bark.tint : DefaultBarkTint(options.bark.type));
    ApplyRuntimeWindProperties(doc, options, bounds, 1.0f, wind);

    // Per-slot override from the component, in kDefaultTextureSlots order.
    const std::array<GUID, 4> barkOverrides{
        GuidFromArray(options.barkColorTextureGuid),
        GuidFromArray(options.barkNormalTextureGuid),
        GuidFromArray(options.barkRoughnessTextureGuid),
        GuidFromArray(options.barkAoTextureGuid)};

    const std::array<float, 8> barkUv{
        std::max(0.0001f, options.bark.textureScale.x),
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        std::max(0.0001f, options.bark.textureScale.y),
        0.0f,
        0.0f};

    for (size_t i = 0; i < std::size(kDefaultTextureSlots); ++i)
    {
        const DefaultTextureSlot& slot = kDefaultTextureSlots[i];
        GUID texture = barkOverrides[i];
        if (texture.IsNull() && options.bark.textured)
            texture = DefaultBarkTextureGuid(options.bark.type, slot.Suffix);

        if (!texture.IsNull())
            doc.textures[slot.MaterialSlot] = texture.ToString();
        else if (!hasAuthoredMaterial)
            doc.textures[slot.MaterialSlot] = std::string{};
        doc.textureTransforms[slot.MaterialSlot] = barkUv;
    }

    return doc;
}

MaterialDocument BuildRuntimeLeafMaterialDocument(const EZTree::TreeOptions& options,
                                                  const Components::LocalBounds* bounds,
                                                  const Engine::Renderer::ResolvedWind& wind,
                                                  AssetRequestState& outAuthoredMaterial)
{
    MaterialDocument doc{};
    outAuthoredMaterial = RequestMaterialDocument(GuidFromArray(options.leafMaterialGuid), doc);
    const bool hasAuthoredMaterial = outAuthoredMaterial == AssetRequestState::Resident;

    if (!hasAuthoredMaterial)
        doc = MakeLeafRuntimeMaterialShape();
    else
        doc.materialName = doc.materialName.empty() ? "Tree Generator Leaves" : (doc.materialName + " (Tree Generator)");

    doc.doubleSided = true;
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.surfaceShader = "Surfaces/ez_tree_leaves.glsl";
    doc.properties["roughness"] = 0.9f;
    doc.properties["metallic"] = 0.0f;
    ApplyRuntimeWindProperties(doc, options, bounds, 1.35f, wind);

    const bool hasExplicitLeafTint = options.leaves.tint != 0xFFFFFFu;
    if (!hasAuthoredMaterial || hasExplicitLeafTint)
        doc.properties["baseColor"] = ColorFromHex(hasExplicitLeafTint ? options.leaves.tint : DefaultLeafTint(options.leaves.type));
    doc.properties["alphaCutoff"] = Math::Clamp01(options.leaves.alphaTest);

    // Per slot, in kDefaultTextureSlots order: the override the component
    // carries (only albedo has one for leaves), and whether a slot with no
    // texture is cleared or left holding the runtime shape's own value —
    // albedo and ambient occlusion clear, normal and roughness do not.
    const std::array<GUID, 4> leafOverrides{
        GuidFromArray(options.leafColorTextureGuid), GUID::Null(), GUID::Null(), GUID::Null()};
    const std::array<bool, 4> leafClearsWhenAbsent{true, false, false, true};

    const std::array<float, 8> leafUv{
        std::max(0.0001f, options.leaves.textureScale.x),
        0.0f,
        options.leaves.textureOffset.x,
        0.0f,
        0.0f,
        std::max(0.0001f, options.leaves.textureScale.y),
        options.leaves.textureOffset.y,
        0.0f};

    for (size_t i = 0; i < std::size(kDefaultTextureSlots); ++i)
    {
        const DefaultTextureSlot& slot = kDefaultTextureSlots[i];
        GUID texture = leafOverrides[i];
        if (texture.IsNull())
            texture = DefaultLeafTextureGuid(options.leaves.type, slot.Suffix);

        if (!texture.IsNull())
            doc.textures[slot.MaterialSlot] = texture.ToString();
        else if (!hasAuthoredMaterial && leafClearsWhenAbsent[i])
            doc.textures[slot.MaterialSlot] = std::string{};
        doc.textureTransforms[slot.MaterialSlot] = leafUv;
    }

    return doc;
}

MaterialDocument BuildRuntimeTrellisMaterialDocument(const EZTree::TreeOptions& options,
                                                     AssetRequestState& outAuthoredMaterial)
{
    MaterialDocument doc{};
    outAuthoredMaterial = RequestMaterialDocument(GuidFromArray(options.trellisMaterialGuid), doc);
    const bool hasAuthoredMaterial = outAuthoredMaterial == AssetRequestState::Resident;

    if (!hasAuthoredMaterial)
        doc = MakeTrellisRuntimeMaterialShape();
    else
        doc.materialName = doc.materialName.empty() ? "Tree Generator Trellis" : (doc.materialName + " (Tree Generator)");

    doc.doubleSided = true;
    if (!hasAuthoredMaterial)
        doc.properties["baseColor"] = ColorFromHex(options.trellis.color);

    const GUID trellisTexture = GuidFromArray(options.trellisTextureGuid);
    if (!trellisTexture.IsNull())
        doc.textures["albedoMap"] = trellisTexture.ToString();
    else if (!hasAuthoredMaterial)
        doc.textures["albedoMap"] = std::string{};

    return doc;
}

bool HasValidMaterial(Engine::Renderer::RenderServices& renderServices, const GUID& guid)
{
    const auto* material = renderServices.Materials().Registry().Find(guid);
    return material && material->GetGraphicsPipelineId().IsValid();
}

GUID SelectBarkMaterial(Engine::Renderer::RenderServices& renderServices, uint64 worldId, ECS::EntityHandle entity)
{
    const GUID runtimeGuid = RuntimeMaterialGuidFromComponent(worldId, entity);
    if (HasValidMaterial(renderServices, runtimeGuid))
        return runtimeGuid;
    return RuntimeFallbackMaterialGuidFromComponent(worldId, entity);
}

GUID SelectLeafMaterial(Engine::Renderer::RenderServices& renderServices, uint64 worldId, ECS::EntityHandle entity)
{
    const GUID runtimeGuid = RuntimeLeafMaterialGuidFromComponent(worldId, entity);
    if (HasValidMaterial(renderServices, runtimeGuid))
        return runtimeGuid;
    return RuntimeLeafFallbackMaterialGuidFromComponent(worldId, entity);
}

GUID SelectTrellisMaterial(uint64 worldId, ECS::EntityHandle entity)
{
    return RuntimeTrellisMaterialGuidFromComponent(worldId, entity);
}

bool TreeRuntimeMaterialsAvailable(Engine::Renderer::RenderServices& renderServices,
                                   uint64 worldId,
                                   ECS::EntityHandle entity)
{
    // Fallback materials deliberately omit the wind vertex modifier. They keep
    // the tree visible while shader services are starting, but must not make
    // the animated runtime materials look ready or a transient startup miss
    // leaves the tree on the static fallback forever.
    const bool hasBark = HasValidMaterial(renderServices, RuntimeMaterialGuidFromComponent(worldId, entity));
    const bool hasLeaf = HasValidMaterial(renderServices, RuntimeLeafMaterialGuidFromComponent(worldId, entity));
    const bool hasTrellis = HasValidMaterial(renderServices, RuntimeTrellisMaterialGuidFromComponent(worldId, entity));
    return hasBark && hasLeaf && hasTrellis;
}

// Each Resolve*Material registers the part's runtime material and returns the state of its authored
// material. While that loads, the part has the runtime shape, as a part with no authored material.
AssetRequestState ResolveBarkMaterial(Engine::Renderer::RenderServices& renderServices,
                                      uint64 worldId,
                                      ECS::EntityHandle entity,
                                      const EZTree::TreeOptions& options,
                                      const Components::LocalBounds* bounds,
                                      const Engine::Renderer::ResolvedWind& wind)
{
    const GUID runtimeGuid = RuntimeMaterialGuidFromComponent(worldId, entity);
    AssetRequestState authoredMaterial = AssetRequestState::CannotLoad;
    MaterialDocument doc = BuildRuntimeBarkMaterialDocument(options, bounds, wind, authoredMaterial);
    PreloadMaterialDocumentTextures(renderServices, doc);
    const Engine::Renderer::Material* material = renderServices.Materials().RegisterMaterialFromDocument(runtimeGuid, doc);
    if (material && material->GetGraphicsPipelineId().IsValid())
        return authoredMaterial;

    // A missing/stale vertex modifier should never make the tree vanish. Fall
    // back to the same material without wind so the mesh still renders.
    doc.vertexModifier.clear();
    const GUID fallbackGuid = RuntimeFallbackMaterialGuidFromComponent(worldId, entity);
    renderServices.Materials().RegisterMaterialFromDocument(fallbackGuid, doc);
    return authoredMaterial;
}

AssetRequestState ResolveLeafMaterial(Engine::Renderer::RenderServices& renderServices,
                                      uint64 worldId,
                                      ECS::EntityHandle entity,
                                      const EZTree::TreeOptions& options,
                                      const Components::LocalBounds* bounds,
                                      const Engine::Renderer::ResolvedWind& wind)
{
    const GUID runtimeGuid = RuntimeLeafMaterialGuidFromComponent(worldId, entity);
    AssetRequestState authoredMaterial = AssetRequestState::CannotLoad;
    MaterialDocument doc = BuildRuntimeLeafMaterialDocument(options, bounds, wind, authoredMaterial);
    PreloadMaterialDocumentTextures(renderServices, doc);
    const Engine::Renderer::Material* material = renderServices.Materials().RegisterMaterialFromDocument(runtimeGuid, doc);
    if (material && material->GetGraphicsPipelineId().IsValid())
        return authoredMaterial;

    doc.vertexModifier.clear();
    const GUID fallbackGuid = RuntimeLeafFallbackMaterialGuidFromComponent(worldId, entity);
    renderServices.Materials().RegisterMaterialFromDocument(fallbackGuid, doc);
    return authoredMaterial;
}

AssetRequestState ResolveTrellisMaterial(Engine::Renderer::RenderServices& renderServices,
                                         uint64 worldId,
                                         ECS::EntityHandle entity,
                                         const EZTree::TreeOptions& options)
{
    const GUID guid = RuntimeTrellisMaterialGuidFromComponent(worldId, entity);
    AssetRequestState authoredMaterial = AssetRequestState::CannotLoad;
    MaterialDocument doc = BuildRuntimeTrellisMaterialDocument(options, authoredMaterial);
    PreloadMaterialDocumentTextures(renderServices, doc);
    renderServices.Materials().RegisterMaterialFromDocument(guid, doc);
    return authoredMaterial;
}

Engine::Renderer::ResolvedWind BuildBaseWindWorld(const EZTree::TreeOptions& options,
                                                   const Components::WorldTransform& worldTransform)
{
    Engine::Renderer::ResolvedWind wind{};
    wind.GustFrequency = options.wind.frequency;
    wind.GustScale = options.wind.scale;
    if (!options.wind.enabled)
        return wind;

    const Mathematics::Matrix4x4 basis = worldTransform.ToMatrix4x4(Mathematics::Vector3{});
    const Mathematics::Vector4 velocity = basis.Transform(Mathematics::Vector4(options.wind.strength, 0.0f));
    wind.VelocityX = velocity.x;
    wind.VelocityY = velocity.y;
    wind.VelocityZ = velocity.z;
    wind.Weight = 1.0f;
    return wind;
}

Engine::Renderer::ResolvedWind WorldWindToLocal(const Engine::Renderer::ResolvedWind& worldWind,
                                                 const Components::WorldTransform& worldTransform)
{
    const Mathematics::Matrix4x4 basis = worldTransform.ToMatrix4x4(Mathematics::Vector3{});
    const Mathematics::Vector3 axisX =
        Mathematics::Vector3(basis[0].x, basis[0].y, basis[0].z).NormalizeOrZero();
    const Mathematics::Vector3 axisY =
        Mathematics::Vector3(basis[1].x, basis[1].y, basis[1].z).NormalizeOrZero();
    const Mathematics::Vector3 axisZ =
        Mathematics::Vector3(basis[2].x, basis[2].y, basis[2].z).NormalizeOrZero();
    const Mathematics::Vector3 worldVelocity(worldWind.VelocityX, worldWind.VelocityY, worldWind.VelocityZ);

    Engine::Renderer::ResolvedWind localWind = worldWind;
    localWind.VelocityX = Mathematics::Vector3::Dot(worldVelocity, axisX);
    localWind.VelocityY = Mathematics::Vector3::Dot(worldVelocity, axisY);
    localWind.VelocityZ = Mathematics::Vector3::Dot(worldVelocity, axisZ);
    return localWind;
}

float EstimateWindBoundsInflation(const EZTree::TreeOptions& options,
                                  const Engine::Renderer::ResolvedWind& localWind)
{
    if (!options.wind.enabled)
        return 0.0f;

    const float windMagnitude = std::sqrt(
        localWind.VelocityX * localWind.VelocityX +
        localWind.VelocityY * localWind.VelocityY +
        localWind.VelocityZ * localWind.VelocityZ);
    if (windMagnitude <= 0.0001f)
        return 0.0f;

    // Mirrors ez_tree_wind.glsl's worst-case local displacement:
    // trunk sway (~0.32x wind) + branch sway (~0.35x) + leaf flutter (~0.4x),
    // with guard room for the stronger leaf-material wind scale.
    return windMagnitude * 1.65f;
}

void SubmitPart(Engine::Renderer::RenderServices& renderServices,
                ECS::World& world,
                [[maybe_unused]] ECS::EntityHandle entity,
                const Components::WorldTransform& worldTransform,
                const Components::LocalBounds& bounds,
                Rendering::MeshGPUHandle meshHandle,
                const GUID& materialGuid,
                float boundsInflation,
                uint32& instanceIndex,
                std::vector<Engine::Renderer::ShadowCasterChangeSphere>& changedCasters)
{
    if (!meshHandle.IsValid())
        return;

    auto* scene = renderServices.GetGPUScene();
    if (!scene)
        return;

    const auto* material = renderServices.Materials().Registry().Find(materialGuid);
    if (!material || !material->GetGraphicsPipelineId().IsValid())
        return;

    const auto* meshEntry = renderServices.GetMeshGPURegistry().Find(meshHandle);
    if (!meshEntry)
        return;

    const uint32 meshIndex = meshEntry->gpuMeshIndex;
    const uint32 materialIndex = material->GetGpuSceneMaterialIndex();
    if (meshIndex == 0xFFFFFFFFu || materialIndex == 0xFFFFFFFFu)
        return;

    Mathematics::Vector3Int sector;
    const Mathematics::Matrix4x4 localMatrix = GameEngine::Engine::Renderer::SectorLocalMatrix(worldTransform, sector);
    const float* elements = localMatrix.Data();
    Rendering::GPUInstance instance{};
    instance.transform = localMatrix;
    instance.prevTransform = localMatrix;
    GameEngine::Rendering::PackSector(sector.x, sector.y, sector.z, instance.sectorPacked[0], instance.sectorPacked[1]);
    bool mirrored = false;
    Rendering::Vector4 normalColumn0;
    Rendering::MatrixUtils::ComputeNormalMatrixColumns(
        elements,
        normalColumn0,
        instance.normalMatrixCol1,
        instance.normalMatrixCol2,
        &mirrored);
    instance.normalMatrixCol0 = Rendering::Vector3(normalColumn0.x, normalColumn0.y, normalColumn0.z);
    // EZTree draws on the default layer (layer 0), shared by CPU submission and GPU culling.
    constexpr Rendering::RenderLayerMask kRenderLayers = Rendering::RenderLayerMask::Default();
    instance.renderLayerMask = kRenderLayers.Bits;
    instance.meshIndex = meshIndex;
    instance.materialIndex = materialIndex;
    const uint64 worldId = world.GetWorldId();
    const uint32 worldKey16 = Rendering::PackWorldKey16(worldId);
    // Match RenderExtractionSystem's flags: depth class, shadow-dynamic for deforming
    // materials, and mirrored winding parity.
    instance.flags = Rendering::kInstanceFlagCastsShadows | Rendering::kInstanceFlagReceivesShadows
        | Rendering::DepthClassInstanceFlagBits(
            renderServices.Materials().GetMaterialDepthClass(materialIndex))
        | (worldKey16 << 16);
    if (Engine::Renderer::MaterialDeformsVertices(*material))
        instance.flags |= Rendering::kInstanceFlagShadowDynamic;
    if (mirrored && Rendering::MirroredWindingEnabled())
        instance.flags |= Rendering::kInstanceFlagMirrored;
    instance.lodBias = 0.0f;
    // The bounding center is local to the sector in sectorPacked; each reader composes it.
    instance.boundingCenter = localMatrix.TransformPoint(bounds.Box.center);
    const float sx = std::sqrt(elements[0] * elements[0] + elements[1] * elements[1] + elements[2] * elements[2]);
    const float sy = std::sqrt(elements[4] * elements[4] + elements[5] * elements[5] + elements[6] * elements[6]);
    const float sz = std::sqrt(elements[8] * elements[8] + elements[9] * elements[9] + elements[10] * elements[10]);
    instance.boundingRadius = (bounds.Box.Radius() + boundsInflation) * std::max({sx, sy, sz});

    // The shadow caches see no other signal for this producer's rows than the changes it posts.
    const std::span<const float> deformationMargins =
        renderServices.Materials().MaterialDeformationMarginSpanAsLastCulled();
    if (instanceIndex == Rendering::GPUScene::kInvalidInstanceIndex)
    {
        instanceIndex = scene->AddInstance(instance);
        if (instanceIndex != Rendering::GPUScene::kInvalidInstanceIndex)
            Engine::Renderer::AppendCasterRowChange(nullptr, instance, deformationMargins, changedCasters);
    }
    else
    {
        assert(instanceIndex < scene->GetInstances().size() &&
               "EZTree runtime row index exceeds GPUScene instance count");
        const Rendering::GPUInstance previous = scene->GetInstances()[instanceIndex];
        Engine::Renderer::AppendCasterRowChange(&previous, instance, deformationMargins, changedCasters);
        scene->UpdateInstance(instanceIndex, instance);
    }
    // The GPU scene holds its row limit: the tree has no row and is not drawn.
    if (instanceIndex == Rendering::GPUScene::kInvalidInstanceIndex)
        return;

    const auto& views = renderServices.Views().GetViews();
    if (views.empty())
        return;

    std::vector<Engine::Renderer::WorldSubmissionRecord> submissions;
    submissions.reserve(views.size());
    for (const auto& view : views)
    {
        if (view.worldId != 0 && view.worldId != world.GetWorldId())
            continue;
        if (!kRenderLayers.Intersects(view.ActiveRenderLayerMask()))
            continue;

        Engine::Renderer::WorldSubmissionRecord sub{};
        sub.viewId = view.id;
        sub.meshHandle = meshHandle;
        sub.material = material;
        sub.instanceIndex = instanceIndex;
        sub.renderLayerMask = kRenderLayers;
        sub.flags = instance.flags;
        submissions.push_back(sub);
    }
    if (!submissions.empty())
        renderServices.SubmitWorldSubmissions(submissions);
}

} // namespace

EZTreeExtractionSystem::EZTreeExtractionSystem(Engine::Renderer::RenderServices* renderServices)
    : m_RenderServices(renderServices)
    , m_CasterChangeStage(renderServices ? renderServices->CreateShadowCasterChangeStage() : nullptr)
{
}

void EZTreeExtractionSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    Rendering::IDevice* const device = m_RenderServices ? m_RenderServices->GetDevice() : nullptr;
    if (!device)
        return;

    auto* service = EZTreeService::TryGet();
    if (!service)
        return;

    // This system runs on a job worker: its wave holds several systems, and at
    // least one of them (MorphTarget) registers meshes too. The regen path below
    // registers four submeshes per tree and SubmitPart dereferences a Find()
    // pointer, so the exclusion has to span the whole pass, not each call.
    Rendering::MeshGPURegistry::TableScope registryScope(
        m_RenderServices->GetMeshGPURegistry());

    // An in-place device rebuild frees every submesh of this system, and the options hash below does not see it.
    // A new rebuild generation makes every tree regenerate and register its submeshes again in this update.
    bool regenerateEveryTree = false;
    const uint64 rebuildGeneration = device->GetDeviceRebuildGeneration();
    if (rebuildGeneration != m_LastDeviceRebuildGeneration)
    {
        m_LastDeviceRebuildGeneration = rebuildGeneration;
        regenerateEveryTree = (rebuildGeneration != 0u);
    }

    const uint64 worldId = world.GetWorldId();
    m_ChangedCasters.clear();
    service->DrainPendingCasterChanges(worldId, m_ChangedCasters);
    m_MadeBounds.clear();
    m_StaleMeshComponents.clear();
    // Every tree is visited whatever its enable state: one that is switched off,
    // or whose entity is, releases the GPU instances this system gave it.
    world.Query<ECS::Write<Components::EZTree>,
                ECS::Optional<ECS::Disabled>,
                ECS::Optional<ECS::DisabledInHierarchy>,
                ECS::Optional<ECS::ComponentDisabled<Components::EZTree>>>()
        .IncludeDisabled()
        .Each([this, &world, worldId, service, regenerateEveryTree](
                  ECS::EntityHandle entity,
                  Components::EZTree& tree,
                  const ECS::Disabled* disabled,
                  const ECS::DisabledInHierarchy* inactive,
                  const ECS::ComponentDisabled<Components::EZTree>* treeOff)
        {
            if (world.GetComponent<Components::MeshRenderer>(entity) || world.GetComponent<Components::MeshGPUData>(entity))
                m_StaleMeshComponents.push_back(entity);

            std::optional<TreeRuntimeState> runtime = service->FindTreeRuntime(worldId, entity);
            if (disabled || inactive || treeOff)
            {
                if (runtime.has_value())
                {
                    (void)service->ReleasePartInstances(*m_RenderServices, *runtime, m_ChangedCasters);
                    service->StoreTreeRuntime(worldId, entity, *runtime);
                    SyncTreeComponentRuntimeFields(tree, *runtime);
                }
                else
                {
                    ResetTreeComponentRuntimeFields(tree);
                }
                return;
            }

            Components::LocalBounds madeBounds{};
            const uint64 hash = EZTree::HashOptions(tree.Options) ^ static_cast<uint64>(tree.RandomizeCounter);
            const bool needsRegeneration = regenerateEveryTree
                || !runtime.has_value()
                || runtime->OptionsHash != hash
                || runtime->CombinedMeshHandleId == 0u
                || runtime->BranchMeshHandleId == 0u
                || tree.RuntimeOptionsHash != hash
                || tree.RuntimeMeshHandleId == 0u;
            bool runtimeDirty = false;

            if (needsRegeneration)
            {
                if (runtime.has_value())
                    (void)service->ReleaseTreeResources(*m_RenderServices, *runtime, m_ChangedCasters);

                const GUID key = RuntimeGuidFromComponent(worldId, entity, hash);
                EZTree::GeneratedTree generated;
                const Rendering::MeshGPUHandle combinedHandle = service->RegenerateMesh(key, tree.Options, &generated);
                if (!combinedHandle.IsValid())
                {
                    service->EraseTreeRuntime(worldId, entity);
                    ResetTreeComponentRuntimeFields(tree);
                    return;
                }

                Rendering::MeshGPUHandle branchHandle{};
                Rendering::MeshGPUHandle leafHandle{};
                Rendering::MeshGPUHandle trellisHandle{};
                auto& meshRegistry = m_RenderServices->GetMeshGPURegistry();
                if (!generated.branches.Vertices.empty() && !generated.branches.Indices.empty())
                    branchHandle = meshRegistry.RegisterSubmesh(Rendering::MeshGPUKey{key, 1u}, generated.branches);
                if (!generated.leaves.Vertices.empty() && !generated.leaves.Indices.empty())
                    leafHandle = meshRegistry.RegisterSubmesh(Rendering::MeshGPUKey{key, 2u}, generated.leaves);
                if (!generated.trellis.Vertices.empty() && !generated.trellis.Indices.empty())
                    trellisHandle = meshRegistry.RegisterSubmesh(Rendering::MeshGPUKey{key, 3u}, generated.trellis);

                TreeRuntimeState freshRuntime{};
                freshRuntime.OptionsHash = hash;
                freshRuntime.MaterialHash = 0u;
                freshRuntime.CombinedMeshHandleId = static_cast<uint64>(combinedHandle);
                freshRuntime.BranchMeshHandleId = static_cast<uint64>(branchHandle);
                freshRuntime.LeafMeshHandleId = static_cast<uint64>(leafHandle);
                freshRuntime.TrellisMeshHandleId = static_cast<uint64>(trellisHandle);
                freshRuntime.MeshGuid = key;
                runtime = freshRuntime;
                runtimeDirty = true;

                tree.RuntimeVertexCount = static_cast<uint32>(generated.combined.Vertices.size());
                tree.RuntimeTriangleCount = static_cast<uint32>(generated.combined.Indices.size() / 3u);
                tree.RuntimeBranchCount = generated.stats.generatedBranchCount;
                SyncTreeComponentRuntimeFields(tree, *runtime);
                service->StoreTreeRuntime(worldId, entity, *runtime);

                madeBounds.Box = generated.bounds;
                m_MadeBounds.emplace_back(entity, madeBounds);
            }

            const auto* worldTransform = world.GetComponent<Components::WorldTransform>(entity);
            // The made bounds reach the entity at the world's next command flush: this frame draws with them.
            const auto* bounds = needsRegeneration ? &madeBounds : world.GetComponent<Components::LocalBounds>(entity);
            if (!worldTransform || !bounds)
                return;

            Engine::Renderer::ResolvedWind worldWind = BuildBaseWindWorld(tree.Options, *worldTransform);
            if (tree.Options.wind.enabled)
            {
                worldWind = Engine::Renderer::WindVolumeResolver::ResolveAt(world, worldTransform->GetPosition(),
                                                                              worldWind);
            }
            const Engine::Renderer::ResolvedWind localWind = WorldWindToLocal(worldWind, *worldTransform);
            const uint64 materialHash = hash;
            // A tree resolved while an authored material loaded resolves again once none loads.
            const bool authoredMaterialsSettled =
                runtime->MaterialsAwaitLoad && !AnyAuthoredMaterialLoading(tree.Options);
            if (runtime->MaterialHash != materialHash || tree.RuntimeMaterialHash != materialHash
                || authoredMaterialsSettled || !TreeRuntimeMaterialsAvailable(*m_RenderServices, worldId, entity))
            {
                const AssetRequestState bark =
                    ResolveBarkMaterial(*m_RenderServices, worldId, entity, tree.Options, bounds, localWind);
                const AssetRequestState leaf =
                    ResolveLeafMaterial(*m_RenderServices, worldId, entity, tree.Options, bounds, localWind);
                const AssetRequestState trellis =
                    ResolveTrellisMaterial(*m_RenderServices, worldId, entity, tree.Options);
                runtime->MaterialHash = materialHash;
                runtime->MaterialsAwaitLoad = bark == AssetRequestState::Loading
                    || leaf == AssetRequestState::Loading
                    || trellis == AssetRequestState::Loading;
                runtimeDirty = true;
            }

            ApplyRuntimeWindToMaterial(*m_RenderServices,
                                       RuntimeMaterialGuidFromComponent(worldId, entity),
                                       tree.Options,
                                       bounds,
                                       1.0f,
                                       localWind);
            ApplyRuntimeWindToMaterial(*m_RenderServices,
                                       RuntimeLeafMaterialGuidFromComponent(worldId, entity),
                                       tree.Options,
                                       bounds,
                                       1.35f,
                                       localWind);

            const GUID barkMaterial = SelectBarkMaterial(*m_RenderServices, worldId, entity);
            const GUID leafMaterial = SelectLeafMaterial(*m_RenderServices, worldId, entity);
            const GUID trellisMaterial = SelectTrellisMaterial(worldId, entity);
            const float windBoundsInflation = EstimateWindBoundsInflation(tree.Options, localWind);

            const uint32 priorBranchSlot = runtime->BranchInstanceIndex;
            const uint32 priorLeafSlot = runtime->LeafInstanceIndex;
            const uint32 priorTrellisSlot = runtime->TrellisInstanceIndex;

            SubmitPart(*m_RenderServices,
                       world,
                       entity,
                       *worldTransform,
                       *bounds,
                       Rendering::MeshGPUHandle(runtime->BranchMeshHandleId),
                       barkMaterial,
                       windBoundsInflation,
                       runtime->BranchInstanceIndex,
                       m_ChangedCasters);
            SubmitPart(*m_RenderServices,
                       world,
                       entity,
                       *worldTransform,
                       *bounds,
                       Rendering::MeshGPUHandle(runtime->LeafMeshHandleId),
                       leafMaterial,
                       windBoundsInflation,
                       runtime->LeafInstanceIndex,
                       m_ChangedCasters);
            SubmitPart(*m_RenderServices,
                       world,
                       entity,
                       *worldTransform,
                       *bounds,
                       Rendering::MeshGPUHandle(runtime->TrellisMeshHandleId),
                       trellisMaterial,
                       windBoundsInflation,
                       runtime->TrellisInstanceIndex,
                       m_ChangedCasters);

            if (runtimeDirty || runtime->BranchInstanceIndex != priorBranchSlot
                || runtime->LeafInstanceIndex != priorLeafSlot
                || runtime->TrellisInstanceIndex != priorTrellisSlot)
            {
                service->StoreTreeRuntime(worldId, entity, *runtime);
                SyncTreeComponentRuntimeFields(tree, *runtime);
            }
        });

    // The tree draws through this system, not through the mesh path. Deferred, because other systems
    // iterate this world in the same wave; the world applies them at its next ProcessCommands.
    for (const ECS::EntityHandle entity : m_StaleMeshComponents)
    {
        if (world.GetComponent<Components::MeshRenderer>(entity))
            world.RemoveComponent<Components::MeshRenderer>(entity);
        if (world.GetComponent<Components::MeshGPUData>(entity))
            world.RemoveComponent<Components::MeshGPUData>(entity);
    }
    for (const auto& [entity, madeBounds] : m_MadeBounds)
        world.AddComponent(entity, madeBounds);

    // The render extraction posts in the same wave: this pass posts to its own stage.
    if (m_CasterChangeStage)
        m_CasterChangeStage->Post(worldId, m_ChangedCasters);
}

} // namespace GameEngine::EZTreeECS
