#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/Polyhaven/PolyhavenService.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/PolyhavenPlaceholder.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/LensFlareSource.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Video/VideoTextureComponent.h"
#include "Core/CpuProfiler.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "EditorContext.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "Types/FlatSet.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TreeView.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace GameEngine::Editor
{
namespace
{
using Components::MeshRenderer;

inline GUID ModelGuidFromMeshRenderer(const MeshRenderer& mr)
{
    return mr.modelAssetGuid.ToGuid();
}

inline GUID MaterialGuidFromMeshRenderer(const MeshRenderer& mr)
{
    return mr.materialAssetGuid.ToGuid();
}

inline bool MeshRendererReferencesModelAsset(const MeshRenderer& mr)
{
    return !mr.modelAssetGuid.IsNull();
}

// A "sprite" is a plane primitive whose material is a user/file-backed
// MaterialAsset (not the engine's synthesized default primitive material).
// Detection lets us show a distinct icon for textured quads created by the
// texture-drop flow without introducing a new component.
inline bool IsSpriteMeshRenderer(const MeshRenderer& mr)
{
    using PG = Engine::Renderer::PrimitiveGenerator;
    const GUID meshGuid = ModelGuidFromMeshRenderer(mr);
    if (meshGuid != PG::PlaneGuid() && meshGuid != PG::PlaneSpriteUvGuid())
        return false;
    const GUID matGuid = MaterialGuidFromMeshRenderer(mr);
    if (matGuid.IsNull() || matGuid == PG::DefaultMaterialGuid())
        return false;
    return true;
}

// The model the entity draws itself, or a null GUID when it draws none or a primitive.
GUID ModelGuidDrawnBy(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* renderer = world.GetComponent<MeshRenderer>(entity);
    if (!renderer || !MeshRendererReferencesModelAsset(*renderer))
        return {};
    const GUID guid = ModelGuidFromMeshRenderer(*renderer);
    if (guid.IsNull() || Engine::Renderer::PrimitiveGenerator::IsPrimitive(guid))
        return {};
    return guid;
}

// Resolves the active model-thumb coloring mode from the owning UIManager root.
// Returns true if model thumbnails should be shown in natural color (saturation=1 / tint=white),
// i.e. when either the main "Colored Hierarchy Icons" flag or the "3D Model Thumbnails Always
// Colored" flag is on.
static bool ShouldColorModelThumb(UIElement& titleEl)
{
    UIManager* mgr = titleEl.GetOwnerManager();
    if (!mgr)
        return false;
    UIElement* root = mgr->GetRootElement();
    if (!root)
        return false;
    return root->HasClass("hierarchy-model-thumbs-colored") ||
           root->HasClass("hierarchy-icons-colored");
}

static void ApplyModelThumbSaturationOverride(UIElement& titleEl)
{
    if (ShouldColorModelThumb(titleEl))
        titleEl.Style().Set(Style::BackgroundImageSaturation, 1.0f);
}

// The start and end entities of every measure in one world. A measure gets its endpoints when it is
// added, so the set is current until the world's structure moves; it is read again only then.
class MeasureEndpointSet
{
  public:
    bool Contains(ECS::World& world, ECS::EntityHandle entity)
    {
        const std::size_t version = world.GetStructuralChangeVersion();
        if (!m_Read || world.GetWorldId() != m_WorldId || version != m_Version)
            Read(world, version);
        return m_Endpoints.Contains(entity);
    }

  private:
    void Read(ECS::World& world, std::size_t version)
    {
        GE_CPU_PROFILE_SCOPE("HierarchyEntityIcon.ReadMeasureEndpoints");
        m_Endpoints.Clear();
        world.Query<ECS::Read<Components::MeasureComponent>>()
            .IncludeDisabled()
            .Each([this](ECS::EntityHandle, const Components::MeasureComponent& measure)
                  {
                m_Endpoints.Insert(measure.StartEntity);
                m_Endpoints.Insert(measure.EndEntity); });
        m_WorldId = world.GetWorldId();
        m_Version = version;
        m_Read = true;
    }

    FlatSet<ECS::EntityHandle> m_Endpoints;
    std::uint64_t m_WorldId = 0;
    std::size_t m_Version = 0;
    bool m_Read = false;
};

bool IsMeasureEndpointEntity(ECS::World& world, ECS::EntityHandle handle)
{
    // One set serves every caller: rows and icons bind on the main thread, and the set reads again
    // for another world or structural version.
    static MeasureEndpointSet s_Endpoints;
    return s_Endpoints.Contains(world, handle);
}

} // namespace

bool EntityIconIsCssOnly(const UIElement& element)
{
    static constexpr const char* kCssOnly[] = {
        "hierarchy-entity-camera",
        "hierarchy-entity-sky",
        "hierarchy-entity-reflection-probe",
        "hierarchy-entity-light-ambient",
        "hierarchy-entity-light-directional",
        "hierarchy-entity-light-spot",
        "hierarchy-entity-light-point",
        "hierarchy-entity-light-area",
        "hierarchy-entity-light-volume",
        "hierarchy-entity-shape-cube",
        "hierarchy-entity-shape-sphere",
        "hierarchy-entity-shape-capsule",
        "hierarchy-entity-shape-plane",
        "hierarchy-entity-terrain",
        "hierarchy-entity-planet",
        "hierarchy-entity-tree-generator",
        "hierarchy-entity-ocean",
        "hierarchy-entity-spline",
        "hierarchy-entity-measure",
        "hierarchy-entity-measure-point",
        "hierarchy-entity-physics",
        "hierarchy-entity-physics-settings",
        "hierarchy-entity-particles",
        "hierarchy-entity-video-texture",
        "hierarchy-entity-lens-flare",
        "hierarchy-entity-post-process-volume",
        "hierarchy-entity-wind-volume",
        "hierarchy-entity-terrain-surface-rules",
        "hierarchy-entity-empty",
    };
    for (const char* c : kCssOnly)
    {
        if (element.HasClass(c))
            return true;
    }
    // A registered row class is a CSS glyph too.
    const auto registered = Editor::EditorComponentTraitsRegistry::Get().Snapshot();
    for (const auto& [typeId, traits] : *registered)
    {
        (void)typeId;
        if (!traits.HierarchyRowClass.empty() && element.HasClass(traits.HierarchyRowClass))
            return true;
    }
    return false;
}

void ApplyHierarchyRowDecorations(ECS::World& world, ECS::EntityHandle handle, HierarchyRowParts& parts)
{
    const auto registered = Editor::EditorComponentTraitsRegistry::Get().Snapshot();
    for (const auto& [typeId, traits] : *registered)
    {
        (void)typeId;
        if (traits.DecorateHierarchyRow)
            traits.DecorateHierarchyRow(world, handle, parts);
    }
}

void ApplyHeldHierarchyRowDecorations(ECS::World& world, ECS::EntityHandle entity, const TreeView& tree,
                                      std::uint64_t treeId)
{
    UIElement* row = tree.FindBoundRow(treeId);
    if (!row || !world.IsValid(entity))
        return;
    HierarchyRowParts parts{*row, tree.FindBoundRowTitle(treeId)};
    ApplyHierarchyRowDecorations(world, entity, parts);
}

SpriteAlbedoTexture TryResolveSpriteAlbedoTexture(ECS::World* world, ECS::EntityHandle handle, AssetManager* assets)
{
    if (!world || !assets || !handle.IsValid() || !world->IsValid(handle))
        return {};

    const auto* mr = world->GetComponent<MeshRenderer>(handle);
    if (!mr || !IsSpriteMeshRenderer(*mr))
        return {};

    const GUID matGuid = MaterialGuidFromMeshRenderer(*mr);
    if (matGuid.IsNull())
        return {};

    SharedPtr<Asset> asset = assets->GetAsset(matGuid);
    if (!asset)
    {
        const AssetLoadHandle load = assets->LoadAsset(matGuid, AssetLoadResultCallback{}, AssetLoadPriority::High);
        return {{}, load.Future.value_or(std::shared_future<SharedPtr<Asset>>{})};
    }
    auto* matAsset = dynamic_cast<MaterialAsset*>(asset.get());
    if (!matAsset)
        return {};

    const MaterialDocument& doc = matAsset->GetDocument();
    auto it = doc.textures.find("albedoMap");
    if (it == doc.textures.end() || it->second.empty())
        return {};

    const GUID texGuid(it->second);
    if (texGuid.IsNull())
        return {};

    AssetMetadata meta;
    if (!assets->GetRegistry().TryGetAssetMetadata(texGuid, meta))
        return {};

    return {assets->ResolveAssetPath(meta.Path), {}};
}

std::filesystem::path TryResolveInspectorIconAssetPath(ECS::World* world,
                                                       ECS::EntityHandle handle,
                                                       AssetManager* assets)
{
    if (!world || !assets || !handle.IsValid() || !world->IsValid(handle))
        return {};

    if (const auto* mr = world->GetComponent<MeshRenderer>(handle))
    {
        if (IsSpriteMeshRenderer(*mr))
        {
            const GUID matGuid = MaterialGuidFromMeshRenderer(*mr);
            if (!matGuid.IsNull())
            {
                SharedPtr<Asset> asset = assets->GetAsset(matGuid);
                if (!asset)
                {
                    assets->LoadAsset(matGuid, AssetLoadResultCallback{},
                                      AssetLoadPriority::High);
                    return {};
                }
                if (auto* matAsset = dynamic_cast<MaterialAsset*>(asset.get()))
                {
                    const MaterialDocument& doc = matAsset->GetDocument();
                    auto it = doc.textures.find("albedoMap");
                    if (it != doc.textures.end() && !it->second.empty())
                    {
                        const GUID texGuid(it->second);
                        AssetMetadata meta;
                        if (!texGuid.IsNull() && assets->GetRegistry().TryGetAssetMetadata(texGuid, meta))
                            return meta.Path;
                    }
                }
            }
        }
    }

    const GUID modelGuid = FindModelGuidForEntityOrChildren(world, handle);
    if (!modelGuid.IsNull())
    {
        AssetMetadata meta;
        if (assets->GetRegistry().TryGetAssetMetadata(modelGuid, meta))
            return meta.Path;
    }

    return {};
}

GUID FindModelGuidForEntityOrChildren(ECS::World* world, ECS::EntityHandle handle,
                                      std::optional<EntityChildrenOf> childrenOf)
{
    if (!world || !handle.IsValid() || !world->IsValid(handle))
        return {};

    if (const GUID own = ModelGuidDrawnBy(*world, handle); !own.IsNull())
        return own;

    GE_CPU_PROFILE_SCOPE("HierarchyEntityIcon.FindModelBelow");
    // Imported models often put the MeshRenderer several levels deep (under an
    // Armature, or on a submesh under a pivot), so the walk covers the whole subtree.
    if (!childrenOf)
    {
        std::vector<ECS::EntityHandle> descendants;
        Components::DescendantsOf(*world, handle, descendants);
        for (const ECS::EntityHandle descendant : descendants)
        {
            if (const GUID guid = ModelGuidDrawnBy(*world, descendant); !guid.IsNull())
                return guid;
        }
        return {};
    }

    // Each entity is in one parent's list, so the walk reaches each descendant once.
    std::vector<ECS::EntityHandle> frontier{handle};
    for (std::size_t next = 0; next < frontier.size(); ++next)
    {
        for (const ECS::EntityHandle child : (*childrenOf)(frontier[next]))
        {
            if (const GUID guid = ModelGuidDrawnBy(*world, child); !guid.IsNull())
                return guid;
            frontier.push_back(child);
        }
    }
    return {};
}

namespace {
/* The shared marker every entity-icon rule keys on. It goes on the element that
   actually draws the glyph — the tree's .hierarchy-preview-icon, the inspector
   header icon, the bookmark icon — so one selector reaches all three. Never on
   a row: a row carrying it would paint the glyph as its own background. */
constexpr const char* kEntityIconMarker = "entity-icon";
} // namespace

namespace {
// Calls `apply` with each class that can give an entity its icon.
template <typename Apply>
void ForEachEntityIconClass(Apply&& apply)
{
    static constexpr const char* kClasses[] = {
        "hierarchy-entity-camera",
        "hierarchy-entity-sky",
        "hierarchy-entity-reflection-probe",
        "hierarchy-entity-light-ambient",
        "hierarchy-entity-light-directional",
        "hierarchy-entity-light-spot",
        "hierarchy-entity-light-point",
        "hierarchy-entity-light-area",
        "hierarchy-entity-light-volume",
        "hierarchy-entity-shape-cube",
        "hierarchy-entity-shape-sphere",
        "hierarchy-entity-shape-capsule",
        "hierarchy-entity-shape-plane",
        "hierarchy-entity-model",
        "hierarchy-entity-sprite",
        "hierarchy-entity-physics",
        "hierarchy-entity-physics-settings",
        "hierarchy-entity-terrain",
        "hierarchy-entity-planet",
        "hierarchy-entity-tree-generator",
        "hierarchy-entity-ocean",
        "hierarchy-entity-spline",
        "hierarchy-entity-measure",
        "hierarchy-entity-measure-point",
        "hierarchy-entity-particles",
        "hierarchy-entity-video-texture",
        "hierarchy-entity-lens-flare",
        "hierarchy-entity-post-process-volume",
        "hierarchy-entity-wind-volume",
        "hierarchy-entity-terrain-surface-rules",
        "hierarchy-entity-empty",
    };
    for (const char* name : kClasses)
        apply(std::string(name));

    // The classes that component traits register are not in the list above and cannot be:
    // packages register them at runtime.
    const auto registered = Editor::EditorComponentTraitsRegistry::Get().Snapshot();
    for (const auto& [typeId, traits] : *registered)
    {
        (void)typeId;
        if (!traits.HierarchyRowClass.empty())
            apply(traits.HierarchyRowClass);
    }
}
} // namespace

void ClearHierarchyEntityIconClasses(UIElement* row)
{
    if (!row)
        return;
    row->RemoveClass(kEntityIconMarker);
    ForEachEntityIconClass([row](const std::string& name) { row->RemoveClass(name); });
}

GUID ApplyHierarchyEntityIconClasses(ECS::World* world, UIElement* row, ECS::EntityHandle handle,
                                     std::optional<EntityChildrenOf> childrenOf)
{
    ClearHierarchyEntityIconClasses(row);
    if (!world || !row || !handle.IsValid() || !world->IsValid(handle))
        return {};

    // A component's registered row class leads the chain: its owner chose the
    // glyph, as a prefab instance root shows the prefab glyph over its mesh.
    const auto registered = Editor::EditorComponentTraitsRegistry::Get().Snapshot();
    for (const auto& [typeId, traits] : *registered)
    {
        if (!traits.HierarchyRowClass.empty() && world->HasComponent(handle, typeId))
        {
            row->AddClass(traits.HierarchyRowClass);
            return {};
        }
    }

    if (world->GetComponent<Components::Camera>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-camera");
        return {};
    }
    if (world->GetComponent<Components::Skybox>(handle) != nullptr ||
        world->GetComponent<Components::SkyEnvironment>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-sky");
        return {};
    }
    if (world->GetComponent<Components::ReflectionProbe>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-reflection-probe");
        return {};
    }
    if (const auto* light = world->GetComponent<Components::Light>(handle))
    {
        using LT = Components::LightType;
        switch (light->Type)
        {
        case LT::Ambient:
            row->AddClass("hierarchy-entity-light-ambient");
            return {};
        case LT::Directional:
            row->AddClass("hierarchy-entity-light-directional");
            return {};
        case LT::Spot:
            row->AddClass("hierarchy-entity-light-spot");
            return {};
        case LT::Point:
            row->AddClass("hierarchy-entity-light-point");
            return {};
        case LT::Area:
            row->AddClass("hierarchy-entity-light-area");
            return {};
        case LT::Volume:
            row->AddClass("hierarchy-entity-light-volume");
            return {};
        default:
            return {};
        }
    }

    if (world->GetComponent<Components::ParticleEmitter3D>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-particles");
        return {};
    }

    if (world->GetComponent<Components::VideoTextureComponent>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-video-texture");
        return {};
    }

    if (const auto* meshRenderer = world->GetComponent<MeshRenderer>(handle))
    {
        const GUID g = ModelGuidFromMeshRenderer(*meshRenderer);
        using PG = Engine::Renderer::PrimitiveGenerator;
        if (PG::IsPrimitive(g))
        {
            if (g == PG::CubeGuid())
            {
                row->AddClass("hierarchy-entity-shape-cube");
                return {};
            }
            if (g == PG::SphereGuid())
            {
                row->AddClass("hierarchy-entity-shape-sphere");
                return {};
            }
            if (g == PG::CapsuleGuid())
            {
                row->AddClass("hierarchy-entity-shape-capsule");
                return {};
            }
            if (g == PG::GroundGuid())
            {
                row->AddClass("hierarchy-entity-shape-plane");
                return {};
            }
            if (g == PG::PlaneSpriteUvGuid())
            {
                if (IsSpriteMeshRenderer(*meshRenderer))
                    row->AddClass("hierarchy-entity-sprite");
                else
                    row->AddClass("hierarchy-entity-shape-plane");
                return {};
            }
            if (g == PG::PlaneGuid())
            {
                if (!world->GetComponent<Components::PolyhavenPlaceholder>(handle))
                {
                    if (IsSpriteMeshRenderer(*meshRenderer))
                        row->AddClass("hierarchy-entity-sprite");
                    else
                        row->AddClass("hierarchy-entity-shape-plane");
                    return {};
                }
            }
            return {};
        }
        if (MeshRendererReferencesModelAsset(*meshRenderer))
        {
            row->AddClass("hierarchy-entity-model");
            return {};
        }
        return {};
    }

    if (world->GetComponent<Components::OceanSurface>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-ocean");
        return {};
    }

    if (world->GetComponent<Components::Terrain>(handle) != nullptr)
    {
        const auto* terrain = world->GetComponent<Components::Terrain>(handle);
        if (terrain && terrain->Domain == Components::TerrainDomain::Spherical)
            row->AddClass("hierarchy-entity-planet");
        else
            row->AddClass("hierarchy-entity-terrain");
        return {};
    }

    if (world->GetComponent<Components::TerrainModifierVolume>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-terrain");
        return {};
    }

    if (world->GetComponent<Components::SplineComponent>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-spline");
        return {};
    }

    if (world->GetComponent<Components::MeasureComponent>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-measure");
        return {};
    }

    if (IsMeasureEndpointEntity(*world, handle))
    {
        row->AddClass("hierarchy-entity-measure-point");
        return {};
    }

    if (world->GetComponent<Components::PostProcessVolume>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-post-process-volume");
        return {};
    }

    if (world->GetComponent<Components::WindVolume>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-wind-volume");
        return {};
    }

    if (world->GetComponent<Components::LensFlareSource>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-lens-flare");
        return {};
    }

    if (world->GetComponent<Components::PhysicsWorldSettingsComponent>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-physics-settings");
        return {};
    }

    if (world->GetComponent<Components::PhysicsBody>(handle) != nullptr ||
        world->GetComponent<Components::PhysicsCollider>(handle) != nullptr)
    {
        row->AddClass("hierarchy-entity-physics");
        return {};
    }

    const GUID modelBelow = FindModelGuidForEntityOrChildren(world, handle, childrenOf);
    row->AddClass(modelBelow.IsNull() ? "hierarchy-entity-empty" : "hierarchy-entity-model");
    return modelBelow;
}

void CopyHierarchyEntityIconClassesToIcon(const UIElement& row, UIElement& icon)
{
    ClearHierarchyEntityIconClasses(&icon);
    ForEachEntityIconClass([&](const std::string& name)
                           {
        if (row.HasClass(name))
            icon.AddClass(name); });
    icon.AddClass(kEntityIconMarker);
}

void ApplyHierarchyEntityIconClassesToIcon(ECS::World* world, UIElement* icon,
                                           ECS::EntityHandle handle,
                                           std::optional<EntityChildrenOf> childrenOf)
{
    ApplyHierarchyEntityIconClasses(world, icon, handle, childrenOf);
    if (!icon)
        return;
    /* Only the glyph-drawing element gets the marker, so `.entity-icon` plus the
       kind class is one selector for the tree, the inspector header and the
       bookmark row alike. */
    icon->AddClass(kEntityIconMarker);
}

void ApplyTitleModelThumbnail(UIElement& titleEl, const std::string& relOrEngine, float iconSizePx)
{
    if (relOrEngine.empty())
    {
        titleEl.RemoveClass("hierarchy-entity-model-thumb");
        UI::Layout::DisableBackgroundOverride(titleEl);
        return;
    }
    constexpr uint32_t kBackgroundTintNoDim = 0xFFFFFFFFu;
    const float icon = std::max(1.0f, iconSizePx);
    BackgroundImageSource source{};
    constexpr const char* kEnginePrefix = "engine:";
    constexpr size_t kEnginePrefixLen = 7;
    if (relOrEngine.rfind(kEnginePrefix, 0) == 0)
    {
        source = BackgroundImageSource::Resource(relOrEngine.substr(kEnginePrefixLen));
    }
    else
    {
        source.Kind = BackgroundImageSource::SourceKind::Path;
        source.Value = relOrEngine;
    }
    BackgroundSizeValue size{};
    size.Mode = BackgroundSizeMode::Explicit;
    size.SizeX = icon;
    size.SizeXIsPercent = false;
    size.SizeY = icon;
    size.SizeYIsPercent = false;
    BackgroundPositionValue pos = BackgroundPositionValue::Percent(0.0f, 50.0f);

    titleEl.AddClass("hierarchy-entity-model-thumb");
    titleEl.Style()
        .Set(Style::BackgroundImage, source)
        .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
        .Set(Style::BackgroundSize, size)
        .Set(Style::BackgroundPosition, pos)
        .Set(Style::BackgroundTint, kBackgroundTintNoDim);
    ApplyModelThumbSaturationOverride(titleEl);
    titleEl.MarkDirty(UIElement::VisualDirty);
}

void ApplyInspectorEntityIcon(ECS::World* world,
                              const EditorContext* ctx,
                              UIElement& iconEl,
                              ECS::EntityHandle handle,
                              float iconSizePx,
                              UIManager* uiManager,
                              bool uiReplayActive,
                              UIElement* postActionHost)
{
    iconEl.RemoveClass("hierarchy-entity-model-thumb");
    UI::Layout::DisableBackgroundOverride(iconEl);

    ApplyHierarchyEntityIconClassesToIcon(world, &iconEl, handle);

    if (EntityIconIsCssOnly(iconEl))
        return;

    if (!world || !handle.IsValid() || !world->IsValid(handle))
        return;

    if (!ctx || uiReplayActive)
        return;

    const float modelThumbPx = std::max(1.0f, iconSizePx * 2.0f);

    const auto* phPlaceholder = world->GetComponent<Components::PolyhavenPlaceholder>(handle);
    if (phPlaceholder && phPlaceholder->slug[0] != '\0')
    {
        std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(std::string(phPlaceholder->Slug()));
        std::error_code ec;
        if (std::filesystem::exists(thumbPath, ec) && uiManager && ctx->Assets)
        {
            std::string pathStr = PathToUtf8(thumbPath);
            GUID thumbGuid = uiManager->BackgroundImages().ResolvePath(pathStr);
            if (!thumbGuid.IsNull())
            {
                // Uploads at once when the texture is loaded, otherwise requests it; never
                // waits (a first open can still be cooking it).
                uiManager->BackgroundImages().EnsureUploaded(thumbGuid);

                const float icon = modelThumbPx;
                BackgroundImageSource source{};
                source.Kind = BackgroundImageSource::SourceKind::Path;
                source.Value = pathStr;
                BackgroundSizeValue size{};
                size.Mode = BackgroundSizeMode::Explicit;
                size.SizeX = icon;
                size.SizeXIsPercent = false;
                size.SizeY = icon;
                size.SizeYIsPercent = false;
                BackgroundPositionValue pos = BackgroundPositionValue::Percent(0.0f, 50.0f);
                iconEl.AddClass("hierarchy-entity-model-thumb");
                iconEl.Style()
                    .Set(Style::BackgroundImage, source)
                    .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
                    .Set(Style::BackgroundSize, size)
                    .Set(Style::BackgroundPosition, pos)
                    .Set(Style::BackgroundTint, uint32_t(0xFFFFFFFFu));
                ApplyModelThumbSaturationOverride(iconEl);
                iconEl.MarkDirty(UIElement::VisualDirty);
            }
        }
        return;
    }

    if (ctx->Assets && uiManager)
    {
        const std::filesystem::path spritePath =
            TryResolveSpriteAlbedoTexture(world, handle, ctx->Assets).Path;
        if (!spritePath.empty())
        {
            std::error_code ec;
            if (std::filesystem::exists(spritePath, ec))
            {
                const std::string pathStr = PathToUtf8(spritePath);
                const GUID bgGuid = uiManager->BackgroundImages().ResolvePath(pathStr);
                if (!bgGuid.IsNull())
                {
                    auto texAsset = ctx->Assets->GetAsset(bgGuid);
                    if (!texAsset)
                    {
                        // Texture not yet cached — kick async; fall through
                        // and let the next repaint pick up the loaded asset.
                        ctx->Assets->LoadAsset(bgGuid,
                                               AssetLoadResultCallback{},
                                               AssetLoadPriority::High);
                    }
                    uiManager->BackgroundImages().EnsureUploaded(bgGuid);

                    (void)modelThumbPx;
                    BackgroundImageSource source{};
                    source.Kind = BackgroundImageSource::SourceKind::Path;
                    source.Value = pathStr;
                    BackgroundSizeValue size{};
                    size.Mode = BackgroundSizeMode::Contain;
                    BackgroundPositionValue pos = BackgroundPositionValue::Percent(50.0f, 50.0f);
                    iconEl.AddClass("hierarchy-entity-model-thumb");
                    iconEl.Style()
                        .Set(Style::BackgroundImage, source)
                        .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
                        .Set(Style::BackgroundSize, size)
                        .Set(Style::BackgroundPosition, pos)
                        .Set(Style::BackgroundTint, uint32_t(0xFFFFFFFFu));
                    ApplyModelThumbSaturationOverride(iconEl);
                    iconEl.MarkDirty(UIElement::VisualDirty);
                    return;
                }
            }
        }
    }

    if (ctx->Assets && ctx->Thumbnails)
    {
        const GUID modelGuid = FindModelGuidForEntityOrChildren(world, handle);
        if (!modelGuid.IsNull())
        {
            AssetMetadata meta;
            if (ctx->Assets->GetRegistry().TryGetAssetMetadata(modelGuid, meta))
            {
                const std::filesystem::path absPath = ctx->Assets->ResolveAssetPath(meta.Path);
                if (!absPath.empty() && postActionHost && uiManager)
                {
                    const int desiredSize =
                        static_cast<int>(std::clamp(modelThumbPx * 3.0f, 48.0f, 256.0f));
                    const uint64_t titleInstanceId = iconEl.GetInstanceId();

                    std::string immediate = ctx->Thumbnails->GetOrRequest(
                        absPath,
                        desiredSize,
                        [postActionHost, titleInstanceId, uiManager, modelThumbPx](const std::string& rel)
                        {
                            if (rel.empty())
                                return;
                            postActionHost->PostAction([titleInstanceId, uiManager, rel, modelThumbPx]()
                                                       {
                                                           if (!uiManager)
                                                               return;
                                                           UIElement* te = uiManager->FindElementByInstanceId(titleInstanceId);
                                                           if (!te)
                                                               return;
                                                           ApplyTitleModelThumbnail(*te, rel, modelThumbPx); });
                        },
                        true);
                    if (!immediate.empty())
                        ApplyTitleModelThumbnail(iconEl, immediate, modelThumbPx);
                }
            }
        }
    }
}

} // namespace GameEngine::Editor
