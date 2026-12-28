#include "Editor/Entities/EntityMaterialTextureAssign.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/EditorPaths.h"
#include "Editor/Materials/MaterialFile.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "Engine/Rendering/RenderServices.h"
#include "UndoRedo/CreateAssetFileCommand.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

void BackfillMaterialTexturePaths(MaterialDocument& doc)
{
    if (!EngineCore::GetInstance().IsInitialized())
        return;
    auto& am = EngineCore::GetInstance().GetAssetManager();
    auto& registry = am.GetRegistry();
    const std::filesystem::path assetRoot = am.GetAssetRoot();

    for (const auto& [slot, guidStr] : doc.textures)
    {
        if (guidStr.empty())
            continue;
        auto pIt = doc.texturePaths.find(slot);
        if (pIt != doc.texturePaths.end() && !pIt->second.empty())
            continue; // already carries a path companion

        // Only real, resolvable GUID refs get a path companion. "__embedded:N"
        // sentinels and legacy path strings parse to Null and are left alone.
        const GUID g(guidStr);
        if (g.IsNull())
            continue;
        AssetMetadata meta{};
        if (!registry.TryGetAssetMetadata(g, meta) || meta.Path.empty())
            continue;

        // A texture outside the project root (editor/engine asset) gets no path: it
        // keeps its stable stored GUID rather than a wrong-root path.
        std::string relStr;
        if (!AssetRegistry::TryComputeCanonicalRelativePath(assetRoot, meta.Path, relStr))
            continue;
        doc.texturePaths[slot] = relStr;
    }
}

std::string SerializeMaterialDocumentForSave(const MaterialDocument& doc)
{
    // Upgrade guid-only texture slots to self-healing [path,guid] before writing,
    // so a plain save makes the material survive the asset-identity flip.
    MaterialDocument enriched = doc;
    BackfillMaterialTexturePaths(enriched);
    return SerializeMaterialDocument(enriched).dump(2);
}

namespace
{

// Create a new .material file in <project>/Assets/Materials/, register it with
// the asset system, register a runtime Material with RenderServices, and point
// the entity's MeshRenderer at the new GUID. Returns the new GUID on success,
// or GUID::Null() on failure.
// surfaceShaderOverride: optional path to surface shader (e.g., "Surfaces/standard_pbr_extended.glsl")
GUID CreateAndAssignFreshMaterial(ECS::World& world, ECS::EntityHandle entity,
                                    const char* surfaceShaderOverride = nullptr)
{
    auto projectPaths = GetCurrentEditorProjectPaths();
    if (projectPaths.workspaceRoot.empty())
        return GUID::Null();

    const std::filesystem::path dir = projectPaths.workspaceRoot / "Assets" / "Materials";
    auto& assetMgr = EngineCore::GetInstance().GetAssetManager();
    auto result = CreateDefaultMaterialFile(dir, "NewMaterial", nullptr, &assetMgr);
    if (result.path.empty())
    {
        ReportFailedCreate("Material", dir);
        return GUID::Null();
    }

    // Resolve through AssetManager, which registers the just-created file when
    // nothing has yet: a raw registry lookup finds nothing for an unregistered path.
    const GUID newGuid = assetMgr.ResolveAssetGuid(result.path);
    if (newGuid.IsNull())
        return GUID::Null();

    if (auto* rs = EngineCore::GetInstance().GetRenderServices())
    {
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR(result.path.stem().string());
        if (surfaceShaderOverride)
        {
            doc.surfaceShader = surfaceShaderOverride;
        }
        rs->RegisterAndPrewarmMaterial(newGuid, doc);
    }

    auto* mr = world.GetComponentForWrite<Components::MeshRenderer>(entity);
    if (!mr)
        return GUID::Null();
    mr->materialAssetGuid.Set(newGuid);

    return newGuid;
}

} // namespace

void SetEntityMaterialPointer(ECS::World& world,
                              ECS::EntityHandle entity,
                              const GUID& matGuid)
{
    if (!entity.IsValid() || !world.IsValid(entity))
        return;
    auto* mr = world.GetComponentForWrite<Components::MeshRenderer>(entity);
    if (!mr)
        return;

    if (matGuid.IsNull())
        mr->materialAssetGuid.Clear();
    else
        mr->materialAssetGuid.Set(matGuid);
}

namespace
{
// Writes `value` into the slot in the material's file; an empty value clears the slot. Other changes of the file stay.
bool WriteMaterialTextureSlot(const MaterialAsset& material, const std::string& slotKey, const std::string& value)
{
    MaterialDocument edited = material.GetDocument();
    edited.textures[slotKey] = value;
    edited.texturePaths.erase(slotKey); // drop stale companion; back-fill re-derives
    return MaterialRows::WriteMaterialEdit(material, edited);
}

// Runs `writeFile`, which changes the slot in the file of the material that the entity had, then reloads the asset and
// pushes the slot to the GPU. A no-op when the entity had no material.
bool ChangeMaterialFile(const TextureOnMeshAssignState& state,
                        const std::function<bool(const MaterialAsset&)>& writeFile)
{
    const GUID& matGuid = state.prevMaterialGuid;
    if (matGuid.IsNull())
        return true; // nothing to rewrite

    auto& engine = EngineCore::GetInstance();
    auto& am = engine.GetAssetManager();

    SharedPtr<Asset> asset = am.GetAsset(matGuid);
    if (!asset)
        asset = am.LoadAssetAsync(matGuid, AssetLoadPriority::High).get();
    auto* matAsset = dynamic_cast<MaterialAsset*>(asset.get());
    if (!matAsset)
        return false;

    if (!writeFile(*matAsset))
        return false;

    MaterialRows::ReloadMaterial(*matAsset);

    if (auto* rs = engine.GetRenderServices())
    {
        // The slot keeps its texture on the GPU when the document leaves the slot out.
        MaterialDocument shown = matAsset->GetDocument();
        shown.textures.try_emplace(state.slotKey);
        rs->Materials().Compiler().Clear(matGuid);
        rs->Textures().UpdateMaterialTextures(matGuid, shown);
    }
    return true;
}
} // namespace

bool RestoreMaterialTextureSlot(const TextureOnMeshAssignState& state)
{
    return ChangeMaterialFile(state, [&state](const MaterialAsset& material)
    {
        return state.fileChange.Undo(material.GetPath())
               || WriteMaterialTextureSlot(material, state.slotKey, state.prevSlotValue);
    });
}

bool ReplayMaterialTextureSlot(TextureOnMeshAssignState& state)
{
    return ChangeMaterialFile(state, [&state](const MaterialAsset& material)
    {
        return state.fileChange.Record(material.GetPath(), [&state, &material]
        {
            const std::string value = state.textureGuid.IsNull() ? std::string() : state.textureGuid.ToString();
            return WriteMaterialTextureSlot(material, state.slotKey, value);
        });
    });
}

bool AssignTextureToEntityMaterialSlot(ECS::World& world,
                                       ECS::EntityHandle entity,
                                       const GUID& textureGuid,
                                       std::string_view slotKey,
                                       TextureOnMeshAssignState* outState)
{
    return AssignTextureToEntityMaterialSlot(world, entity, textureGuid, slotKey, outState, nullptr);
}

bool AssignTextureToEntityMaterialSlot(ECS::World& world,
                                       ECS::EntityHandle entity,
                                       const GUID& textureGuid,
                                       std::string_view slotKey,
                                       TextureOnMeshAssignState* outState,
                                       const char* surfaceShaderOverride)
{
    if (!entity.IsValid() || !world.IsValid(entity))
        return false;

    auto* mr = world.GetComponent<Components::MeshRenderer>(entity);
    if (!mr)
        return false;

    // Capture MeshRenderer fields as they were before we touch anything.
    const GUID prevMatGuid = mr->materialAssetGuid.ToGuid();

    auto& engine = EngineCore::GetInstance();
    auto& am = engine.GetAssetManager();

    GUID matGuid = prevMatGuid;
    SharedPtr<Asset> asset;
    MaterialAsset* matAsset = nullptr;
    if (!matGuid.IsNull())
    {
        asset = am.GetAsset(matGuid);
        if (!asset)
            asset = am.LoadAssetAsync(matGuid, AssetLoadPriority::High).get();
        matAsset = dynamic_cast<MaterialAsset*>(asset.get());
    }

    // Material isn't file-backed (primitives use a synthetic default material).
    // Create a fresh .material file and point the MeshRenderer at it so the
    // texture assignment has a real document to edit.
    bool createdNewMaterial = false;
    if (!matAsset)
    {
        const GUID newGuid = CreateAndAssignFreshMaterial(world, entity, surfaceShaderOverride);
        if (newGuid.IsNull())
            return false;
        matGuid = newGuid;
        asset = am.GetAsset(matGuid);
        if (!asset)
            asset = am.LoadAssetAsync(matGuid, AssetLoadPriority::High).get();
        matAsset = dynamic_cast<MaterialAsset*>(asset.get());
        if (!matAsset)
            return false;
        createdNewMaterial = true;
    }

    MaterialDocument doc = matAsset->GetDocument();
    const std::string slot(slotKey);
    // A material made for a dropped albedo texture shows the texture as authored: the new-material
    // base colour (0.8) would multiply into it and dim every color it holds.
    if (createdNewMaterial && slot == "albedoMap")
        doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};

    // Capture previous slot value for undo (only meaningful when we didn't
    // create a fresh material, since a fresh doc's slots are defaults).
    std::string prevSlotValue;
    if (!createdNewMaterial)
    {
        auto it = doc.textures.find(slot);
        if (it != doc.textures.end())
            prevSlotValue = it->second;
    }

    if (textureGuid.IsNull())
        doc.textures[slot] = "";
    else
        doc.textures[slot] = textureGuid.ToString();
    // Drop any stale path companion from a prior assignment to this slot — the
    // save-time back-fill re-derives a fresh [path] for the new GUID. Without
    // this, a re-assigned slot keeps {guid:new, path:old} and would self-heal to
    // the OLD texture if the new GUID ever became unresolvable.
    doc.texturePaths.erase(slot);

    SourceFileChange fileChange;
    if (!fileChange.Record(matAsset->GetPath(), [&] { return MaterialRows::WriteMaterialEdit(*matAsset, doc); }))
        return false;

    MaterialRows::ReloadMaterial(*matAsset);

    if (auto* rs = engine.GetRenderServices())
    {
        rs->Materials().Compiler().Clear(matGuid);
        rs->Textures().UpdateMaterialTextures(matGuid, doc);
    }

    if (outState)
    {
        outState->entity = entity;
        outState->slotKey = slot;
        outState->textureGuid = textureGuid;

        outState->prevMaterialGuid = prevMatGuid;
        outState->prevSlotValue = std::move(prevSlotValue);
        outState->createdMaterial.reset();
        if (createdNewMaterial)
            outState->createdMaterial =
                std::make_unique<CreateAssetFileCommand>("Create Material", matAsset->GetPath(), &am);
        outState->newMaterialGuid = matGuid;
        // The undo of a drop that made the material deletes the whole file.
        outState->fileChange = createdNewMaterial ? SourceFileChange() : std::move(fileChange);
    }

    return true;
}

} // namespace GameEngine::Editor
