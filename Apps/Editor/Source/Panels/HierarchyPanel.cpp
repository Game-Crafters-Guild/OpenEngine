#include "Panels/HierarchyPanel.h"
#include "Prefabs/PrefabService.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "UndoRedo/SceneViewDropUndoCommand.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Editor/Entities/SkyboxEntityFactory.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "Assets/Polyhaven/PolyhavenPlaceholderFactory.h"
#include "Assets/Polyhaven/PolyhavenService.h"
#include "Assets/TextureAsset.h"
#include "EditorContextMenu/UIContextMenu.h"
#include "Editor/Registries/EditorPluginRegistry.h"
#include "Editor/Hierarchy/HierarchyDataProvider.h"
#include "Editor/Hierarchy/HierarchyEmptyParent.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityCommands.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDelete.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityRename.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Hierarchy/HierarchyReparent.h"
#include "Editor/Hierarchy/HierarchyReparentRules.h"
#include "Editor/Hierarchy/HierarchySearch.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/PolyhavenPlaceholder.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LensFlareSource.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/Components.h"   // Disabled marker component
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h" // ensure template implementations are visible
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Assets/AsyncAssetHelpers.h"
#include "Editor/DragDropPayloads.h"
#include "Editor/EditorTreeTitleIconVars.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Entities/EntityDuplicate.h"
#include "Editor/Entities/EntityMaterialTextureAssign.h"
#include "Editor/Hierarchy/HierarchyEnableState.h"
#include "Editor/Hierarchy/HierarchyRowActivity.h"
#include "Editor/Hierarchy/HierarchyRowEye.h"
#include "Editor/Hierarchy/HierarchyLightIconTint.h"
#include "Editor/Hierarchy/HierarchyRenderLayerEdit.h"
#include "Inspectors/RenderLayers/RenderLayerField.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.h"
#include "Editor/Hierarchy/HierarchyNavigationBar.h"
#include "Editor/Settings/FbxImportSettings.h"
#include "Editor/Entities/SpriteEntityFactory.h"
#include "EditorContext.h"
#include "EditorContextMenu/UIContextMenu.h"
#include "InspectorRegistry.h"
#include "Inspectors/ComponentPresets.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Sky/SkyEnvironment/SkyEnvironmentCreation.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "Mathematics/Types.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "Platform/ContextMenu.h"
#include "Platform/Window.h"
#include "PlayMode/PlayModeManager.h"
#include "Scripting/EditorScriptMenuRegistry.h"
#include "CBTTerrainECS/TerrainProvisioning.h"
#include "Terrain/TerrainEntityProvisioning.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailHandler.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/MaskField.h"
#include "UI/EditorIcons.h"
#include "UI/EditorSearchBars.h"
#include "UI/Interaction/Payload.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/PanelSearchBar.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/DeleteEntitiesSelectionCommand.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/MaterialDropOnMeshCommand.h"
#include "UndoRedo/ReparentReorderEntitiesCommand.h"
#include "UndoRedo/TextureDropOnMeshCommand.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "UndoRedo/SelectionStepCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "VersionControl/Ui/HierarchyVcsController.h"
#include "Editor/Vcs/VcsStatusUi.h"
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <thread>

#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CapsuleColliderShape.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "Types/StringUtils.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace GameEngine
{
namespace
{

// RAII: force a bool flag true for the current scope and restore its prior value on exit
// (exception-safe). Used to keep selection-undo suppressed across a programmatic selection
// change / structural refresh even if a callee throws — otherwise a std::bad_alloc mid-refresh
// would leave the flag stuck true and silently stop recording selection-undo for the session.
struct ScopedFlag
{
    bool& m_Flag;
    bool m_Prev;
    explicit ScopedFlag(bool& flag) : m_Flag(flag), m_Prev(flag) { m_Flag = true; }
    ~ScopedFlag() { m_Flag = m_Prev; }
    ScopedFlag(const ScopedFlag&) = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;
};

} // namespace

using Components::MakeName;
using Components::MeshRenderer;
using Components::Name;
using Components::Parent;
using Components::Transform;
using ECS::EntityHandle;
using ECS::World;

namespace
{
std::string GetEntitySceneTagString(ECS::World& world, ECS::EntityHandle h)
{
    if (const auto* t = world.GetComponent<Components::SceneEntityTag>(h))
        return std::string(t->View());
    return {};
}

ECS::EntityHandle FindEntityBySceneTag(ECS::World& world, std::string_view tag)
{
    if (tag.empty())
        return {};
    std::vector<ECS::EntityHandle> snap;
    world.GetAliveEntitiesSnapshot(snap);
    for (auto h : snap)
    {
        if (!world.IsValid(h))
            continue;
        if (const auto* t = world.GetComponent<Components::SceneEntityTag>(h))
        {
            if (tag == t->View())
                return h;
        }
    }
    return {};
}
} // namespace

static constexpr TreeId kRootId = HierarchyDataProvider::kRootId;

namespace
{
// Built-in Hierarchy context menu commands (must fit in 16-bit on Win32).
constexpr uint32_t kCmdCreateEmptyEntity = 0x4101;
constexpr uint32_t kCmdCreateAsEmptyParent = 0x4102;
constexpr uint32_t kCmdCreateShapeCube = 0x4110;
constexpr uint32_t kCmdCreateShapeSphere = 0x4111;
constexpr uint32_t kCmdCreateShapeCapsule = 0x4112;
constexpr uint32_t kCmdCreateShapePlane = 0x4113;
constexpr uint32_t kCmdCreateCamera = 0x4120;
constexpr uint32_t kCmdCreateLightDirectional = 0x4130;
constexpr uint32_t kCmdCreateLightPoint = 0x4131;
constexpr uint32_t kCmdCreateLightSpot = 0x4132;
constexpr uint32_t kCmdCreateLightAmbient = 0x4133;
constexpr uint32_t kCmdCreateLightArea = 0x4134;
constexpr uint32_t kCmdCreateTerrain = 0x4140;      // "Terrain (512 m)" preset + the create_terrain IPC default
constexpr uint32_t kCmdCreateTerrainLarge = 0x4147; // "Terrain - Large (4 km)"
constexpr uint32_t kCmdCreatePlanet5km = 0x4148;    // "Planet (5 km)"
constexpr uint32_t kCmdCreatePlanet50km = 0x4149;   // "Planet (50 km)"
constexpr uint32_t kCmdCreatePostProcessVolume = 0x4141;
constexpr uint32_t kCmdCreateOcean = 0x4143;
constexpr uint32_t kCmdCreateParticleEmitter = 0x4142;
constexpr uint32_t kCmdCreateWindVolume = 0x4144;
constexpr uint32_t kCmdCreateReflectionProbe = 0x4145;
constexpr uint32_t kCmdCreateSkyEnvironment = 0x4146;
constexpr uint32_t kCmdCreateDDGIVolume = 0x414A;
constexpr uint32_t kCmdNewScene = 0x4150;
constexpr uint32_t kCmdSortCustom = 0x4170;
constexpr uint32_t kCmdSortAlphabetical = 0x4171;
constexpr uint32_t kCmdSortType = 0x4172;
constexpr uint32_t kCmdSortAscending = 0x4173;
constexpr uint32_t kCmdSortDescending = 0x4174;
constexpr uint32_t kCmdShowRenderLayer = 0x4175;
constexpr uint32_t kCmdShowVcsSceneDiffDots = 0x4176;
constexpr uint32_t kCmdShowMeshLocation = 0x4180;
constexpr uint32_t kCmdAddToBookmarks = 0x4190;
constexpr uint32_t kCmdLoadRecentSceneBase = 0x41A0;
constexpr uint32_t kCmdLoadRecentSceneCount = 10;
constexpr uint32_t kCmdLoadRecentSceneEmpty = 0x41AF;
constexpr const char* kIconEmptyEntity = "editor:Icons/EmptyEntity.svg";
constexpr const char* kIconCamera = "editor:Icons/videocam.svg";
constexpr const char* kIconLightDirectional = "editor:Icons/DirectionalLight.svg";
constexpr const char* kIconLightSpot = "editor:Icons/SpotLight.svg";
constexpr const char* kIconLightAmbient = "editor:Icons/AmbientLight.svg";
constexpr const char* kIconLightArea = "editor:Icons/arealight.svg";
constexpr const char* kIconPlanet = "editor:Icons/planet.svg";
constexpr const char* kIconParticles = "editor:Icons/sparkles.svg";
constexpr const char* kIconSkyEnvironment = "editor:Icons/skyenvironment.svg";

bool IsLoadRecentSceneCommand(uint32_t cmd)
{
    return cmd >= kCmdLoadRecentSceneBase && cmd < (kCmdLoadRecentSceneBase + kCmdLoadRecentSceneCount);
}

std::string BuildRecentSceneMenuLabel(const std::filesystem::path& scenePath,
                                      const std::unordered_map<std::string, size_t>& fileNameCounts)
{
    std::string label = PathToNativeUtf8(scenePath.filename());
    if (label.empty())
        label = PathToNativeUtf8(scenePath);

    auto it = fileNameCounts.find(label);
    if (it != fileNameCounts.end() && it->second > 1)
    {
        const std::string parent = PathToNativeUtf8(scenePath.parent_path().filename());
        if (!parent.empty())
            label += " (" + parent + ")";
    }

    std::replace(label.begin(), label.end(), '/', '-');
    return label;
}

inline Transform MakeIdentityTransform()
{
    Transform t{};
    t.SetIdentity();
    return t;
}

// SelectionModel stores ids in an unordered_set; GetSelection() order is not stable. Compare as sets.
inline bool SelectionItemSetsEqual(const std::vector<UI::Interaction::ItemId>& a,
                                   const std::vector<UI::Interaction::ItemId>& b)
{
    if (a.size() != b.size())
        return false;
    std::vector<UI::Interaction::ItemId> sa = a;
    std::vector<UI::Interaction::ItemId> sb = b;
    std::sort(sa.begin(), sa.end());
    std::sort(sb.begin(), sb.end());
    return sa == sb;
}

// The title of a step that creates one entity: "Created: Cube", or the step's name when the entity has no name.
std::string CreatedEntityTitle(const std::string& stepName, const Name& entityName)
{
    return entityName.View().empty() ? stepName : "Created: " + std::string(entityName.View());
}

class CreateEntityCommand final : public Editor::IEditorCommand
{
  public:
    CreateEntityCommand(std::string name,
                        ECS::World* world,
                        Editor::EditorChangeNotifications* notifications,
                        ECS::EntityHandle entity,
                        Transform transform,
                        Name entityName,
                        bool hasParent,
                        Parent parent,
                        bool hasRenderer,
                        MeshRenderer renderer,
                        bool hasCamera,
                        Components::Camera camera,
                        bool hasLight,
                        Components::Light light,
                        bool hasPhysicsBody,
                        Components::PhysicsBody physicsBody,
                        bool hasPhysicsCollider,
                        Components::PhysicsCollider physicsCollider,
                        bool hasBoxShape,
                        Components::BoxColliderShape boxShape,
                        bool hasSphereShape,
                        Components::SphereColliderShape sphereShape,
                        bool hasCapsuleShape,
                        Components::CapsuleColliderShape capsuleShape,
                        Components::HierarchyOrder hierarchyOrder)
        : m_Name(std::move(name)),
          m_World(world),
          m_Notifications(notifications),
          m_Entity(entity),
          m_Transform(transform),
          m_EntityName(entityName),
          m_HasParent(hasParent),
          m_Parent(parent),
          m_HasRenderer(hasRenderer),
          m_Renderer(renderer),
          m_HasCamera(hasCamera),
          m_Camera(camera),
          m_HasLight(hasLight),
          m_Light(light),
          m_HasPhysicsBody(hasPhysicsBody),
          m_PhysicsBody(physicsBody),
          m_HasPhysicsCollider(hasPhysicsCollider),
          m_PhysicsCollider(physicsCollider),
          m_HasBoxShape(hasBoxShape),
          m_BoxShape(boxShape),
          m_HasSphereShape(hasSphereShape),
          m_SphereShape(sphereShape),
          m_HasCapsuleShape(hasCapsuleShape),
          m_CapsuleShape(capsuleShape),
          m_HierarchyOrder(hierarchyOrder)
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetTitle() const override { return CreatedEntityTitle(m_Name, m_EntityName); }

    void Do() override { Redo(); }

    void Undo() override
    {
        if (!m_World || !m_Entity.IsValid())
            return;
        m_World->DestroyEntityImmediatePreserveHandle(m_Entity);
        NotifyWorldStructure(m_Notifications, m_World);
    }

    void Redo() override
    {
        if (!m_World || !m_Entity.IsValid())
            return;

        if (!m_World->ReviveEntityImmediatePreserveHandle(m_Entity))
            return;

        m_World->AddComponentImmediate(m_Entity, m_Transform);
        m_World->AddComponentImmediate(m_Entity, m_EntityName);
        if (m_HasParent)
        {
            m_World->AddComponentImmediate(m_Entity, m_Parent);
        }
        if (m_HasRenderer)
        {
            m_World->AddComponentImmediate(m_Entity, m_Renderer);
        }
        if (m_HasCamera)
        {
            m_World->AddComponentImmediate(m_Entity, m_Camera);
        }
        if (m_HasLight)
        {
            m_World->AddComponentImmediate(m_Entity, m_Light);
        }
        if (m_HasPhysicsBody)
        {
            m_World->AddComponentImmediate(m_Entity, m_PhysicsBody);
        }
        if (m_HasPhysicsCollider)
        {
            m_World->AddComponentImmediate(m_Entity, m_PhysicsCollider);
        }
        if (m_HasBoxShape)
        {
            m_World->AddComponentImmediate(m_Entity, m_BoxShape);
        }
        if (m_HasSphereShape)
        {
            m_World->AddComponentImmediate(m_Entity, m_SphereShape);
        }
        if (m_HasCapsuleShape)
        {
            m_World->AddComponentImmediate(m_Entity, m_CapsuleShape);
        }
        m_World->AddComponentImmediate(m_Entity, m_HierarchyOrder);
        NotifyWorldStructure(m_Notifications, m_World);
    }

  private:
    std::string m_Name;
    ECS::World* m_World = nullptr;                                // not owned
    Editor::EditorChangeNotifications* m_Notifications = nullptr; // not owned
    ECS::EntityHandle m_Entity{};

    Transform m_Transform{};
    Name m_EntityName{};
    bool m_HasParent = false;
    Parent m_Parent{};
    bool m_HasRenderer = false;
    MeshRenderer m_Renderer{};
    bool m_HasCamera = false;
    Components::Camera m_Camera{};
    bool m_HasLight = false;
    Components::Light m_Light{};

    bool m_HasPhysicsBody = false;
    Components::PhysicsBody m_PhysicsBody{};
    bool m_HasPhysicsCollider = false;
    Components::PhysicsCollider m_PhysicsCollider{};
    bool m_HasBoxShape = false;
    Components::BoxColliderShape m_BoxShape{};
    bool m_HasSphereShape = false;
    Components::SphereColliderShape m_SphereShape{};
    bool m_HasCapsuleShape = false;
    Components::CapsuleColliderShape m_CapsuleShape{};
    Components::HierarchyOrder m_HierarchyOrder{};
};

class CreateParticleEmitterEntityCommand final : public Editor::IEditorCommand
{
  public:
    CreateParticleEmitterEntityCommand(std::string name,
                                       ECS::World* world,
                                       Editor::EditorChangeNotifications* notifications,
                                       ECS::EntityHandle entity,
                                       Transform transform,
                                       Name entityName,
                                       bool hasParent,
                                       Parent parent,
                                       const Components::ParticleEmitter3D& emitter,
                                       Components::HierarchyOrder hierarchyOrder)
        : m_Name(std::move(name)), m_World(world), m_Notifications(notifications), m_Entity(entity), m_Transform(transform), m_EntityName(entityName), m_HasParent(hasParent), m_Parent(parent), m_Emitter(emitter), m_HierarchyOrder(hierarchyOrder)
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetTitle() const override { return CreatedEntityTitle(m_Name, m_EntityName); }

    void Do() override { Redo(); }

    void Undo() override
    {
        if (!m_World || !m_Entity.IsValid())
            return;
        m_World->DestroyEntityImmediatePreserveHandle(m_Entity);
        NotifyWorldStructure(m_Notifications, m_World);
    }

    void Redo() override
    {
        if (!m_World || !m_Entity.IsValid())
            return;
        if (!m_World->ReviveEntityImmediatePreserveHandle(m_Entity))
            return;

        m_World->AddComponentImmediate(m_Entity, m_Transform);
        m_World->AddComponentImmediate(m_Entity, m_EntityName);
        if (m_HasParent)
            m_World->AddComponentImmediate(m_Entity, m_Parent);
        m_World->AddComponentImmediate(m_Entity, m_Emitter);
        m_World->AddComponentImmediate(m_Entity, m_HierarchyOrder);
        NotifyWorldStructure(m_Notifications, m_World);
    }

  private:
    std::string m_Name;
    ECS::World* m_World = nullptr;
    Editor::EditorChangeNotifications* m_Notifications = nullptr;
    ECS::EntityHandle m_Entity{};
    Transform m_Transform{};
    Name m_EntityName{};
    bool m_HasParent = false;
    Parent m_Parent{};
    Components::ParticleEmitter3D m_Emitter{};
    Components::HierarchyOrder m_HierarchyOrder{};
};

class CreateReflectionProbeEntityCommand final : public Editor::IEditorCommand
{
  public:
    CreateReflectionProbeEntityCommand(std::string name,
                                       ECS::World* world,
                                       Editor::EditorChangeNotifications* notifications,
                                       ECS::EntityHandle entity,
                                       Transform transform,
                                       Name entityName,
                                       bool hasParent,
                                       Parent parent,
                                       Components::ReflectionProbe probe,
                                       Components::HierarchyOrder hierarchyOrder)
        : m_Name(std::move(name)),
          m_World(world),
          m_Notifications(notifications),
          m_Entity(entity),
          m_Transform(transform),
          m_EntityName(entityName),
          m_HasParent(hasParent),
          m_Parent(parent),
          m_Probe(probe),
          m_HierarchyOrder(hierarchyOrder)
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetTitle() const override { return CreatedEntityTitle(m_Name, m_EntityName); }

    void Do() override { Redo(); }

    void Undo() override
    {
        if (!m_World || !m_Entity.IsValid())
            return;
        m_World->DestroyEntityImmediatePreserveHandle(m_Entity);
        NotifyWorldStructure(m_Notifications, m_World);
    }

    void Redo() override
    {
        if (!m_World || !m_Entity.IsValid())
            return;
        if (!m_World->ReviveEntityImmediatePreserveHandle(m_Entity))
            return;

        m_World->AddComponentImmediate(m_Entity, m_Transform);
        m_World->AddComponentImmediate(m_Entity, m_EntityName);
        if (m_HasParent)
            m_World->AddComponentImmediate(m_Entity, m_Parent);
        m_World->AddComponentImmediate(m_Entity, m_Probe);
        m_World->AddComponentImmediate(m_Entity, m_HierarchyOrder);
        NotifyWorldStructure(m_Notifications, m_World);
    }

  private:
    std::string m_Name;
    ECS::World* m_World = nullptr;
    Editor::EditorChangeNotifications* m_Notifications = nullptr;
    ECS::EntityHandle m_Entity{};
    Transform m_Transform{};
    Name m_EntityName{};
    bool m_HasParent = false;
    Parent m_Parent{};
    Components::ReflectionProbe m_Probe{};
    Components::HierarchyOrder m_HierarchyOrder{};
};

} // namespace

namespace
{
std::mutex& HierarchyPanelRegistryMutex()
{
    static std::mutex m;
    return m;
}

std::unordered_set<HierarchyPanel*>& HierarchyPanelRegistry()
{
    static std::unordered_set<HierarchyPanel*> s;
    return s;
}

// The selected entities as the history row names them: "Rock_03", or "Rock_03 and 2 more".
std::string SelectedEntityNames(const ECS::World* world, const std::vector<UI::Interaction::ItemId>& selection)
{
    std::vector<std::string> names;
    for (const UI::Interaction::ItemId item : selection)
    {
        const auto id = static_cast<TreeId>(item);
        if (id == 0 || id == kRootId || Editor::IsGhostTreeId(id))
            continue;
        const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(id);
        names.push_back(world && world->IsValid(entity) ? Editor::EntityDisplayName(*world, entity)
                                                        : Editor::EntityIdLabel(entity));
    }
    return Editor::HistoryValueFormatter::ObjectList(names);
}

// True for a picture that a drop on the Hierarchy places as an entity.
bool IsPlacedPictureFile(const std::filesystem::path& file)
{
    const std::string extension = LowerCaseExtension(file);
    return extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".hdr" ||
           extension == ".exr";
}

} // namespace

HierarchyPanel::HierarchyPanel()
    : DockPanel("Hierarchy")
{
    m_VcsController = std::make_unique<Editor::HierarchyVcsController>(*this);
    {
        std::lock_guard<std::mutex> lock(HierarchyPanelRegistryMutex());
        HierarchyPanelRegistry().insert(this);
    }

    // Used by styling (e.g. for search bar positioning).
    AddClass("hierarchy-panel");
    // The panel's own sheet: the rows' enable-state classes (Editor::HierarchyRowActivity).
    RequestSubtreeStyleAssetPath("UI/panels/HierarchyPanel.css", "editor");

    auto tree = std::make_unique<TreeView>();
    m_Tree = tree.get();
    // Ensure the TreeView participates in flex layout as a fill container
    // (matches Assets panel styling).
    m_Tree->AddClass("tree");
    m_Tree->SetShowRoot(false);
    m_Tree->SetFoldoutTogglesEntireSubtree(true);

    m_Tree->SetOnItemResizeGesture([this](float delta) { ApplyTreeIconSizeFromScroll(delta); });

    // Selection model (needed for .selected CSS styling).
    m_Selection = std::make_unique<UI::Interaction::SelectionModel>();
    m_Tree->SetSelectionModel(m_Selection.get());

    // Provider
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    m_World = world;
    m_Provider = std::make_unique<HierarchyDataProvider>(world);
    m_Tree->SetDataProvider(m_Provider.get());
    m_LastLifecycleResetGen = world ? world->GetLifecycleResetGeneration() : 0;
    // Defer the initial hierarchy build until after startup/world mutation finishes.
    // Some startup paths clear/reseed the world shortly after UI creation; rebuilding while the
    // ECS is mid-mutation can lead to iterator/pointer invalidation.
    this->PostAction([this]()
                     {
                         if (m_Provider && m_Tree)
                             m_Provider->Sync(*m_Tree);
                         if (m_Tree)
                             m_Tree->RefreshFromProvider(); });

    // Selection wiring
    m_Tree->SetOnSelectionChanged([this](TreeId id)
                                  {
                                      if (!m_Selection)
                                          return;

                                      if (m_World && !m_SuppressSelectionUndo && !m_SkipOnSelectEntity)
                                          m_SelectionClaimedResetGen = m_World->GetLifecycleResetGeneration();

                                      // Capture current selection for undo/redo.
                                      UI::Interaction::ItemId anchorAfter = m_Selection->GetAnchor();
                                      std::vector<UI::Interaction::ItemId> selectionAfter = m_Selection->GetSelection();

                                      if (m_Undo && !m_SuppressSelectionUndo)
                                      {
                                          std::vector<UI::Interaction::ItemId> selectionBefore = m_LastSelectionIds;
                                          UI::Interaction::ItemId anchorBefore = m_LastSelectionAnchor;

                                          // Only create an undo command if the selection actually changed.
                                          if (!SelectionItemSetsEqual(selectionBefore, selectionAfter) || anchorBefore != anchorAfter)
                                              Editor::CommitSelectionStep<HierarchyPanel, SelectionStep>(
                                                  *m_Undo, "Hierarchy Selection", *this, &ApplySelectionStep,
                                                  {std::move(selectionBefore), anchorBefore},
                                                  {selectionAfter, anchorAfter},
                                                  SelectedEntityNames(m_World, selectionAfter));
                                      }

                                      // Update snapshot for next time.
                                      m_LastSelectionIds = std::move(selectionAfter);
                                      m_LastSelectionAnchor = anchorAfter;

                                      // Direct user input path: refresh visuals and inspector immediately.
                                      if (m_Tree)
                                          m_Tree->RefreshFromProvider();
                                      if (!m_SkipOnSelectEntity && id != kRootId)
                                      {
                                          // Prevent the SceneView round-trip from resetting multi-selection.
                                          m_SkipSyncFromSceneView = true;

                                          // Collect all selected entities for multi-edit inspector.
                                          // Use the selection model's true anchor (not the `id` argument, which
                                          // is the row that fired the change — TreeView passes the cursor row
                                          // for Shift+Up/Down range extensions, not the preserved anchor).
                                          // Placing the real anchor first keeps the SceneView round-trip from
                                          // corrupting m_Anchor when SelectEntities rebuilds the selection.
                                          std::vector<ECS::EntityHandle> selectedEntities;
                                          if (m_Selection)
                                          {
                                              const auto allIds = m_Selection->GetSelection();
                                              selectedEntities.reserve(allIds.size());
                                              const UI::Interaction::ItemId trueAnchorId = m_Selection->GetAnchor();
                                              ECS::EntityHandle anchorEntity{};
                                              if (trueAnchorId != 0 && trueAnchorId != kRootId)
                                                  anchorEntity = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(trueAnchorId));
                                              if (anchorEntity.IsValid())
                                                  selectedEntities.push_back(anchorEntity);
                                              for (auto sid : allIds)
                                              {
                                                  if (sid == 0 || sid == kRootId)
                                                      continue;
                                                  ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(sid));
                                                  if (h.IsValid() && h != anchorEntity)
                                                      selectedEntities.push_back(h);
                                              }
                                          }

                                          // With a true multi-selection, only fire the multi-entity callback.
                                          // The single-entity path routes through SceneViewController::OnEntityPicked
                                          // which clears m_SelectedEntities and pushes just the anchor — that
                                          // races the multi-entity update and collapses the hierarchy back to
                                          // a single row on the next sync. For multi-select the scene view
                                          // must learn about the full set (via OnEntitiesMarqueeSelected),
                                          // not just the anchor.
                                          const bool multi = selectedEntities.size() > 1;
                                          if (m_OnSelectEntity && !multi)
                                          {
                                              if (id != 0)
                                                  m_OnSelectEntity(Editor::DecodeHierarchyTreeId(static_cast<TreeId>(id)));
                                              else if (selectedEntities.empty())
                                                  m_OnSelectEntity({});
                                          }

                                          // Notify inspector (and scene view, when wired) with all selected entities.
                                          if (m_OnSelectEntities && !selectedEntities.empty())
                                              m_OnSelectEntities(selectedEntities);

                                          m_SkipSyncFromSceneView = false;
                                      }
                                  });

    // Activation: double-click fires frame-in-scene-view.
    m_Tree->SetOnItemActivated([this](TreeId id)
                               {
        if (!m_OnHierarchyItemActivated || id == 0 || id == kRootId)
            return;
        m_OnHierarchyItemActivated(Editor::DecodeHierarchyTreeId(id)); });
    // A slow second click on the selected entity renames it, as F2 does.
    m_Tree->SetOnItemRenameRequested([this](TreeId) { BeginRenameOfSelectedEntity(); });

    m_RowEye = std::make_unique<Editor::HierarchyRowEye>(Editor::HierarchyRowEyeHost{
        [this] { return m_World; },
        [this](const UIElement& row) { return EntityShownBy(row); },
        [this](ECS::EntityHandle clicked) { return ResolveRowActionTargets(clicked); },
        [this](UIElement& row, ECS::EntityHandle entity)
        {
            if (m_World && m_Tree)
                m_RowActivity.Present(*m_World, entity, m_Tree->BoundIdOf(&row), row);
        }});
    // Per-row styling: add/remove a class when the underlying entity is disabled.
    m_Tree->SetOnRowBound([this](TreeId id, UIElement* row)
                          {
	        GE_CPU_PROFILE_SCOPE("HierarchyPanel.BindRow");
	        if (!row)
	            return;
	        // A rename field on a row that now shows another entity would rename the wrong one.
	        const bool showsEntity = id != 0 && id != kRootId && !Editor::IsGhostTreeId(id);
	        m_EntityRename.OnRowBound(*row, showsEntity ? Editor::DecodeHierarchyTreeId(id) : ECS::EntityHandle{});
	        if (!m_World)
	            return;
	        if (id == 0 || id == kRootId)
	            return;

            // A ghost row has no entity behind it; the decode below would yield
            // an invalid handle and every entity affordance would be skipped
            // anyway, so take it here and give the row its own presentation.
            if (Editor::IsGhostTreeId(id))
            {
                if (m_VcsController)
                    m_VcsController->DecorateGhostRow(id, *row);
                return;
            }
            row->RemoveClass("hierarchy-ghost-row");

	        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
	        if (!handle.IsValid() || !m_World->IsValid(handle))
	            return;

	        ECS::Entity entity(m_World, handle);
	        if (!entity.IsValid())
	            return;

	        if (m_LockedEntities.count(handle) ||
                (m_VcsController && m_VcsController->IsSceneLocked()))
	            row->AddClass("entity-locked");
	        else
	            row->RemoveClass("entity-locked");

	        // Distinguish runtime-created entities during play mode.
	        if (m_Context && m_Context->PlayMode && m_Context->PlayMode->IsRuntimeEntity(handle))
	            row->AddClass("entity-runtime");
	        else
	            row->RemoveClass("entity-runtime");

	        // The provider's child lists are the tree the rows show.
	        auto childrenOf = [this](ECS::EntityHandle parent) { return m_Provider->ChildrenOf(parent); };
	        const GUID modelBelow = Editor::ApplyHierarchyEntityIconClasses(m_World, row, handle, childrenOf);

            // Keep the preview icon separate from the title so it can have its own
            // hover state.  TreeView rows are pooled, so create the child once and
            // reuse it across bindings just like the Assets tree does.
            UIElement* titleEl = nullptr;
            UIElement* previewIconEl = nullptr;
            MaskField* renderLayerField = nullptr;
            for (const auto& child : row->GetChildren())
            {
                if (child && child->HasClass("tree-title"))
                {
                    titleEl = child.get();
                }
                else if (child && child->HasClass("hierarchy-preview-icon"))
                    previewIconEl = child.get();
                else if (child && child->HasClass("hierarchy-render-layer-dropdown"))
                    renderLayerField = dynamic_cast<MaskField*>(child.get());
            }
            if (m_VcsController)
                m_VcsController->DecorateRow(handle, *row);
            Editor::HierarchyRowParts rowParts{*row, titleEl};
            Editor::ApplyHierarchyRowDecorations(*m_World, handle, rowParts);
            if (titleEl && !previewIconEl)
            {
                auto previewIcon = std::make_unique<UIElement>();
                previewIcon->AddClass("hierarchy-preview-icon");
                previewIcon->AddClass("tree-icon-hit-target");
                previewIcon->SetDisableClipCulling(true);
                previewIcon->RegisterEventHandler(kEventMouseLeave, [](UIEvent& e)
                                                  {
                                                      if (e.CurrentTarget)
                                                          e.CurrentTarget->RemoveClass("tree-icon-hover-preview-suppressed");
                                                  });
                previewIconEl = previewIcon.get();
                row->AddChild(std::move(previewIcon));
            }
            if (!renderLayerField)
            {
                // A pooled row's first bind: the layer field is created once per row, so the
                // row's own handlers are wired here too. Each asks the tree which item the
                // row shows now, so a recycled row never answers for its previous item.
                row->RegisterEventHandler(kEventMouseEnter, [this, row](UIEvent&)
                                          {
                    if (!m_OnHoverEntity || !m_Tree)
                        return;
                    const TreeId tid = m_Tree->BoundIdOf(row);
                    if (tid == 0 || tid == kRootId)
                        return;
                    m_OnHoverEntity(Editor::DecodeHierarchyTreeId(tid));
                });
                row->RegisterEventHandler(kEventMouseLeave, [this](UIEvent&)
                                          {
                    if (m_OnHoverEntity)
                        m_OnHoverEntity({});
                });

                auto layers = std::make_unique<MaskField>();
                layers->AddClass("hierarchy-render-layer-dropdown");
                Editor::FeedRenderLayerNames(*layers);
                layers->SetNothingTooltip(Editor::kRenderLayersNothingTooltip);
                renderLayerField = layers.get();
                renderLayerField->SetOnBitsChanged([this, row](uint32 bits, bool on)
                {
                    if (!m_World || !m_Tree)
                        return;
                    const TreeId tid = m_Tree->BoundIdOf(row);
                    if (tid == 0 || tid == kRootId)
                        return;
                    const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(tid);
                    if (!entity.IsValid() || !m_World->IsValid(entity))
                        return;

                    // A row inside the selection applies the layer to the whole selection,
                    // the same rule the enable-toggle icon follows; each entity keeps its
                    // other layers.
                    Editor::ApplyRenderLayerBits(*m_World, ResolveRowActionTargets(entity), bits, on,
                                                 m_Undo, m_ChangeNotifications);
                });
                row->AddChild(std::move(layers));

                m_RowEye->AddTo(*row);
            }
            // After the row's own children exist, so a first bind presents the eye too.
            m_RowActivity.Present(*m_World, handle, id, *row);
            m_RowEye->Present(*row, handle, m_Provider->IsExpandable(id));

            const auto* layerRenderer = m_World->GetComponent<Components::MeshRenderer>(handle);
            const bool showRenderLayerDropdown = m_ShowRenderLayer && layerRenderer;
            UI::Layout::SetElementHidden(*renderLayerField, !showRenderLayerDropdown);
            // The dropdown is anchored to the row's right edge rather than flowed,
            // so the title has to reserve its strip explicitly (theme/views.css).
            if (showRenderLayerDropdown)
                row->AddClass("has-render-layer");
            else
                row->RemoveClass("has-render-layer");
            // A narrow panel gets a shorter control rather than none: the layer
            // stays readable and the name keeps usable room.
            constexpr float kNarrowRenderLayerPx = 400.0f;
            const bool narrowRenderLayer =
                showRenderLayerDropdown && GetLayoutWidth() < kNarrowRenderLayerPx;
            if (narrowRenderLayer)
                row->AddClass("render-layer-narrow");
            else
                row->RemoveClass("render-layer-narrow");
            if (showRenderLayerDropdown)
                renderLayerField->SetValueWithoutNotify(layerRenderer->RenderLayers.Bits);
            if (titleEl && previewIconEl)
            {
                titleEl->AddClass("tree-title-no-icon");
                titleEl->RemoveClass("hierarchy-entity-model-thumb");
                UI::Layout::DisableBackgroundOverride(*titleEl);

                const float iconSize = std::max(1.0f, m_LastTreeIconSizePx);
                previewIconEl->Style()
                    .Set(Style::Width, StyleLength::Px(iconSize))
                    .Set(Style::Height, StyleLength::Px(iconSize))
                    .Set(Style::MinWidth, StyleLength::Px(iconSize))
                    .Set(Style::MinHeight, StyleLength::Px(iconSize));
                previewIconEl->RemoveClass("hierarchy-entity-model-thumb");
                UI::Layout::DisableBackgroundOverride(*previewIconEl);

                /* The glyph is drawn by this icon, not the row, so the kind
                   class and the shared marker belong here — that is what lets
                   one `.entity-icon.hierarchy-entity-*` rule serve the tree,
                   the Inspector header and the Bookmarks row. The row keeps its
                   own copy of the kind class for IsCssGlyphEntity and the
                   row-level rules. */
                Editor::CopyHierarchyEntityIconClassesToIcon(*row, *previewIconEl);

                Editor::ApplyHierarchyLightIconTint(*m_World, handle, *previewIconEl);

                // CSS-only rows (empties, terrain, ocean, physics, etc.) never show a
                // thumbnail, so skip the model-GUID subtree scan below. Consult the single
                // authoritative list rather than duplicating it here.
                const bool useCssEntityIcon = Editor::EntityIconIsCssOnly(*row);

                if (!useCssEntityIcon)
                {
                    // Polyhaven placeholder: show the cached thumbnail PNG as the icon.
                    const auto* phPlaceholder = m_World->GetComponent<Components::PolyhavenPlaceholder>(handle);
                    if (phPlaceholder && phPlaceholder->slug[0] != '\0')
                    {
                        std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(std::string(phPlaceholder->Slug()));
                        std::error_code ec;
                        if (std::filesystem::exists(thumbPath, ec))
                        {
                            UIManager* mgr = GetOwnerManager();
                            if (mgr)
                            {
                                std::string pathStr = PathToUtf8(thumbPath);
                                GUID thumbGuid = mgr->BackgroundImages().ResolvePath(pathStr);
                                if (!thumbGuid.IsNull())
                                {
                                    // Uploads at once when the texture is loaded, otherwise requests it;
                                    // never waits (a first open can still be cooking it).
                                    mgr->BackgroundImages().EnsureUploaded(thumbGuid);

                                    // Fit thumbnail inside the square icon area (1:1), keeping aspect ratio.
                                    BackgroundImageSource source{};
                                    source.Kind = BackgroundImageSource::SourceKind::Path;
                                    source.Value = pathStr;
                                    const float icon = std::max(1.0f, m_LastTreeIconSizePx);
                                    BackgroundSizeValue size{};
                                    size.Mode = BackgroundSizeMode::Explicit;
                                    size.SizeX = icon;
                                    size.SizeXIsPercent = false;
                                    size.SizeY = icon;
                                    size.SizeYIsPercent = false;
                                    BackgroundPositionValue pos = BackgroundPositionValue::Percent(0.0f, 50.0f);
                                    previewIconEl->AddClass("hierarchy-entity-model-thumb");
                                    previewIconEl->Style()
                                        .Set(Style::BackgroundImage, source)
                                        .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
                                        .Set(Style::BackgroundSize, size)
                                        .Set(Style::BackgroundPosition, pos)
                                        .Set(Style::BackgroundTint, uint32_t(0xFFFFFFFFu));
                                    ApplyModelThumbColorOverride(previewIconEl);
                                    previewIconEl->MarkDirty(UIElement::VisualDirty);
                                }
                            }
                        }
                    }
                    else if (row->HasClass("hierarchy-entity-sprite") &&
                             m_Context && m_Context->Assets)
                    {
                        // Sprite: show the bound albedo texture as the icon. Fall back to
                        // the CSS sprite icon (via class) when the texture can't be resolved.
                        Editor::SpriteAlbedoTexture sprite =
                            Editor::TryResolveSpriteAlbedoTexture(m_World, handle, m_Context->Assets);
                        const std::filesystem::path& spritePath = sprite.Path;
                        if (sprite.MaterialLoad.valid())
                            m_RowActivity.AwaitIconAsset(id, std::move(sprite.MaterialLoad));
                        std::error_code ec;
                        if (!spritePath.empty() && std::filesystem::exists(spritePath, ec))
                        {
                            UIManager* mgr = GetOwnerManager();
                            if (mgr)
                            {
                                const std::string pathStr = PathToUtf8(spritePath);
                                const GUID bgGuid = mgr->BackgroundImages().ResolvePath(pathStr);
                                if (!bgGuid.IsNull())
                                {
                                    // Uploads at once when the texture is loaded, otherwise requests it;
                                    // never waits (a first open can still be cooking it). The upload's
                                    // completion repaints the icon.
                                    mgr->BackgroundImages().EnsureUploaded(bgGuid);

                                    // Fit inside the square icon box while preserving the texture's
                                    // aspect ratio, left-aligned and vertically centred like other
                                    // hierarchy row icons: contain sizes from the uploaded image.
                                    BackgroundImageSource source{};
                                    source.Kind = BackgroundImageSource::SourceKind::Path;
                                    source.Value = pathStr;
                                    BackgroundSizeValue size{};
                                    size.Mode = BackgroundSizeMode::Contain;
                                    BackgroundPositionValue pos = BackgroundPositionValue::Percent(0.0f, 50.0f);
                                    previewIconEl->AddClass("hierarchy-entity-model-thumb");
                                    previewIconEl->Style()
                                        .Set(Style::BackgroundImage, source)
                                        .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
                                        .Set(Style::BackgroundSize, size)
                                        .Set(Style::BackgroundPosition, pos)
                                        .Set(Style::BackgroundTint, uint32_t(0xFFFFFFFFu));
                                    ApplyModelThumbColorOverride(previewIconEl);
                                    previewIconEl->MarkDirty(UIElement::VisualDirty);
                                }
                            }
                        }
                    }
                    else
                    {
                        // Check entity itself or its children for a model asset (submesh models
                        // have MeshRenderer on children, not the parent). A group's icon already found it.
                        const GUID modelGuid =
                            modelBelow.IsNull() ? Editor::FindModelGuidForEntityOrChildren(m_World, handle, childrenOf)
                                                : modelBelow;
                        if (!modelGuid.IsNull() &&
                            m_Context && m_Context->Thumbnails && !m_Context->UIReplayActive)
                            {
                                // Request by GUID rather than through the path form: an absolute
                                // OPFS path does not match the registry's stored key on web, so
                                // the path round-trip left the icon blank after an import.
                                const std::string engineId =
                                    ModelThumbnailHandler::GetOrRequestByGuid(
                                        modelGuid, /*listStatic*/ true);
                                Editor::ApplyTitleModelThumbnail(
                                    *previewIconEl, engineId, m_LastTreeIconSizePx);
                            }
                    }
                }

                if (!m_CurrentSearchText.empty() && m_SearchMatchIds.count(id) != 0)
                {
                    titleEl->AddClass("search-match");
                    m_SearchHighlightedElements.push_back(titleEl);
                }
                else
                {
                    titleEl->RemoveClass("search-match");
                }
            } });

    // Accept asset drags (e.g. prefab scene files) to instantiate entities.
    // Accept bookmark drags from Bookmarks panel to navigate (open scene, select entity).
    m_Tree->SetAcceptsPayload([](UI::Interaction::PayloadTypeId tid)
                              { return tid == UI::Interaction::GetPayloadTypeId<Editor::AssetPathsDragPayload>() ||
                                       tid == UI::Interaction::GetPayloadTypeId<Editor::HierarchyEntityDragPayload>() ||
                                       tid == UI::Interaction::GetPayloadTypeId<Editor::BookmarkDragPayload>() ||
                                       tid == UI::Interaction::GetPayloadTypeId<Editor::OnlineAssetDragPayload>(); });
    m_Tree->SetDragPayloadBuilder([this](TreeId dragSourceId) -> UI::Interaction::DragPayload
                                  {
        if (!m_Selection || !m_World || dragSourceId == 0)
            return {};
        // Drag the whole selection when the grabbed row is part of it; otherwise drag just that row.
        // (The tree selects on mouse-up, so the grabbed row may not be in the committed selection.)
        std::vector<UI::Interaction::ItemId> ids = m_Selection->IsSelected(dragSourceId)
                                                       ? m_Selection->GetSelection()
                                                       : std::vector<UI::Interaction::ItemId>{ dragSourceId };
        if (ids.empty())
            return {};

        // SelectionModel uses an unordered_set; preserve deterministic payload ordering.
        std::sort(ids.begin(), ids.end());

        Editor::HierarchyEntityDragPayload p;
        p.treeIds.reserve(ids.size());
        for (auto id : ids)
        {
            if (id == 0 || id == kRootId)
                continue;
            p.treeIds.push_back(static_cast<std::uint64_t>(id));
        }
        if (p.treeIds.empty())
            return {};

        // Primary item for the coalesced ghost: the grabbed row itself when it's in the payload,
        // otherwise the selection anchor, otherwise the first id.
        TreeId primaryTid = static_cast<TreeId>(p.treeIds[0]);
        if (dragSourceId != kRootId &&
            std::find(p.treeIds.begin(), p.treeIds.end(), static_cast<std::uint64_t>(dragSourceId)) != p.treeIds.end())
        {
            primaryTid = dragSourceId;
        }
        else
        {
            const TreeId anchor = static_cast<TreeId>(m_Selection->GetAnchor());
            if (anchor != 0 && anchor != kRootId && m_Selection->IsSelected(anchor))
                primaryTid = anchor;
        }

        // Display label from primary entity name (best-effort).
        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(primaryTid);
        std::string_view label;
        if (h.IsValid() && m_World->IsValid(h))
        {
            if (auto* n = m_World->GetComponent<Components::Name>(h))
                label = n->View();
        }
        std::string ghostLabel;
        if (p.treeIds.size() > 1)
            ghostLabel = std::string("Multiple items");
        else if (!label.empty())
            ghostLabel = std::string(label);
        else
            ghostLabel = std::string("Entity");
        p.displayLabel = ghostLabel;

        UI::Interaction::DragPayload out = UI::Interaction::DragPayload::Create(std::move(p));
        out.DisplayLabel = ghostLabel;
        out.GhostIconKind = UI::Interaction::DragGhostIconKind::Entity;

        // Reuse the primary row's resolved preview image so the drag ghost matches
        // the hierarchy row (camera/light/primitive icon or model thumbnail) instead
        // of always falling back to the generic entity cube.
        UIElement* previewIcon = nullptr;
        if (UIElement* row = m_Tree ? m_Tree->FindBoundRow(primaryTid) : nullptr)
            previewIcon = Editor::FindHierarchyPreviewIcon(*row);
        const BackgroundImageStyle* bg =
            previewIcon ? &previewIcon->GetResolvedStyle().Visual.BackgroundImage : nullptr;
        if (bg && bg->HasImage)
        {
            const BackgroundImageSource& source = bg->Source;
            if (source.Kind == BackgroundImageSource::SourceKind::ResourceName)
            {
                out.GhostThumbnailEngineName = "engine:" + source.Value;
            }
            else if (source.Kind == BackgroundImageSource::SourceKind::Path)
            {
                // Preserve the editor source alias; without it a project asset with the
                // same relative path wins (or resolution fails on a fresh registry).
                // File/model thumbnails stay on the normal path-resolution lane.
                out.GhostThumbnailEngineName = source.SourceAlias == "editor"
                                                   ? "editor:" + source.Value
                                                   : "file:" + source.Value;
            }
        }
        return out; });

    // Select on mouse-UP (not down): lets an entity be dragged from the Hierarchy onto an inspector
    // EntityField without the press re-selecting it and swapping the inspector mid-drag. A drag never
    // changes selection; plain clicks commit on release. Shift/Ctrl/RMB/keyboard stay immediate.
    m_Tree->SetSelectOnMouseUp(true);
    m_Tree->SetOnCanDrop([this](const UI::Interaction::DropRequest& req) -> UI::Interaction::DropFeedback
                         {
        if (!m_World)
            return {false, "No world"};

        if (const auto* assetPayload = req.payload.TryGet<Editor::AssetPathsDragPayload>())
        {
            if (!m_Context)
                return {false, "No editor context"};
            if (assetPayload->paths.empty())
                return {false, "Empty payload"};
            if (std::string refusal = Editor::DescribeRefusedDrop(assetPayload->paths); !refusal.empty())
                return {false, std::move(refusal)};
            return {true, {}};
        }

        if (const auto* bookmarkPayload = req.payload.TryGet<Editor::BookmarkDragPayload>())
        {
            if (m_OnNavigateToBookmark)
                return {true, {}};
            return {false, "No navigate callback"};
        }

        if (req.payload.Is<Editor::OnlineAssetDragPayload>())
            return {true, {}};

        const auto* entPayload = req.payload.TryGet<Editor::HierarchyEntityDragPayload>();
        if (!entPayload)
            return {false, "Wrong payload"};
        if (!m_World)
            return {false, "No world"};
        if (entPayload->treeIds.empty())
            return {false, "Empty payload"};

        // Resolve destination parent from drop hit.
        ECS::EntityHandle target{};
        if (req.hit.TargetId != 0 && req.hit.Location != UI::Interaction::DropLocation::OnEmptySpace)
        {
            target = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(req.hit.TargetId));
            if (!target.IsValid() || !m_World->IsValid(target))
                target = {};
        }

        ECS::EntityHandle destParent{};
        if (req.hit.Location == UI::Interaction::DropLocation::OnItem)
        {
            destParent = target;
        }
        else if (req.hit.Location == UI::Interaction::DropLocation::BeforeItem ||
                 req.hit.Location == UI::Interaction::DropLocation::AfterItem)
        {
            if (target.IsValid())
                destParent = Editor::GetEffectiveParent(*m_World, target); // {} means root
        }

        if (!Editor::CanAcceptAuthoredChildren(*m_World, destParent))
            return {false, "Generated - drop onto its parent instead"};

        // Cycle check: cannot parent under any of the moved entities or their descendants.
        for (std::uint64_t tid : entPayload->treeIds)
        {
            if (tid == 0 || tid == kRootId)
                continue;
            ECS::EntityHandle moved = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(tid));
            if (!moved.IsValid() || !m_World->IsValid(moved))
                continue;

            if (destParent.IsValid() && destParent == moved)
                return {false, "An entity cannot be moved into itself."};
            if (destParent.IsValid() && Editor::IsDescendantOf(*m_World, destParent, moved))
                return {false, "An entity cannot be moved into its own child."};
        }

        return {true, {}}; });
    m_Tree->SetOnPerformDrop([this](const UI::Interaction::DropRequest& req) { HandleTreeDrop(req); });

    // Icon click: toggle the entity's Enabled/Disabled state and update the row class.
    m_Tree->SetOnIconClicked([this](TreeId id, UIElement* row)
                             {
	        if (!m_World)
	            return;
	        if (id == 0 || id == kRootId)
	            return;

	        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
	        if (!handle.IsValid() || !m_World->IsValid(handle))
	            return;

	        // A selected row applies the toggle to the complete selection: each selected
	        // entity's own state, its descendants following through the hierarchy pass.
	        const bool enabled = !ECS::Entity(m_World, handle).IsEnabled();
	        Editor::CommitEntityEnabledToggle(*m_World, m_Undo, m_ChangeNotifications,
	                                          ResolveRowActionTargets(handle), enabled);

	        if (row)
	            m_RowActivity.Present(*m_World, handle, id, *row);

	        if (m_Tree)
	            m_Tree->RefreshFromProvider(); });

    // Icon state check: returns true if entity is enabled, false if disabled
    m_Tree->SetOnIconStateCheck([this](TreeId id) -> bool
                                {
	        if (!m_World)
	            return false;
	        if (id == 0 || id == kRootId)
	            return false;

	        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
	        if (!handle.IsValid() || !m_World->IsValid(handle))
	            return false;

	        // Return true if enabled (no Disabled component), false if disabled
	        return m_World->GetComponent<ECS::Disabled>(handle) == nullptr; });

    // Icon state set: sets entity to specific enabled/disabled state
    m_Tree->SetOnIconStateSet([this](TreeId id, bool enabled, UIElement* row)
                              {
	        if (!m_World)
	            return;
	        if (id == 0 || id == kRootId)
	            return;

	        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
	        if (!handle.IsValid() || !m_World->IsValid(handle))
	            return;

	        Editor::CommitEntityEnabledToggle(*m_World, m_Undo, m_ChangeNotifications,
	                                          ResolveRowActionTargets(handle), enabled);

	        if (row)
	            m_RowActivity.Present(*m_World, handle, id, *row);

	        if (m_Tree)
	            m_Tree->RefreshFromProvider(); });

    // Lock icon: toggle locked state for the entity
    m_Tree->SetOnLockClicked([this](TreeId id, UIElement* row)
                             {
        if (!m_World) return;
        if (id == 0 || id == kRootId) return;

        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
        if (!handle.IsValid() || !m_World->IsValid(handle)) return;

        if (m_LockedEntities.count(handle))
            m_LockedEntities.erase(handle);
        else
            m_LockedEntities.insert(handle);

        const bool locked = m_LockedEntities.count(handle) != 0;
        if (row)
        {
            if (locked)
                row->AddClass("entity-locked");
            else
                row->RemoveClass("entity-locked");
        } });

    // Lock state check: returns true if the entity is locked
    m_Tree->SetOnLockStateCheck([this](TreeId id) -> bool
                                {
        if (!m_World) return false;
        if (id == 0 || id == kRootId) return false;

        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
        if (!handle.IsValid() || !m_World->IsValid(handle)) return false;

        return m_LockedEntities.count(handle) != 0 ||
               (m_VcsController && m_VcsController->IsSceneLocked()); });

    // Lock state set: applied during drag-to-lock
    m_Tree->SetOnLockStateSet([this](TreeId id, bool locked, UIElement* row)
                              {
        if (!m_World) return;
        if (id == 0 || id == kRootId) return;

        ECS::EntityHandle handle = Editor::DecodeHierarchyTreeId(id);
        if (!handle.IsValid() || !m_World->IsValid(handle)) return;

        if (locked)
            m_LockedEntities.insert(handle);
        else
            m_LockedEntities.erase(handle);

        if (row)
        {
            if (locked)
                row->AddClass("entity-locked");
            else
                row->RemoveClass("entity-locked");
        } });

    // Context menu wiring (TreeView now emits RMB callbacks)
    m_ShowContextMenu = [this](TreeId id, float x, float y)
                             {
        if (!m_Window)
            return;

        if (m_VcsController && m_VcsController->ShowContextMenu(id, x, y))
            return;

        if (!m_ContextMenu)
        {
            m_ContextMenu = CreateContextMenu();
            if (m_ContextMenu)
            {
                m_ContextMenu->SetCommandHandler([this](uint32_t cmd)
                                                 {
                    if (HandleCommand(cmd))
                        return;

                    uint64_t dom = 0;
                    std::string method;
                    if (Editor::ScriptMenuRegistry::Get().TryResolveCommand(cmd, dom, method) && !method.empty())
                    {
                        try
                        {
                            auto& clr = EngineCore::GetInstance().GetScriptManager().GetCLRHost();
                            int32_t out = 0;
                            (void)clr.InvokeInDomain(dom, method.c_str(), (uint32_t)method.size(), &out);
                        }
                        catch (...)
                        {
                        }
                    } });
            }
        }

        if (!m_ContextMenu)
            return;

        // Capture context target for command handler.
        m_ContextTargetEntity = {};
        if (id != 0 && id != kRootId)
        {
            ECS::EntityHandle e = Editor::DecodeHierarchyTreeId(id);
            if (m_World && e.IsValid() && m_World->IsValid(e))
            {
                m_ContextTargetEntity = e;
            }
        }

        const uint32_t mask =
            (id == 0 || id == kRootId) ? static_cast<uint32_t>(Editor::EditorContextMenuTarget::HierarchyEmpty)
                                       : static_cast<uint32_t>(Editor::EditorContextMenuTarget::HierarchyItem);

        auto scriptItems = Editor::ScriptMenuRegistry::Get().GetContextItems(mask);

        ContextMenuBuilder builder;
        // Built-in Create actions
        builder.AddItem("Create", 0, MenuItemFlag_None, -100, EditorIcons::kPlus);
        builder.AddItem("Create/Empty Entity", kCmdCreateEmptyEntity, MenuItemFlag_None, -100, kIconEmptyEntity);
        if (mask == static_cast<uint32_t>(Editor::EditorContextMenuTarget::HierarchyItem))
        {
            builder.AddItem("Create/As Empty Parent", kCmdCreateAsEmptyParent, MenuItemFlag_None, -99, kIconEmptyEntity);
            Editor::AddHierarchyEntityEditItems(builder);

            if (m_OnAddEntitiesToBookmarks)
                builder.AddItem("Add to Bookmarks", kCmdAddToBookmarks, MenuItemFlag_None, -48, EditorIcons::kBookmark);

            // "Show Mesh Location" — only when the target entity (or one of its
            // children) references a model asset we can locate on disk.
            if (m_PingAsset && m_ContextTargetEntity.IsValid() && m_World && m_World->IsValid(m_ContextTargetEntity)
                && m_Context && m_Context->Assets)
            {
                const GUID modelGuid = Editor::FindModelGuidForEntityOrChildren(m_World, m_ContextTargetEntity);
                if (!modelGuid.IsNull())
                {
                    AssetMetadata meta;
                    if (m_Context->Assets->GetRegistry().TryGetAssetMetadata(modelGuid, meta) && !meta.Path.empty())
                    {
                        builder.AddItem("Show Mesh Location", kCmdShowMeshLocation, MenuItemFlag_None, -40, EditorIcons::kEye);
                    }
                }
            }
        }
        builder.AddItem("Create/Shape", 0, MenuItemFlag_None, -98, EditorIcons::kCube);
        builder.AddItem("Create/Shape/Cube", kCmdCreateShapeCube, MenuItemFlag_None, -98, EditorIcons::kCube);
        builder.AddItem("Create/Shape/Sphere", kCmdCreateShapeSphere, MenuItemFlag_None, -97, EditorIcons::kSphere);
        builder.AddItem("Create/Shape/Capsule", kCmdCreateShapeCapsule, MenuItemFlag_None, -96, EditorIcons::kCapsule);
        builder.AddItem("Create/Shape/Plane", kCmdCreateShapePlane, MenuItemFlag_None, -95, EditorIcons::kPlane);
        builder.AddItem("Create/Light", 0, MenuItemFlag_None, -93, EditorIcons::kLight);
        builder.AddItem("Create/Light/Directional", kCmdCreateLightDirectional, MenuItemFlag_None, -93, kIconLightDirectional);
        builder.AddItem("Create/Light/Point", kCmdCreateLightPoint, MenuItemFlag_None, -92, EditorIcons::kLight);
        builder.AddItem("Create/Light/Spot", kCmdCreateLightSpot, MenuItemFlag_None, -91, kIconLightSpot);
        builder.AddItem("Create/Light/Area", kCmdCreateLightArea, MenuItemFlag_None, -90, kIconLightArea);
        builder.AddItem("Create/Light/Ambient", kCmdCreateLightAmbient, MenuItemFlag_None, -88, kIconLightAmbient);
        builder.AddItem("Create/Terrain", 0, MenuItemFlag_None, -87, EditorIcons::kTerrain);
        builder.AddItem("Create/Terrain/Terrain (512 m)", kCmdCreateTerrain, MenuItemFlag_None, -87, EditorIcons::kTerrain);
        builder.AddItem("Create/Terrain/Terrain \xe2\x80\x94 Large (4 km)", kCmdCreateTerrainLarge, MenuItemFlag_None, -87, EditorIcons::kTerrain);
        builder.AddItem("Create/Terrain/Planet (5 km)", kCmdCreatePlanet5km, MenuItemFlag_None, -86, kIconPlanet);
        builder.AddItem("Create/Terrain/Planet (50 km)", kCmdCreatePlanet50km, MenuItemFlag_None, -86, kIconPlanet);
        builder.AddItem("Create/Camera", kCmdCreateCamera, MenuItemFlag_None, -86, kIconCamera);
        builder.AddItem("Create/Ocean", kCmdCreateOcean, MenuItemFlag_None, -85, EditorIcons::kOcean);
        builder.AddItem("Create/Sky Environment", kCmdCreateSkyEnvironment, MenuItemFlag_None, -85, kIconSkyEnvironment);
        builder.AddItem("Create/Reflection Probe", kCmdCreateReflectionProbe, MenuItemFlag_None, -84, EditorIcons::kProbe);
        builder.AddItem("Create/Post Process Volume", kCmdCreatePostProcessVolume, MenuItemFlag_None, -84, EditorIcons::kColorFilter);
        builder.AddItem("Create/DDGI Volume", kCmdCreateDDGIVolume, MenuItemFlag_None, -84, EditorIcons::kDDGIVolume);
        builder.AddItem("Create/Wind Volume", kCmdCreateWindVolume, MenuItemFlag_None, -83, EditorIcons::kWind);
        builder.AddItem("Create/Particle Emitter", kCmdCreateParticleEmitter, MenuItemFlag_None, -82, kIconParticles);

        Editor::HierarchyContextMenuContext pluginMenuCtx{};
        pluginMenuCtx.World = m_World;
        pluginMenuCtx.TargetEntity = m_ContextTargetEntity;
        pluginMenuCtx.HasTargetEntity = m_ContextTargetEntity.IsValid() && m_World && m_World->IsValid(m_ContextTargetEntity);
        pluginMenuCtx.EditorCtx = m_Context;
        Editor::EditorPluginRegistry::Get().BuildHierarchyContextMenu(builder, pluginMenuCtx);

        // Sort By (view-only ordering override for the hierarchy tree).
        {
            auto checkedIf = [](bool on) -> uint32_t {
                return on ? static_cast<uint32_t>(MenuItemFlag_Checked) : static_cast<uint32_t>(MenuItemFlag_None);
            };
            // Sort mode and direction are each exactly-one-of; the options
            // below the submenu are independent switches.
            auto oneOf = [&checkedIf](bool on) -> uint32_t {
                return checkedIf(on) | static_cast<uint32_t>(MenuItemFlag_Radio);
            };
            const bool isCustom = (m_SortMode == HierarchySortMode::Custom);
            const bool isAlpha  = (m_SortMode == HierarchySortMode::Alphabetical);
            const bool isType   = (m_SortMode == HierarchySortMode::Type);
            const bool isAsc    = (m_SortDirection == HierarchySortDirection::Ascending);
            const bool isDesc   = (m_SortDirection == HierarchySortDirection::Descending);

            builder.AddItem("Sort By",              0,                    MenuItemFlag_None,   50, EditorIcons::kSortList);
            builder.AddItem("Sort By/Custom",       kCmdSortCustom,       oneOf(isCustom), 50, EditorIcons::kPointer);
            builder.AddItem("Sort By/Alphabetical", kCmdSortAlphabetical, oneOf(isAlpha),  51, EditorIcons::kSortList);
            builder.AddItem("Sort By/Type",         kCmdSortType,         oneOf(isType),   52, EditorIcons::kTag);
            builder.AddItem("Sort By/-",            0,                    MenuItemFlag_None,   55);
            builder.AddItem("Sort By/Ascending",    kCmdSortAscending,    oneOf(isAsc),    60, EditorIcons::kArrowUp);
            builder.AddItem("Sort By/Descending",   kCmdSortDescending,   oneOf(isDesc),   61, EditorIcons::kArrowDown);
            builder.AddItem("Hierarchy Options", 0, MenuItemFlag_None, 70, EditorIcons::kSettings);
            builder.AddItem("Hierarchy Options/Show Render Layer",
                            kCmdShowRenderLayer,
                            checkedIf(m_ShowRenderLayer),
                            70,
                            EditorIcons::kEye);
            // One preference behind both panels, so the label says so rather
            // than implying the Hierarchy has its own.
            if (m_VcsController && m_VcsController->CanToggleIndicatorVisibility())
                builder.AddItem("Hierarchy Options/Show Version Control Dots",
                                kCmdShowVcsSceneDiffDots,
                                checkedIf(Editor::AreVcsSceneDiffIndicatorsVisible()),
                                71,
                                EditorIcons::kEye);
        }

        // Scene actions
        builder.AddItem("New Scene", kCmdNewScene, MenuItemFlag_None, 100, EditorIcons::kScene);
        m_ContextMenuRecentScenes.clear();
        if (m_GetRecentScenes)
        {
            m_ContextMenuRecentScenes = m_GetRecentScenes();
            if (m_ContextMenuRecentScenes.size() > kCmdLoadRecentSceneCount)
                m_ContextMenuRecentScenes.resize(kCmdLoadRecentSceneCount);
        }

        builder.AddItem("Load Recent Scene", 0, MenuItemFlag_None, 101, EditorIcons::kScene);
        if (m_ContextMenuRecentScenes.empty())
        {
            builder.AddItem("Load Recent Scene/No Recent Scenes",
                            kCmdLoadRecentSceneEmpty,
                            MenuItemFlag_Disabled,
                            101);
        }
        else
        {
            std::unordered_map<std::string, size_t> fileNameCounts;
            for (const auto& scenePath : m_ContextMenuRecentScenes)
                ++fileNameCounts[PathToNativeUtf8(scenePath.filename())];

            for (size_t i = 0; i < m_ContextMenuRecentScenes.size(); ++i)
            {
                const uint32_t cmd = kCmdLoadRecentSceneBase + static_cast<uint32_t>(i);
                builder.AddItem("Load Recent Scene/" + BuildRecentSceneMenuLabel(m_ContextMenuRecentScenes[i], fileNameCounts),
                                cmd,
                                MenuItemFlag_None,
                                101 + static_cast<int>(i),
                                EditorIcons::kScene);
            }
        }

        // Script-contributed items
        for (const auto& si : scriptItems)
        {
            if (si.commandId == 0 || si.path.empty())
                continue;
            builder.AddItem(si.path, si.commandId, MenuItemFlag_None, si.priority);
        }
        m_ContextMenu->Clear();
        if (m_ContextMenu->AddSearchField(0, "Search", "", {}))
            m_ContextMenu->AddSeparator(0);
        builder.Build(m_ContextMenu.get());
        m_ContextMenu->Show(m_Window, (int)x, (int)y); };
    m_Tree->SetOnContextMenu(m_ShowContextMenu);

    // The panel's key map: the same commands its context menu runs. Keys typed into an open
    // rename field belong to the field, even the ones it leaves unhandled.
    m_Tree->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
                                 {
                                     if (m_EntityRename.GetTitle())
                                         return;
                                     std::uint32_t command = Editor::HierarchyEntityCommandForKey(e.Key, e.Mods);
                                     if (command == 0)
                                     {
                                         // A plugin's key acts on the selection, as its menu entry does.
                                         command = Editor::EditorPluginRegistry::Get().HierarchyCommandForKey(e.Key, e.Mods);
                                         m_ContextTargetEntity = command != 0 ? FirstSelectedEntity() : m_ContextTargetEntity;
                                     }
                                     if (command != 0 && HandleCommand(command))
                                         e.Stop(); });

    if (m_Tree)
    {
        m_Tree->SetOnHorizontalBarVisibilityChanged(
            [this](bool visible) { SetHorizontalBarPresent(visible); });
        // Long entity names in a narrow panel must stay reachable, so the tree
        // measures its rows and scrolls sideways. The refresh re-runs the row
        // layout; without it nothing re-measures until an unrelated relayout.
        m_Tree->SetHorizontalScrollEnabled(true);
        // A game that spawns in Play adds rows above the ones that the user reads or renames.
        m_Tree->SetHoldsRowsInView(true);
        m_Tree->RefreshFromProvider();
    }

    AddChild(std::move(tree));

    auto navigationBar = std::make_unique<Editor::HierarchyNavigationBar>();
    m_NavigationBar = navigationBar.get();
    m_NavigationBar->SetItemSize(m_LastTreeIconSizePx);
    m_NavigationBar->SetOnItemSizeChanging([this](float px)
    {
        SetTreeIconSize(px);
        SetTreeRowHeight(DeriveEditorTreeRowHeightFromIconSize(m_LastTreeIconSizePx));
    });
    m_NavigationBar->SetOnItemSizeChanged([this](float px)
    {
        if (m_OnTreeIconSizeWheelCommit)
            m_OnTreeIconSizeWheelCommit(px);
    });

    // Search bar placement is controlled via Settings.
    auto built = BuildPanelSearchBar(
        "hierarchy-search-field",
        {},
        [this](const std::string& text)
        { ApplySearchFilter(text); },
        {{"all", "All fields"}, {"name", "Name"}, {"type", "Component type"},
         {"path", "Hierarchy path"}, {"id", "Entity ID"}},
        [this](const std::string& scope)
        {
            m_SearchFieldScope = scope;
            ApplySearchFilter(m_SearchField ? m_SearchField->GetValue() : std::string{});
        });
    m_SearchBar = built.RootPtr;
    m_SearchField = built.FieldPtr;
    if (m_SearchField)
        m_SearchField->SetTooltip("Search names, or combine filters: t:Light path:\"/World/Root\" name:Key id:42");
    navigationBar->PlaceSearchAbove(m_SearchBar);
    AddChild(std::move(built.Root));
    AddChild(std::move(navigationBar));
    EditorSearchBars::Register(m_SearchBar);
}

void HierarchyPanel::HandleTreeDrop(const UI::Interaction::DropRequest& req)
{
    if (m_Undo)
        m_Undo->CommitPendingEdit();

    if (!m_World)
        return;

    // Resolve bookmark drag to asset path so it uses the same model-aware drop logic below.
    // For online asset bookmarks (polyhaven:slug), synthesize an OnlineAssetDragPayload and
    // re-dispatch so the existing download+placeholder logic handles it.
    Editor::AssetPathsDragPayload bookmarkAsPaths;
    if (const auto* bookmarkPayload = req.payload.TryGet<Editor::BookmarkDragPayload>())
    {
        const Bookmark& b = bookmarkPayload->bookmark;
        if (b.Type == BookmarkType::Asset && m_Context && !b.Reference.empty())
        {
            if (b.Reference.rfind("polyhaven:", 0) == 0)
            {
                const std::string slug = b.Reference.substr(10);
                Editor::OnlineAssetDragPayload syntheticOnline;
                syntheticOnline.slug = slug;
                syntheticOnline.name = b.Name;
                syntheticOnline.type = "models";
                syntheticOnline.entries.push_back({slug, b.Name});

                UI::Interaction::DropRequest syntheticReq = req;
                syntheticReq.payload = UI::Interaction::DragPayload::Create(std::move(syntheticOnline));
                // Re-enter the tree's drop handler with the online payload.
                m_Tree->PerformDrop(syntheticReq);
                return;
            }

            GUID guid(b.Reference);
            if (!guid.IsNull())
            {
                auto& engine = EngineCore::GetInstance();
                AssetMetadata metadata;
                if (engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(guid, metadata) && !metadata.Path.empty())
                {
                    std::filesystem::path absPath = metadata.Path;
                    if (!absPath.is_absolute() && !m_Context->AssetsRoot.empty())
                        absPath = m_Context->AssetsRoot / absPath;
                    bookmarkAsPaths.paths.push_back(std::move(absPath));
                }
            }
        }
        if (bookmarkAsPaths.paths.empty())
        {
            // Entity/Scene or asset resolve failed: navigate to bookmark.
            if (m_OnNavigateToBookmark)
                m_OnNavigateToBookmark(b);
            return;
        }
    }

    const auto* payload = req.payload.TryGet<Editor::AssetPathsDragPayload>();
    if (!payload && !bookmarkAsPaths.paths.empty())
        payload = &bookmarkAsPaths;

    if (payload)
    {
        if (!m_Context)
            return;

        // Parent under target only when dropping onto an item.
        ECS::EntityHandle parent{};
        if (req.hit.TargetId != 0 && req.hit.Location == UI::Interaction::DropLocation::OnItem)
        {
            parent = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(req.hit.TargetId));
            if (!parent.IsValid() || !m_World->IsValid(parent))
                parent = {};
        }

        // Single texture drop: either assign to an existing mesh under the
        // cursor (fast path) or spawn a textured plane "sprite" entity with
        // the texture's aspect ratio when the drop doesn't land on a mesh.
        if (payload->paths.size() == 1 && !payload->paths[0].empty() && m_Context->Assets)
        {
            const std::filesystem::path& texPath = payload->paths[0];
            if (Editor::IsHdriPath(texPath))
            {
                ECS::EntityHandle skybox = Editor::CreateSkyboxEntityFromHdri(
                    *m_World, *m_Context->Assets, texPath);
                if (skybox.IsValid())
                {
                    NotifyWorldStructure(m_ChangeNotifications, m_World);
                    if (m_Provider)
                        m_Provider->Sync(*m_Tree);
                    m_Tree->RefreshFromProvider();
                    SelectEntity(skybox);
                }
                return;
            }

            const AssetType assetType = GetAssetTypeFromExtension(PathToNativeUtf8(texPath.extension()));
            if (assetType == AssetType::Texture)
            {
                auto& am = *m_Context->Assets;
                const bool onMesh = parent.IsValid() &&
                    m_World->GetComponent<Components::MeshRenderer>(parent) != nullptr;

                if (onMesh)
                {
                    const GUID texGuid = am.ResolveAssetGuid(texPath);
                    if (!texGuid.IsNull())
                    {
                        auto cmd = std::make_unique<Editor::TextureDropOnMeshCommand>(
                            "Assign Texture", m_World, parent, texGuid, "albedoMap", std::string(),
                            [ctx = m_Context]() { if (ctx && ctx->OnSceneDirty) ctx->OnSceneDirty(); },
                            m_ChangeNotifications);
                        if (m_Undo)
                            m_Undo->Execute(std::move(cmd));
                        else
                            cmd->Do();
                        return;
                    }
                }
                else if (m_Context->RenderServices)
                {
                    // A texture not loaded yet becomes its sprite once the load lands; the drop
                    // never waits for a cook.
                    const GUID texGuid = am.ResolveAssetGuid(texPath);
                    if (!texGuid.IsNull() && !am.IsAssetLoaded(texGuid))
                    {
                        DeferTreeTextureDrop(texPath, texGuid, parent);
                        return;
                    }
                    if (FinishTreeTextureDrop(texPath, parent))
                        return;
                }
            }

            if (assetType == AssetType::Material)
            {
                auto& am = *m_Context->Assets;
                const bool onMesh = parent.IsValid() &&
                    m_World->GetComponent<Components::MeshRenderer>(parent) != nullptr;

                if (onMesh)
                {
                    const GUID matGuid = am.ResolveAssetGuid(texPath);
                    if (!matGuid.IsNull())
                    {
                        if (!am.GetAsset(matGuid))
                            am.LoadAsset(matGuid, AssetLoadResultCallback{});

                        auto cmd = std::make_unique<Editor::MaterialDropOnMeshCommand>(
                            "Assign Material", m_World, parent, matGuid,
                            [ctx = m_Context]() { if (ctx && ctx->OnSceneDirty) ctx->OnSceneDirty(); },
                            m_ChangeNotifications);
                        if (m_Undo)
                            m_Undo->Execute(std::move(cmd));
                        else
                            cmd->Do();
                        return;
                    }
                }
            }
        }

        // If parenting, compute inverse parent scale to prevent squashing.
        Mathematics::Vector3 parentInvScale{1.0f, 1.0f, 1.0f};
        if (parent.IsValid())
        {
            if (const auto* wt = m_World->GetComponent<Components::WorldTransform>(parent))
            {
                Components::Transform tmp;
                tmp.Basis = wt->Basis;
                auto ps = tmp.GetScale();
                if (ps.x > 0.0f) parentInvScale.x = 1.0f / ps.x;
                if (ps.y > 0.0f) parentInvScale.y = 1.0f / ps.y;
                if (ps.z > 0.0f) parentInvScale.z = 1.0f / ps.z;
            }
        }

        const std::vector<UI::Interaction::ItemId> selectionBefore = GetSelectionItemIds();
        const UI::Interaction::ItemId anchorBefore = GetSelectionAnchor();
        std::vector<ECS::EntityHandle> droppedRoots;
        ECS::EntityHandle lastCreated{};
        for (const auto& absPath : payload->paths)
        {
            if (absPath.empty())
                continue;

            const std::string ext = PathToNativeUtf8(absPath.extension());
            if (GetAssetTypeFromExtension(ext) == AssetType::LensFlareDefinition && m_Context->Assets)
            {
                const GUID flareGuid = m_Context->Assets->ResolveAssetGuid(absPath);
                if (!flareGuid.IsNull())
                {
                    const ECS::EntityHandle flareEntity = Editor::MakeSceneEntity(
                        *m_World, PathToNativeUtf8(absPath.stem()), MakeIdentityTransform(), parent);
                    if (flareEntity.IsValid())
                    {
                        Components::LensFlareSource source{};
                        source.Flare.Set(flareGuid);
                        m_World->AddComponentImmediate(flareEntity, source);

                        lastCreated = flareEntity;
                        droppedRoots.push_back(flareEntity);
                    }
                }
                continue;
            }

            const bool isModel = Editor::IsPlacedModelFile(absPath);

            if (isModel && m_Context->Assets && m_Context->RenderServices && m_World)
            {
                auto& am = *m_Context->Assets;
                const GameEngine::GUID assetGuid = am.ResolveAssetGuid(absPath);
                if (!assetGuid.IsNull())
                {
                    // Async: schedule the model load; spawn entities + export
                    // materials on the load-complete UI-thread continuation,
                    // dropped if a scene opened meanwhile cleared the world.
                    // Captures are stable external pointers (Context outlives
                    // the panel; the load itself outlives any single panel
                    // rebuild). Selection-after-spawn is intentionally not
                    // wired here — entities for async drops appear unselected.
                    const EditorContext* ctx = m_Context;
                    ECS::World* world = m_World;
                    Editor::RunWhenAssetLoaded(am, assetGuid, AssetLoadPriority::High, this, world,
                        [ctx, world, assetGuid, absPath, parent, parentInvScale]()
                        {
                            if (!ctx || !world || !ctx->Assets || !ctx->RenderServices)
                                return;
                            auto& am2 = *ctx->Assets;
                            SharedPtr<Asset> asset = am2.GetAsset(assetGuid);
                            auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
                            if (!modelAsset || !modelAsset->IsLoaded())
                                return;

                            const std::string name = PathToNativeUtf8(absPath.stem());
                            auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
                                *ctx->RenderServices, *world, *modelAsset, assetGuid, name,
                                Editor::GetFbxModelEntityFactoryOptions(absPath));
                            if (!result.IsValid())
                                return;

                            Editor::ExportModelMaterials(absPath, assetGuid,
                                                         result.submeshEntities, *world, am2);
                            if (parent.IsValid() && world->IsValid(parent))
                            {
                                Parent p{};
                                p.Entity = parent;
                                world->AddComponentImmediate(result.rootEntity, p);
                                if (auto* lt = world->GetComponentForWrite<Components::Transform>(result.rootEntity))
                                {
                                    auto childScale = lt->GetScale();
                                    lt->SetScale(childScale.x * parentInvScale.x,
                                                 childScale.y * parentInvScale.y,
                                                 childScale.z * parentInvScale.z);
                                }
                            }
                            Editor::GivePlacesToNewRows(*world, std::span(&result.rootEntity, 1));

                            if (ctx->OnSceneDirty)
                                ctx->OnSceneDirty();
                        },
                        PathToNativeUtf8(absPath.filename()));
                    continue;
                }
            }

            if (GetAssetTypeFromExtension(ext) == AssetType::Prefab && m_Context->Assets)
            {
                Components::Transform at{};
                at.SetIdentity();
                at.SetScale(parentInvScale.x, parentInvScale.y, parentInvScale.z);
                const ECS::EntityHandle root = Editor::PrefabService(*m_Context->Assets).Place(*m_World, absPath, at, parent);
                if (root.IsValid())
                {
                    lastCreated = root;
                    Editor::GivePlacesToNewRows(*m_World, std::span(&root, 1));
                    droppedRoots.push_back(root);
                }
                continue;
            }

            Editor::ShowSceneViewNotice(Editor::DescribeUnplaceableFile(absPath));
        }

        if (m_Provider)
            m_Provider->Sync(*m_Tree);
        m_Tree->RefreshFromProvider();
        if (lastCreated.IsValid())
            SelectEntity(lastCreated);
        CommitDropStep(droppedRoots, selectionBefore, anchorBefore);
        return;
    }

    if (const auto* onlinePayload = req.payload.TryGet<Editor::OnlineAssetDragPayload>())
    {
        if (!m_Context || onlinePayload->slug.empty())
            return;

        // Build entries list: use entries vector if populated, otherwise single slug.
        std::vector<Editor::OnlineAssetEntry> items;
        if (!onlinePayload->entries.empty())
            items = onlinePayload->entries;
        else
            items.push_back({onlinePayload->slug, onlinePayload->name});

        if (onlinePayload->type == "hdris")
        {
            ECS::EntityHandle lastSkybox{};
            for (const auto& item : items)
            {
                const ECS::EntityHandle skybox =
                    Editor::CreateSkyboxEntityFromPolyhavenHdri(*m_World, *m_Context, item.slug, item.name,
                                                                m_ChangeNotifications);
                if (skybox.IsValid())
                    lastSkybox = skybox;
            }

            if (lastSkybox.IsValid())
            {
                NotifyWorldStructure(m_ChangeNotifications, m_World);
                if (m_Provider)
                    m_Provider->Sync(*m_Tree);
                m_Tree->RefreshFromProvider();
                SelectEntity(lastSkybox);
            }
            return;
        }

        // Determine parent entity from drop location.
        ECS::EntityHandle target{};
        if (req.hit.TargetId != 0 && req.hit.Location != UI::Interaction::DropLocation::OnEmptySpace)
        {
            target = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(req.hit.TargetId));
            if (!target.IsValid() || !m_World->IsValid(target))
                target = {};
        }

        ECS::EntityHandle dropParent{};
        if (req.hit.Location == UI::Interaction::DropLocation::OnItem)
        {
            dropParent = target;
        }
        else if (req.hit.Location == UI::Interaction::DropLocation::BeforeItem ||
                 req.hit.Location == UI::Interaction::DropLocation::AfterItem)
        {
            if (target.IsValid())
                dropParent = Editor::GetEffectiveParent(*m_World, target);
        }

        // The inverse parent world matrix is relative to the parent's position, so a child's
        // pose relative to the parent stays exact far from the origin.
        glm::mat4 parentWorldInv(1.0f);
        Mathematics::WorldPosition parentWorldPos{};
        if (dropParent.IsValid())
        {
            if (const auto* wt = m_World->GetComponent<Components::WorldTransform>(dropParent))
            {
                parentWorldInv = glm::inverse(wt->ToMatrix4x4(Mathematics::Vector3{}).GetGLM());
                parentWorldPos = wt->GetPosition();
            }
        }

        const std::filesystem::path assetsRoot = m_Context->AssetsRoot;
        ECS::EntityHandle lastCreated{};
        std::vector<ECS::EntityHandle> createdEntities;

        for (const auto& item : items)
        {
            ECS::EntityHandle createdEntity{};

            // Check project assets first, then temp cache for completed early downloads.
            std::filesystem::path mainFilePath = PolyhavenService::FindDownloadedFile(item.slug, assetsRoot);
            if (mainFilePath.empty())
            {
                std::filesystem::path cachedFile = PolyhavenService::FindCachedDownloadFile(item.slug);
                if (!cachedFile.empty())
                {
                    std::filesystem::path projectDir = assetsRoot / "Polyhaven" / item.slug;
                    mainFilePath = PolyhavenService::MoveDownloadToProject(cachedFile, cachedFile.parent_path(), projectDir);
                }
            }
            if (!mainFilePath.empty() && m_Context->Assets && m_Context->RenderServices)
            {
                const bool isModel = Editor::IsPlacedModelFile(mainFilePath);

                if (isModel)
                {
                    auto& am = *m_Context->Assets;
                    GameEngine::GUID assetGuid = am.ResolveAssetGuid(mainFilePath);
                    if (!assetGuid.IsNull())
                    {
                        SharedPtr<Asset> asset = am.GetAsset(assetGuid);
                        if (!asset)
                        {
                            DeferFileDrop(mainFilePath, assetGuid, item.name);
                            continue;
                        }
                        auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
                        if (modelAsset && modelAsset->IsLoaded())
                        {
                            auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
                                *m_Context->RenderServices, *m_World,
                                *modelAsset, assetGuid, item.name, Editor::GetFbxModelEntityFactoryOptions(mainFilePath));
                            if (result.IsValid())
                            {
                                Editor::ExportModelMaterials(mainFilePath, assetGuid, result.submeshEntities, *m_World, am);
                                createdEntity = result.rootEntity;
                                Logger::Log::Info("HierarchyPanel: dropped model '{}' (tree)", item.slug);
                                if (dropParent.IsValid())
                                {
                                    Parent p{};
                                    p.Entity = dropParent;
                                    m_World->AddComponentImmediate(createdEntity, p);
                                    if (auto* lt = m_World->GetComponentForWrite<Components::Transform>(createdEntity))
                                    {
                                        const glm::mat4 childLocal =
                                            lt->ToMatrix4x4(lt->GetPosition() - parentWorldPos).GetGLM();
                                        const glm::mat4 newLocal = parentWorldInv * childLocal;
                                        *lt = Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4(newLocal));
                                    }
                                }
                            }
                            else
                            {
                                Logger::Log::Warning("HierarchyPanel: CreateFromModel failed for '{}' (tree)", item.slug);
                            }
                        }
                    }
                    else
                    {
                        Logger::Log::Warning("HierarchyPanel: ResolveAssetGuid null for '{}' path={} (tree)",
                            item.slug, PathToNativeUtf8(mainFilePath));
                    }
                }
            }

            // Not downloaded — create a placeholder entity and start background download.
            if (!createdEntity.IsValid() && m_Context->RenderServices)
            {
                Mathematics::WorldPosition dropPos{};
                Mathematics::WorldPosition defaultCamPos{0.0, 0.0, -5.0};
                std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(item.slug);
                auto placeholderResult = PolyhavenPlaceholderFactory::Create(
                    *m_World, *m_Context->RenderServices, m_Context->Assets,
                    item.slug, onlinePayload->type, dropPos, defaultCamPos, thumbPath, dropParent);

                if (placeholderResult.entity.IsValid())
                {
                    createdEntity = placeholderResult.entity;
                    // Hide the placeholder billboard; the scene download pill is the indicator.
                    if (m_World->HasComponent<Components::MeshRenderer>(createdEntity))
                        ECS::Entity(m_World, createdEntity).SetEnabled<Components::MeshRenderer>(false);
                    if (m_Context->DownloadManager)
                    {
                        if (m_Context->DownloadManager->IsDownloadingOrCompleted(item.slug))
                            m_Context->DownloadManager->AssignPlaceholder(item.slug, createdEntity, m_World);
                        else
                            m_Context->DownloadManager->StartDownloadForPlaceholder(
                                item.slug, onlinePayload->type, assetsRoot, createdEntity, m_World);
                    }
                }
            }

            if (createdEntity.IsValid())
            {
                lastCreated = createdEntity;
                createdEntities.push_back(createdEntity);
            }
        }

        // Set sibling ordering so entities appear at the correct drop position.
        if (!createdEntities.empty())
        {
            std::vector<ECS::EntityHandle> dstList = Editor::ChildrenInHierarchyOrder(*m_World, dropParent);

            // Remove created entities from their current position in the list.
            dstList.erase(std::remove_if(dstList.begin(), dstList.end(), [&](const ECS::EntityHandle& e) {
                for (auto& c : createdEntities)
                    if (c == e) return true;
                return false;
            }), dstList.end());

            // Compute insertion index from drop location.
            std::size_t insertIndex = dstList.size();
            if (req.hit.Location == UI::Interaction::DropLocation::BeforeItem ||
                req.hit.Location == UI::Interaction::DropLocation::AfterItem)
            {
                if (target.IsValid())
                {
                    for (std::size_t i = 0; i < dstList.size(); ++i)
                    {
                        if (dstList[i] == target)
                        {
                            insertIndex = (req.hit.Location == UI::Interaction::DropLocation::AfterItem) ? (i + 1) : i;
                            break;
                        }
                    }
                }
            }

            insertIndex = std::min(insertIndex, dstList.size());
            dstList.insert(dstList.begin() + static_cast<std::ptrdiff_t>(insertIndex),
                           createdEntities.begin(), createdEntities.end());

            // Renormalize order for the destination parent.
            Editor::WriteSiblingOrder(*m_World, dstList);
        }

        NotifyWorldStructure(m_ChangeNotifications, m_World);
        if (m_Context && m_Context->OnSceneDirty)
            m_Context->OnSceneDirty();

        if (m_Provider)
            m_Provider->Sync(*m_Tree);
        m_Tree->RefreshFromProvider();

        if (lastCreated.IsValid())
            SelectEntity(lastCreated);

        return;
    }

    const auto* entPayload = req.payload.TryGet<Editor::HierarchyEntityDragPayload>();
    if (!entPayload || entPayload->treeIds.empty())
        return;

    // Resolve target and destination parent.
    ECS::EntityHandle target{};
    if (req.hit.TargetId != 0 && req.hit.Location != UI::Interaction::DropLocation::OnEmptySpace)
    {
        target = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(req.hit.TargetId));
        if (!target.IsValid() || !m_World->IsValid(target))
            target = {};
    }

    ECS::EntityHandle destParent{};
    if (req.hit.Location == UI::Interaction::DropLocation::OnItem)
    {
        destParent = target;
    }
    else if (req.hit.Location == UI::Interaction::DropLocation::BeforeItem ||
             req.hit.Location == UI::Interaction::DropLocation::AfterItem)
    {
        if (target.IsValid())
            destParent = Editor::GetEffectiveParent(*m_World, target); // {} = root
    }

    // Build moved entity list.
    std::vector<ECS::EntityHandle> moved;
    moved.reserve(entPayload->treeIds.size());
    for (std::uint64_t tid : entPayload->treeIds)
    {
        if (tid == 0 || tid == kRootId)
            continue;
        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(tid));
        if (h.IsValid() && m_World->IsValid(h))
            moved.push_back(h);
    }
    if (moved.empty())
        return;

    // Cycle guard (commit-time, too).
    for (const ECS::EntityHandle& movedEntity : moved)
    {
        if (destParent.IsValid() && destParent == movedEntity)
            return;
        if (destParent.IsValid() && Editor::IsDescendantOf(*m_World, destParent, movedEntity))
            return;
    }

    // Preserve moved ordering by current order/id.
    Editor::SortByHierarchyOrder(*m_World, moved);

    std::size_t insertIndex = Editor::kInsertAtEnd;
    if ((req.hit.Location == UI::Interaction::DropLocation::BeforeItem ||
         req.hit.Location == UI::Interaction::DropLocation::AfterItem) &&
        target.IsValid())
    {
        insertIndex = Editor::InsertIndexBesideSibling(
            *m_World, destParent, target, req.hit.Location == UI::Interaction::DropLocation::AfterItem, moved);
    }

    // Applied immediately (committed already-applied for undo); world poses are preserved.
    Editor::HierarchyMoveStates states = Editor::MoveEntitiesKeepingWorldPose(*m_World, moved, destParent, insertIndex);

    // Group the reparent and the follow-up selection change into one undo step so a single
    // Ctrl+Z restores both the hierarchy AND the selection that was active before the drag.
    // (m_LastSelectionIds still holds the pre-drag selection — the deferred-on-mouse-up tree
    // never committed a selection during the drag.)
    const std::vector<UI::Interaction::ItemId> beforeSel = m_LastSelectionIds;
    const UI::Interaction::ItemId beforeAnchor = m_LastSelectionAnchor;

    // RAII scope-exit: guarantee EndCompound runs (even if an op below throws), otherwise an
    // unbalanced compound stack would corrupt all subsequent undo/redo.
    std::shared_ptr<void> compoundScope;
    if (m_Undo)
    {
        m_Undo->BeginCompound("Reorder Entities");
        compoundScope = std::shared_ptr<void>(static_cast<void*>(nullptr),
                                              [undo = m_Undo](void*) { undo->EndCompound(); });
    }

    if (m_Undo)
    {
        auto cmd = std::make_unique<Editor::ReparentReorderEntitiesCommand>(
            "Reparent Entities",
            m_World,
            m_ChangeNotifications,
            moved,
            std::move(states));
        m_Undo->CommitAlreadyApplied(std::move(cmd),
            Editor::WorldStructureNotifier(m_ChangeNotifications, m_World));
    }
    else
        NotifyWorldStructure(m_ChangeNotifications, m_World);

    if (m_Provider)
        m_Provider->Sync(*m_Tree);
    m_Tree->RefreshFromProvider();

    // A reorder/reparent selects the moved entities — the tree defers click-selection to
    // mouse-up and a drag never commits it, so without this the drag would leave the prior
    // selection in place. Drops onto an inspector EntityField are consumed by the field and
    // never reach this handler, so that path keeps the current selection (and inspector).
    // Drive the selection through the normal changed-callback (not the undo-suppressing
    // ApplySelectionProgrammatic) so the selection change is recorded inside the compound and
    // the inspector follows the moved entity.
    std::vector<UI::Interaction::ItemId> movedIds;
    movedIds.reserve(moved.size());
    for (ECS::EntityHandle h : moved)
    {
        const TreeId tid = Editor::EncodeHierarchyTreeId(h);
        if (tid != 0 && tid != kRootId)
            movedIds.push_back(static_cast<UI::Interaction::ItemId>(tid));
    }
    if (m_Selection && !movedIds.empty())
    {
        m_LastSelectionIds = beforeSel;
        m_LastSelectionAnchor = beforeAnchor;
        m_Selection->SetSelection(movedIds, movedIds[0]);
        m_Tree->SyncSelectionVisuals();
    }
    // compoundScope's dtor calls EndCompound here, when the handler scope exits.
}

void HierarchyPanel::BeginRenameOfSelectedEntity()
{
    if (!m_World || !m_Selection || !m_Tree)
        return;
    const std::vector<UI::Interaction::ItemId> selected = m_Selection->GetSelection();
    if (selected.size() != 1)
        return;
    const TreeId id = static_cast<TreeId>(selected.front());
    if (id == 0 || id == kRootId || Editor::IsGhostTreeId(id))
        return;
    const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(id);
    if (!entity.IsValid() || !m_World->IsValid(entity))
        return;

    m_Tree->ScrollToItem(id);
    if (Label* title = m_Tree->FindBoundRowTitle(id))
        m_EntityRename.Begin(title, m_Tree, *m_World, entity, m_Undo, m_ChangeNotifications);
}

void HierarchyPanel::DeleteSelectedEntities()
{
    if (!m_World || !m_Selection)
        return;

    std::vector<ECS::EntityHandle> selected;
    for (const UI::Interaction::ItemId id : m_Selection->GetSelection())
    {
        const TreeId tid = static_cast<TreeId>(id);
        if (tid != 0 && tid != kRootId)
            selected.push_back(Editor::DecodeHierarchyTreeId(tid));
    }
    // Delete, deselect and (on undo) reselect as one undo step: a single Ctrl+Z brings the
    // entities back and restores the selection, and redo deletes and deselects again.
    // ApplySelection records no selection undo of its own and tells the listeners the whole
    // selection, and the deferred Refresh the delete's structure notification posts is guarded the
    // same way, so no stray HierarchySelectionCommand lands on top.
    const std::vector<UI::Interaction::ItemId> selectionBefore = m_Selection->GetSelection();
    const UI::Interaction::ItemId anchorBefore = m_Selection->GetAnchor();
    auto onDeleted = [this]() { ApplySelection({}, 0); };
    auto onRevived = [this, selectionBefore, anchorBefore]() { ApplySelection(selectionBefore, anchorBefore); };
    Editor::DeleteHierarchySelection(*m_World, m_Undo, m_ChangeNotifications, selected, std::move(onDeleted),
                                     std::move(onRevived));
}

std::vector<ECS::EntityHandle> HierarchyPanel::ContextTargetEntities() const
{
    std::vector<ECS::EntityHandle> targets{m_ContextTargetEntity};
    if (!m_Selection || !m_World)
        return targets;
    const auto selected = m_Selection->GetSelection();
    if (std::find(selected.begin(), selected.end(), Editor::EncodeHierarchyTreeId(m_ContextTargetEntity)) ==
        selected.end())
        return targets;
    targets.clear();
    for (const auto id : selected)
    {
        const TreeId treeId = static_cast<TreeId>(id);
        const ECS::EntityHandle entity = treeId == kRootId ? ECS::EntityHandle{} : Editor::DecodeHierarchyTreeId(treeId);
        if (entity.IsValid() && m_World->IsValid(entity))
            targets.push_back(entity);
    }
    return targets;
}

ECS::EntityHandle HierarchyPanel::FirstSelectedEntity() const
{
    if (!m_Selection || !m_World)
        return {};
    for (const auto id : m_Selection->GetSelection())
    {
        const TreeId treeId = static_cast<TreeId>(id);
        const ECS::EntityHandle entity = treeId == kRootId ? ECS::EntityHandle{} : Editor::DecodeHierarchyTreeId(treeId);
        if (entity.IsValid() && m_World->IsValid(entity))
            return entity;
    }
    return {};
}

void HierarchyPanel::DuplicateSelectedEntities()
{
    if (m_Undo)
        m_Undo->CommitPendingEdit();

    if (!m_World || !m_Selection)
        return;

    // Gather selected root entities (skip those whose parent is also selected).
    const auto selectedIds = m_Selection->GetSelection();
    if (selectedIds.empty())
        return;

    std::vector<ECS::EntityHandle> roots;
    for (auto sid : selectedIds)
    {
        const TreeId tid = static_cast<TreeId>(sid);
        if (tid == 0 || tid == kRootId)
            continue;
        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(tid);
        if (!h.IsValid() || !m_World->IsValid(h))
            continue;
        roots.push_back(h);
    }
    if (roots.empty())
        return;

    const Editor::EntityDuplicateResult duplicate = Editor::DuplicateEntitySubtreeRoots(*m_World, roots);
    std::vector<ECS::EntityHandle> newRoots = duplicate.NewRoots;

    if (m_Undo && !newRoots.empty())
    {
        // NewRoots only lists the duplicated top roots; the command must own the
        // clones' full subtrees so undo removes every cloned entity.
        std::vector<ECS::EntityHandle> clones;
        clones.reserve(newRoots.size() * 4);
        for (const auto& nr : newRoots)
        {
            auto subtree = Editor::DeleteEntitiesCommand::CollectSubtree(*m_World, nr);
            clones.insert(clones.end(), subtree.begin(), subtree.end());
        }

        // Redo re-selects the clones; Undo restores the pre-duplicate selection —
        // both as part of THIS undo entry, mirroring the delete path. ApplySelection
        // records no selection undo of its own, so no stray HierarchySelectionCommand
        // lands on top, and it tells the listeners the whole selection.
        std::vector<UI::Interaction::ItemId> selectionBefore = m_Selection->GetSelection();
        UI::Interaction::ItemId anchorBefore = m_Selection->GetAnchor();
        std::vector<UI::Interaction::ItemId> cloneIds;
        cloneIds.reserve(newRoots.size());
        for (const auto& nr : newRoots)
            cloneIds.push_back(Editor::EncodeHierarchyTreeId(nr));

        auto onClonesRestored = [this, cloneIds]() { ApplySelection(cloneIds, cloneIds.front()); };
        auto onClonesRemoved = [this, selectionBefore, anchorBefore]()
        { ApplySelection(selectionBefore, anchorBefore); };

        const std::string undoName = (newRoots.size() > 1) ? "Duplicate Entities" : "Duplicate Entity";
        m_Undo->CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
            undoName, Editor::NewEntitiesKind::Duplicated, m_World, m_ChangeNotifications, std::move(clones),
            std::move(onClonesRestored), std::move(onClonesRemoved)),
            Editor::WorldStructureNotifier(m_ChangeNotifications, m_World));
    }
    else
        NotifyWorldStructure(m_ChangeNotifications, m_World);

    if (newRoots.empty())
        return;

    this->PostSafeAction([this, newRoots = std::move(newRoots)]()
                         {
                             if (!m_World || !m_Selection)
                                 return;

                             std::vector<UI::Interaction::ItemId> newIds;
                             std::vector<ECS::EntityHandle> validRoots;
                             newIds.reserve(newRoots.size());
                             validRoots.reserve(newRoots.size());
                             for (const auto& nr : newRoots)
                             {
                                 if (nr.IsValid() && m_World->IsValid(nr))
                                 {
                                     newIds.push_back(Editor::EncodeHierarchyTreeId(nr));
                                     validRoots.push_back(nr);
                                 }
                             }
                             if (newIds.empty())
                                 return;

                             m_SuppressSelectionUndo = true;
                             m_Selection->SetSelection(newIds, newIds.front());
                             m_LastSelectionIds = m_Selection->GetSelection();
                             m_LastSelectionAnchor = m_Selection->GetAnchor();
                             m_SuppressSelectionUndo = false;

                             if (m_Tree)
                                 m_Tree->RefreshFromProvider();

                             if (validRoots.size() > 1)
                             {
                                 if (m_OnSelectEntities)
                                     m_OnSelectEntities(validRoots);
                             }
                             else if (m_OnSelectEntity)
                             {
                                 m_OnSelectEntity(validRoots.front());
                             } });
}

bool HierarchyPanel::HandleCommand(std::uint32_t cmd)
{
    if (m_Undo)
        m_Undo->CommitPendingEdit();

    if (IsLoadRecentSceneCommand(cmd))
    {
        const size_t index = static_cast<size_t>(cmd - kCmdLoadRecentSceneBase);
        if (index < m_ContextMenuRecentScenes.size() && m_OnOpenRecentScene)
            m_OnOpenRecentScene(m_ContextMenuRecentScenes[index]);
        return true;
    }
    if (cmd == kCmdLoadRecentSceneEmpty)
        return true;

    if (!m_World)
        return false;

    enum class PhysicsSpawn : uint8_t
    {
        None = 0,
        DynamicBox,
        DynamicSphere,
        DynamicCapsule,
        StaticPlaneBox,
    };

    auto scheduleSelectCreatedEntity = [this](ECS::EntityHandle entity)
    {
        if (!entity.IsValid())
            return;
        this->PostSafeAction([this, entity]()
                             {
                                 if (!m_World || !m_World->IsValid(entity))
                                     return;

                                 if (m_Selection)
                                 {
                                     m_SuppressSelectionUndo = true;
                                     m_Selection->SetSingle(Editor::EncodeHierarchyTreeId(entity));
                                     m_LastSelectionIds = m_Selection->GetSelection();
                                     m_LastSelectionAnchor = m_Selection->GetAnchor();
                                     m_SuppressSelectionUndo = false;
                                 }

                                 if (m_Tree)
                                     m_Tree->RefreshFromProvider();

                                 if (m_OnSelectEntity)
                                     m_OnSelectEntity(entity);

                                 if (m_OnEntityCreated)
                                     m_OnEntityCreated(entity); });
    };

    auto createEntity = [&](const std::string& undoName,
                            const std::string& displayName,
                            bool withRenderer,
                            uint32_t meshId,
                            bool withCamera,
                            bool withLight,
                            Components::LightType lightType,
                            PhysicsSpawn physics)
    {
        ECS::World* world = m_World;
        if (!world)
            return;

        const bool hasParent = m_ContextTargetEntity.IsValid() && world->IsValid(m_ContextTargetEntity);
        Parent parentComp{};
        if (hasParent)
            parentComp.Entity = m_ContextTargetEntity;

        Transform xf = MakeIdentityTransform();
        if (withLight && lightType == Components::LightType::Directional)
        {
            xf = Transform::FromTRS(
                Mathematics::WorldPosition{},
                Components::QuaternionFromEulerXYZDegrees(
                    Components::kDefaultDirectionalLightEulerXDeg,
                    Components::kDefaultDirectionalLightEulerYDeg,
                    Components::kDefaultDirectionalLightEulerZDeg),
                Mathematics::Vector3{1.0f, 1.0f, 1.0f});
        }
        const Name nm = MakeName(displayName);
        const ECS::EntityHandle h = Editor::MakeSceneEntity(*world, displayName, xf, parentComp.Entity);
        if (!h.IsValid())
            return;

        MeshRenderer mr{};
        if (withRenderer)
        {
            mr.meshId = meshId;
            mr.RenderLayers = Rendering::RenderLayerMask::Default();

            // Resolve primitive GUID once (single source of truth — adding
            // a 5th primitive ID requires updating only this switch).
            GUID meshGuid;
            switch (meshId)
            {
            case 1u:
                meshGuid = Engine::Renderer::PrimitiveGenerator::CubeGuid();
                break;
            case 2u:
                meshGuid = Engine::Renderer::PrimitiveGenerator::SphereGuid();
                break;
            case 3u:
                meshGuid = Engine::Renderer::PrimitiveGenerator::CapsuleGuid();
                break;
            case 4u:
                meshGuid = Engine::Renderer::PrimitiveGenerator::PlaneGuid();
                break;
            default:
                meshGuid = GUID::Null();
                break;
            }

            if (m_Context && m_Context->RenderServices && !meshGuid.IsNull())
            {
                auto matGuid = Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid();
                mr = Engine::Renderer::PrimitiveGenerator::MakePrimitiveMeshRenderer(
                    m_Context->RenderServices, meshGuid, matGuid);
            }

            world->AddComponentImmediate(h, mr);

            // Primitives carry their own LocalBounds so spatial queries
            // (picking, culling, AI LOS) see real bounds rather than
            // per-system fallback rules. Matches BuiltInSceneSchemas.
            if (Engine::Renderer::PrimitiveGenerator::IsPrimitive(meshGuid))
            {
                world->AddComponentImmediate(h,
                                             Engine::Renderer::PrimitiveGenerator::MakePrimitiveLocalBounds(
                                                 m_Context ? m_Context->RenderServices : nullptr, meshGuid));
            }
        }

        Components::Camera cam{};
        if (withCamera)
        {
            world->AddComponentImmediate(h, cam);
        }

        Components::Light light{};
        if (withLight)
        {
            light.Type = lightType;
            // Physical, realistic defaults per light type (Area/Ambient/Volume have no physical unit,
            // so they stay Unitless).
            if (light.Type == Components::LightType::Directional)
            {
                light = Editor::MakeDefaultDirectionalLight();
            }
            else if (light.Type == Components::LightType::Point)
            {
                light.Intensity = 1500.0f;                       // a bright household bulb (~1500 lm)
                light.IntensityUnit = Components::LightUnit::Lumen;
                light.Range = 10.0f;
            }
            else if (light.Type == Components::LightType::Spot)
            {
                light.Intensity = 3000.0f;                       // a bright downlight/spot (~3000 lm)
                light.IntensityUnit = Components::LightUnit::Lumen;
                light.Range = 12.0f;
                light.InnerAngle = 0.35f;
                light.OuterAngle = 0.6f;
            }
            else if (light.Type == Components::LightType::Ambient)
            {
                light.Intensity = 0.020f;
            }
            else if (light.Type == Components::LightType::Area)
            {
                light.Intensity = 40.0f;
                light.Range = 12.0f;
                light.AreaShape = Components::AreaLightShape::Rectangle;
                light.AreaWidth = 2.0f;
                light.AreaHeight = 2.0f;
                light.AreaRadius = 1.0f;
                light.Decay = 2.0f;
            }
            else if (light.Type == Components::LightType::Volume)
            {
                light.Intensity = 8.0f;
                light.Range = 8.0f;
                light.Decay = 2.0f;
            }
            world->AddComponentImmediate(h, light);
        }

        // Optional default physics components for primitive shapes.
        bool withPhysicsBody = false;
        bool withPhysicsCollider = false;
        bool withBoxShape = false;
        bool withSphereShape = false;
        bool withCapsuleShape = false;
        Components::PhysicsBody body{};
        Components::PhysicsCollider col{};
        Components::BoxColliderShape box{};
        Components::SphereColliderShape sphere{};
        Components::CapsuleColliderShape capsule{};

        if (physics != PhysicsSpawn::None)
        {
            withPhysicsBody = true;
            withPhysicsCollider = true;

            // Defaults.
            body.motionType = Physics::MotionType::Dynamic;
            col.layer = Physics::Layers::Dynamic;

            if (physics == PhysicsSpawn::StaticPlaneBox)
            {
                body.motionType = Physics::MotionType::Static;
                col.layer = Physics::Layers::Static;
                withBoxShape = true;
                // Match the visual plane (unit quad) with a thin box so transform scale works.
                box.halfExtentsX = 0.5f;
                box.halfExtentsY = 0.05f;
                box.halfExtentsZ = 0.5f;
            }
            else if (physics == PhysicsSpawn::DynamicBox)
            {
                withBoxShape = true;
                box.halfExtentsX = 0.5f;
                box.halfExtentsY = 0.5f;
                box.halfExtentsZ = 0.5f;
            }
            else if (physics == PhysicsSpawn::DynamicSphere)
            {
                withSphereShape = true;
                sphere.radius = 0.5f;
            }
            else if (physics == PhysicsSpawn::DynamicCapsule)
            {
                withCapsuleShape = true;
                capsule.radius = 0.5f;
                capsule.halfHeight = 0.5f;
                capsule.axis = 1; // Y
            }

            world->AddComponentImmediate(h, body);
            world->AddComponentImmediate(h, col);
            if (withBoxShape)
                world->AddComponentImmediate(h, box);
            if (withSphereShape)
                world->AddComponentImmediate(h, sphere);
            if (withCapsuleShape)
                world->AddComponentImmediate(h, capsule);
        }

        if (m_Undo)
        {
            auto cmdObj = std::make_unique<CreateEntityCommand>(
                undoName,
                world,
                m_ChangeNotifications,
                h,
                xf,
                nm,
                hasParent,
                parentComp,
                withRenderer,
                mr,
                withCamera,
                cam,
                withLight,
                light,
                withPhysicsBody,
                body,
                withPhysicsCollider,
                col,
                withBoxShape,
                box,
                withSphereShape,
                sphere,
                withCapsuleShape,
                capsule,
                *world->GetComponent<Components::HierarchyOrder>(h));
            m_Undo->CommitAlreadyApplied(std::move(cmdObj),
                Editor::WorldStructureNotifier(m_ChangeNotifications, world));
        }
        else
            NotifyWorldStructure(m_ChangeNotifications, world);

        // Select after the structure notification refresh has run. Doing this
        // synchronously from key/native-menu command callbacks can re-enter
        // TreeView/SceneView selection wiring while the hierarchy is rebuilding.
        if (hasParent && m_Tree)
        {
            m_Tree->SetExpanded(Editor::EncodeHierarchyTreeId(m_ContextTargetEntity), true);
        }

        scheduleSelectCreatedEntity(h);
    };

    auto tryHandlePluginCommand = [&]() -> bool
    {
        Editor::HierarchyCommandContext pluginCtx{};
        pluginCtx.World = m_World;
        pluginCtx.TargetEntity = m_ContextTargetEntity;
        pluginCtx.HasTargetEntity = m_ContextTargetEntity.IsValid() && m_World && m_World->IsValid(m_ContextTargetEntity);
        if (pluginCtx.HasTargetEntity)
        {
            pluginCtx.TargetEntities = ContextTargetEntities();
            pluginCtx.EditWindows = m_EditWindows.ScopeFor(m_World, m_ContextTargetEntity);
        }
        pluginCtx.EditorCtx = m_Context;
        pluginCtx.ChangeNotifications = m_ChangeNotifications;
        pluginCtx.Undo = m_Undo;
        pluginCtx.DialogHost = this;
        pluginCtx.SelectEntity = [this](ECS::EntityHandle entity)
        {
            if (m_OnSelectEntity)
                m_OnSelectEntity(entity);
        };
        pluginCtx.NotifyEntityCreated = [this](ECS::EntityHandle entity)
        {
            if (m_OnEntityCreated)
                m_OnEntityCreated(entity);
        };
        pluginCtx.NotifyWorldStructureChanged = [this]()
        {
            NotifyWorldStructure(m_ChangeNotifications, m_World);
            if (m_Context && m_Context->OnSceneDirty)
                m_Context->OnSceneDirty();
        };
        pluginCtx.PingAsset = m_PingAsset;
        return Editor::EditorPluginRegistry::Get().HandleHierarchyCommand(cmd, pluginCtx);
    };

    auto createAsEmptyParent = [&]()
    {
        ECS::World* world = m_World;
        if (!world)
            return;
        if (!m_ContextTargetEntity.IsValid() || !world->IsValid(m_ContextTargetEntity))
            return;

        Editor::EmptyParentResult created =
            Editor::CreateEmptyParent(*world, m_ChangeNotifications, ContextTargetEntities(), MakeName("Empty Parent"));
        if (!created.NewParent.IsValid())
        {
            Logger::Log::Warning("[Hierarchy] Create Empty Parent: a generated entity takes no authored children; select entities outside it");
            return;
        }
        if (m_Undo)
            m_Undo->CommitAlreadyApplied(std::move(created.Command),
                Editor::WorldStructureNotifier(m_ChangeNotifications, world));
        else
            NotifyWorldStructure(m_ChangeNotifications, world);

        // Select after the hierarchy refresh posted by the structure notification.
        if (m_Tree)
        {
            const ECS::EntityHandle placedUnder = Editor::GetEffectiveParent(*world, created.NewParent);
            if (placedUnder.IsValid())
                m_Tree->SetExpanded(Editor::EncodeHierarchyTreeId(placedUnder), true);
            m_Tree->SetExpanded(Editor::EncodeHierarchyTreeId(created.NewParent), true);
        }

        scheduleSelectCreatedEntity(created.NewParent);
    };

    auto createParticleEmitter = [&]()
    {
        ECS::World* world = m_World;
        if (!world)
            return;

        const bool hasParent = m_ContextTargetEntity.IsValid() && world->IsValid(m_ContextTargetEntity);
        Parent parentComp{};
        if (hasParent)
            parentComp.Entity = m_ContextTargetEntity;

        const bool is2D = m_Context && m_Context->IsSceneView2D && m_Context->IsSceneView2D();
        Transform xf = MakeIdentityTransform();
        const Name nm = MakeName("Particle Emitter");
        const Components::ParticleEmitter3D emitter =
            is2D ? Components::MakeParticleEmitter2DDefaults() : Components::ParticleEmitter3D{};
        const ECS::EntityHandle h = Editor::MakeSceneEntity(*world, nm.View(), xf, parentComp.Entity);
        if (!h.IsValid())
            return;
        world->AddComponentImmediate(h, emitter);
        const Components::HierarchyOrder hierarchyOrder = *world->GetComponent<Components::HierarchyOrder>(h);

        if (m_Undo)
        {
            auto cmdObj = std::make_unique<CreateParticleEmitterEntityCommand>(
                "Create Particle Emitter",
                world,
                m_ChangeNotifications,
                h,
                xf,
                nm,
                hasParent,
                parentComp,
                emitter,
                hierarchyOrder);
            m_Undo->CommitAlreadyApplied(std::move(cmdObj),
                Editor::WorldStructureNotifier(m_ChangeNotifications, world));
        }
        else
            NotifyWorldStructure(m_ChangeNotifications, world);

        if (hasParent && m_Tree)
            m_Tree->SetExpanded(Editor::EncodeHierarchyTreeId(m_ContextTargetEntity), true);

        scheduleSelectCreatedEntity(h);
    };

    auto createReflectionProbe = [&]()
    {
        ECS::World* world = m_World;
        if (!world)
            return;

        const bool hasParent = m_ContextTargetEntity.IsValid() && world->IsValid(m_ContextTargetEntity);
        Parent parentComp{};
        if (hasParent)
            parentComp.Entity = m_ContextTargetEntity;

        Transform xf = Transform::FromTRS(
            Mathematics::WorldPosition{},
            Mathematics::Quaternion{},
            Mathematics::Vector3{100.0f, 100.0f, 100.0f});
        const Name nm = MakeName("Reflection Probe");
        Components::ReflectionProbe probe{};
        const ECS::EntityHandle h = Editor::MakeSceneEntity(*world, nm.View(), xf, parentComp.Entity);
        if (!h.IsValid())
            return;
        world->AddComponentImmediate(h, probe);
        const Components::HierarchyOrder hierarchyOrder = *world->GetComponent<Components::HierarchyOrder>(h);

        if (m_Undo)
        {
            auto cmdObj = std::make_unique<CreateReflectionProbeEntityCommand>(
                "Create Reflection Probe",
                world,
                m_ChangeNotifications,
                h,
                xf,
                nm,
                hasParent,
                parentComp,
                probe,
                hierarchyOrder);
            m_Undo->CommitAlreadyApplied(std::move(cmdObj),
                Editor::WorldStructureNotifier(m_ChangeNotifications, world));
        }
        else
            NotifyWorldStructure(m_ChangeNotifications, world);

        if (hasParent && m_Tree)
            m_Tree->SetExpanded(Editor::EncodeHierarchyTreeId(m_ContextTargetEntity), true);

        scheduleSelectCreatedEntity(h);
    };

    switch (cmd)
    {
    case kCmdCreateEmptyEntity:
        createEntity("Create Empty Entity", std::string(Editor::kEmptyEntityName), /*withRenderer*/ false, 0u, /*withCamera*/ false, /*withLight*/ false, Components::LightType::Directional, PhysicsSpawn::None);
        return true;
    case kCmdCreateAsEmptyParent:
        createAsEmptyParent();
        return true;
    case kCmdCreateShapeCube:
        createEntity("Create Cube", "Cube", /*withRenderer*/ true, 1u, /*withCamera*/ false, /*withLight*/ false, Components::LightType::Directional, PhysicsSpawn::DynamicBox);
        return true;
    case kCmdCreateShapeSphere:
        createEntity("Create Sphere", "Sphere", /*withRenderer*/ true, 2u, /*withCamera*/ false, /*withLight*/ false, Components::LightType::Directional, PhysicsSpawn::DynamicSphere);
        return true;
    case kCmdCreateShapeCapsule:
        createEntity("Create Capsule", "Capsule", /*withRenderer*/ true, 3u, /*withCamera*/ false, /*withLight*/ false, Components::LightType::Directional, PhysicsSpawn::DynamicCapsule);
        return true;
    case kCmdCreateShapePlane:
        createEntity("Create Plane", "Plane", /*withRenderer*/ true, 4u, /*withCamera*/ false, /*withLight*/ false, Components::LightType::Directional, PhysicsSpawn::StaticPlaneBox);
        return true;
    case kCmdCreateCamera:
        createEntity("Create Camera", "Camera", /*withRenderer*/ false, 0u, /*withCamera*/ true, /*withLight*/ false, Components::LightType::Directional, PhysicsSpawn::None);
        return true;
    case kCmdCreateLightDirectional:
        createEntity("Create Directional Light", "Directional Light", /*withRenderer*/ false, 0u, /*withCamera*/ false, /*withLight*/ true, Components::LightType::Directional, PhysicsSpawn::None);
        return true;
    case kCmdCreateLightPoint:
        createEntity("Create Point Light", "Point Light", /*withRenderer*/ false, 0u, /*withCamera*/ false, /*withLight*/ true, Components::LightType::Point, PhysicsSpawn::None);
        return true;
    case kCmdCreateLightSpot:
        createEntity("Create Spot Light", "Spot Light", /*withRenderer*/ false, 0u, /*withCamera*/ false, /*withLight*/ true, Components::LightType::Spot, PhysicsSpawn::None);
        return true;
    case kCmdCreateLightArea:
        createEntity("Create Area Light", "Area Light", /*withRenderer*/ false, 0u, /*withCamera*/ false, /*withLight*/ true, Components::LightType::Area, PhysicsSpawn::None);
        return true;
    case kCmdCreateLightAmbient:
        createEntity("Create Ambient Light", "Ambient Light", /*withRenderer*/ false, 0u, /*withCamera*/ false, /*withLight*/ true, Components::LightType::Ambient, PhysicsSpawn::None);
        return true;
    case kCmdCreateOcean:
    {
        ECS::World* world = m_World;
        if (!world)
            return true;

        const ECS::EntityHandle h = Editor::MakeSceneEntity(*world, "Ocean", MakeIdentityTransform());
        if (!h.IsValid())
            return true;

        world->AddComponentImmediate(h, Components::OceanSurface{});
        world->AddComponentImmediate(h, Components::OceanWaveSpectrum{});

        if (m_Selection)
            m_Selection->SetSingle(Editor::EncodeHierarchyTreeId(h));

        NotifyWorldStructure(m_ChangeNotifications, world);

        if (m_OnSelectEntity)
            m_OnSelectEntity(h);
        if (m_OnEntityCreated)
            m_OnEntityCreated(h);

        return true;
    }
    case kCmdCreateSkyEnvironment:
    {
        if (!m_World)
            return true;

        const ECS::EntityHandle h = Editor::CreateSkyEnvironmentEntity(*m_World, m_Undo, m_ChangeNotifications);
        scheduleSelectCreatedEntity(h);
        return true;
    }
    case kCmdCreateTerrain:
    case kCmdCreateTerrainLarge:
    case kCmdCreatePlanet5km:
    case kCmdCreatePlanet50km:
    {
        if (!m_World)
            return true;

        const CBTTerrainECS::TerrainPreset preset =
            (cmd == kCmdCreateTerrainLarge) ? CBTTerrainECS::TerrainPreset::LargePlanar :
            (cmd == kCmdCreatePlanet5km)    ? CBTTerrainECS::TerrainPreset::Planet5km :
            (cmd == kCmdCreatePlanet50km)   ? CBTTerrainECS::TerrainPreset::Planet50km :
                                              CBTTerrainECS::TerrainPreset::SmallPlanar;
        const ECS::EntityHandle h = Editor::CreateTerrainEntity(*m_World, m_Undo, m_ChangeNotifications, preset);
        NotifyWorldStructure(m_ChangeNotifications, m_World);
        scheduleSelectCreatedEntity(h);
        return true;
    }
    case kCmdCreateDDGIVolume:
    {
        ECS::World* world = m_World;
        if (!world)
            return true;

        // Sized by its transform (DDGIVolume.h), and a unit cube would be a
        // 1 m probe grid — too small to light anything on first placement.
        // Spawn at 10 m per side so a fresh volume covers a room-sized space
        // and is immediately visible in the scene view; the scale gizmo takes
        // it from there.
        constexpr float kDefaultVolumeSize = 10.0f;
        const ECS::EntityHandle h = Editor::MakeSceneEntity(
            *world, "DDGI Volume",
            Transform::FromTRS(Mathematics::WorldPosition{}, Quaternion{},
                               Vector3{kDefaultVolumeSize, kDefaultVolumeSize, kDefaultVolumeSize}));
        if (!h.IsValid())
            return true;
        world->AddComponentImmediate(h, Components::DDGIVolume{});

        if (m_Selection)
            m_Selection->SetSingle(Editor::EncodeHierarchyTreeId(h));

        NotifyWorldStructure(m_ChangeNotifications, world);

        if (m_OnSelectEntity)
            m_OnSelectEntity(h);
        if (m_OnEntityCreated)
            m_OnEntityCreated(h);

        return true;
    }
    case kCmdCreatePostProcessVolume:
    {
        ECS::World* world = m_World;
        if (!world)
            return true;

        const ECS::EntityHandle h = Editor::MakeSceneEntity(*world, "Post Process Volume", MakeIdentityTransform());
        if (!h.IsValid())
            return true;

        world->AddComponentImmediate(h, Components::PostProcessVolume{});

        if (m_Selection)
            m_Selection->SetSingle(Editor::EncodeHierarchyTreeId(h));

        NotifyWorldStructure(m_ChangeNotifications, world);

        if (m_OnSelectEntity)
            m_OnSelectEntity(h);
        if (m_OnEntityCreated)
            m_OnEntityCreated(h);

        return true;
    }
    case kCmdCreateWindVolume:
    {
        ECS::World* world = m_World;
        if (!world)
            return true;

        const ECS::EntityHandle h = Editor::MakeSceneEntity(*world, "Wind Volume", MakeIdentityTransform());
        if (!h.IsValid())
            return true;

        world->AddComponentImmediate(h, Components::WindVolume{});

        if (m_Selection)
            m_Selection->SetSingle(Editor::EncodeHierarchyTreeId(h));

        NotifyWorldStructure(m_ChangeNotifications, world);

        if (m_OnSelectEntity)
            m_OnSelectEntity(h);
        if (m_OnEntityCreated)
            m_OnEntityCreated(h);

        return true;
    }
    case kCmdCreateReflectionProbe:
        createReflectionProbe();
        return true;
    case kCmdCreateParticleEmitter:
        createParticleEmitter();
        return true;
    case kCmdNewScene:
        if (m_OnNewScene)
            m_OnNewScene();
        return true;
    case Editor::kHierarchyCmdDuplicate:
        DuplicateSelectedEntities();
        return true;
    case Editor::kHierarchyCmdDelete:
        DeleteSelectedEntities();
        return true;
    case Editor::kHierarchyCmdRename:
        BeginRenameOfSelectedEntity();
        return true;
    case kCmdSortCustom:
        m_SortMode = HierarchySortMode::Custom;
        ApplySortSettings();
        return true;
    case kCmdSortAlphabetical:
        m_SortMode = HierarchySortMode::Alphabetical;
        ApplySortSettings();
        return true;
    case kCmdSortType:
        m_SortMode = HierarchySortMode::Type;
        ApplySortSettings();
        return true;
    case kCmdSortAscending:
        m_SortDirection = HierarchySortDirection::Ascending;
        ApplySortSettings();
        return true;
    case kCmdSortDescending:
        m_SortDirection = HierarchySortDirection::Descending;
        ApplySortSettings();
        return true;
    case kCmdShowVcsSceneDiffDots:
        if (m_VcsController)
            m_VcsController->ToggleIndicatorVisibility();
        return true;
    case kCmdShowRenderLayer:
        m_ShowRenderLayer = !m_ShowRenderLayer;
        ApplyRenderLayerVisibility();
        return true;
    case kCmdShowMeshLocation:
    {
        if (!m_ContextTargetEntity.IsValid() || !m_World->IsValid(m_ContextTargetEntity))
            return true;
        if (!m_Context || !m_Context->Assets || !m_PingAsset)
            return true;
        const GUID modelGuid = Editor::FindModelGuidForEntityOrChildren(m_World, m_ContextTargetEntity);
        if (modelGuid.IsNull())
            return true;
        AssetMetadata meta;
        if (!m_Context->Assets->GetRegistry().TryGetAssetMetadata(modelGuid, meta) || meta.Path.empty())
            return true;
        m_PingAsset(meta.Path);
        return true;
    }
    case kCmdAddToBookmarks:
    {
        if (!m_OnAddEntitiesToBookmarks || !m_World)
            return true;
        std::vector<ECS::EntityHandle> entities;
        if (m_Selection)
        {
            for (auto id : m_Selection->GetSelection())
            {
                ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(id));
                if (h.IsValid() && m_World->IsValid(h))
                    entities.push_back(h);
            }
        }
        if (entities.empty() && m_ContextTargetEntity.IsValid() && m_World->IsValid(m_ContextTargetEntity))
            entities.push_back(m_ContextTargetEntity);
        if (!entities.empty())
            m_OnAddEntitiesToBookmarks(entities);
        return true;
    }
    default:
        break;
    }

    return tryHandlePluginCommand();
}

HierarchyPanel::~HierarchyPanel()
{
    {
        std::lock_guard<std::mutex> lock(HierarchyPanelRegistryMutex());
        HierarchyPanelRegistry().erase(this);
    }
    m_Alive->store(false, std::memory_order_release);
    m_RefreshQueued = false;
    ClearSearchHighlights();
    if (m_SearchBar)
        EditorSearchBars::Unregister(m_SearchBar);

    if (m_ChangeNotifications && m_StructureSub)
    {
        m_ChangeNotifications->Unsubscribe(m_StructureSub);
    }
    if (m_ChangeNotifications && m_LightChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_LightChangedSub);
    }
    if (m_ChangeNotifications && m_MeshRendererChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_MeshRendererChangedSub);
    }
    if (m_ChangeNotifications && m_NameChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_NameChangedSub);
    }
    if (m_ChangeNotifications && m_DecorationChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_DecorationChangedSub);
    }
}

void HierarchyPanel::SetContext(const EditorContext* ctx)
{
    m_Context = ctx;
    m_Window = ctx ? ctx->MainWindow : nullptr;
    if (m_VcsController)
        m_VcsController->SetContext(ctx);
}

void HierarchyPanel::SetChangeNotifications(Editor::EditorChangeNotifications* notifications)
{
    if (m_ChangeNotifications && m_StructureSub)
    {
        m_ChangeNotifications->Unsubscribe(m_StructureSub);
    }
    if (m_ChangeNotifications && m_LightChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_LightChangedSub);
    }
    if (m_ChangeNotifications && m_MeshRendererChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_MeshRendererChangedSub);
    }
    if (m_ChangeNotifications && m_NameChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_NameChangedSub);
    }
    if (m_ChangeNotifications && m_DecorationChangedSub)
    {
        m_ChangeNotifications->Unsubscribe(m_DecorationChangedSub);
    }

    m_ChangeNotifications = notifications;
    m_StructureSub = {};
    m_LightChangedSub = {};
    m_MeshRendererChangedSub = {};
    m_NameChangedSub = {};
    m_DecorationChangedSub = {};

    if (!m_ChangeNotifications)
    {
        return;
    }

    m_StructureSub = m_ChangeNotifications->SubscribeWorldStructureChanged(
        [this](const Editor::EditorChangeNotifications::WorldStructureChangedEvent& e)
        {
            if (e.world != m_World)
            {
                return;
            }
            // An enable switch moves no row: Update repaints the rows whose state moved.
            if (e.change == Editor::EditorChangeNotifications::StructureChange::EnableState)
                return;

            // Always defer refresh to avoid re-entrancy while the world is mid-mutation (e.g. World::Clear()).
            // Coalesce multiple notifications into a single refresh.
            if (m_RefreshQueued)
                return;
            m_RefreshQueued = true;
            const bool restoreHierarchyUiFromScene = (e.kind == Editor::EditorChangeNotifications::ChangeKind::Commit);
            this->PostAction([this, restoreHierarchyUiFromScene]()
                             {
                                 m_RefreshQueued = false;
                                 this->Refresh(restoreHierarchyUiFromScene); });
        });

    // Live hierarchy icon tint: follow color-picker drags on Light.Color.
    const ECS::ComponentTypeId lightTypeId = ECS::GetComponentTypeId<Components::Light>();
    m_LightChangedSub = m_ChangeNotifications->SubscribeComponentChanged(
        [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& e)
        {
            if (e.world != m_World || e.componentType != lightTypeId)
                return;
            RefreshLightTintForEntity(e.entity);
        });

    // Refresh sprite/model thumbnails when MeshRenderer changes (e.g. texture drop on mesh).
    const ECS::ComponentTypeId meshRendererTypeId = ECS::GetComponentTypeId<Components::MeshRenderer>();
    m_MeshRendererChangedSub = m_ChangeNotifications->SubscribeComponentChanged(
        [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& e)
        {
            if (e.world != m_World || e.componentType != meshRendererTypeId)
                return;
            if (m_RefreshQueued)
                return;
            m_RefreshQueued = true;
            this->PostAction([this]()
                             {
                                 m_RefreshQueued = false;
                                 this->Refresh(false); });
        });

    // A committed edit can change what a registered row decoration shows on the edited entity's
    // row; the decorations run again on that row in place, after the edit returns.
    m_DecorationChangedSub = m_ChangeNotifications->SubscribeComponentChanged(
        [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& e)
        {
            if (e.world != m_World || e.kind == Editor::EditorChangeNotifications::ChangeKind::Preview)
                return;
            const ECS::EntityHandle entity = e.entity;
            this->PostAction([this, entity]()
                             {
                                 if (m_World && m_Tree)
                                     Editor::ApplyHeldHierarchyRowDecorations(*m_World, entity, *m_Tree,
                                                                              Editor::EncodeHierarchyTreeId(entity));
                             });
        });

    // A rename shows also while a scene builds, when Update leaves the rows alone.
    m_NameChangedSub = m_ChangeNotifications->SubscribeComponentChanged(
        [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& e)
        {
            if (e.world != m_World || e.componentType != ECS::GetComponentTypeId<Components::Name>() ||
                e.kind == Editor::EditorChangeNotifications::ChangeKind::Preview)
                return;
            this->PostAction([this]()
                             {
                                 if (!m_World || !m_Tree || !m_Provider)
                                     return;
                                 SyncRows();
                                 // The tree narrows its rows only when all change, and the old name can be the widest.
                                 m_Provider->MarkAllChanged(); });
        });
}

void HierarchyPanel::ApplyModelThumbColorOverride(UIElement* titleEl)
{
    if (!titleEl || !titleEl->HasClass("hierarchy-entity-model-thumb"))
        return;
    UIManager* mgr = titleEl->GetOwnerManager();
    if (!mgr)
        return;
    UIElement* root = mgr->GetRootElement();
    if (!root)
        return;
    const bool modelsColored = root->HasClass("hierarchy-model-thumbs-colored") ||
                               root->HasClass("hierarchy-icons-colored");
    if (!modelsColored)
        return;
    titleEl->Style().Set(Style::BackgroundImageSaturation, 1.0f);
    titleEl->Style().Set(Style::BackgroundTint, uint32_t(0xFFFFFFFFu));
    titleEl->MarkDirty(UIElement::VisualDirty);
}

void HierarchyPanel::ApplyColoredIconsMode(bool colored)
{
    UIManager* mgr = GetOwnerManager();
    if (!mgr)
        return;

    // Keep the root class in sync so CSS rules (.hierarchy-icons-colored …) stay matched,
    // and so the light tint applied at the next bind reads the correct mode.
    if (UIElement* root = mgr->GetRootElement())
    {
        if (colored)
            root->AddClass("hierarchy-icons-colored");
        else
            root->RemoveClass("hierarchy-icons-colored");
        mgr->MarkStyleDirtySubtree(root);
    }

    // Inline BackgroundTint overrides on already-bound rows dominate CSS; rebind each one
    // so the new mode is visible immediately without requiring hierarchy focus or a scroll.
    RePresentHeldRows();
}

void HierarchyPanel::ApplyModelThumbsAlwaysColoredMode(bool colored)
{
    UIManager* mgr = GetOwnerManager();
    if (!mgr)
        return;

    if (UIElement* root = mgr->GetRootElement())
    {
        if (colored)
            root->AddClass("hierarchy-model-thumbs-colored");
        else
            root->RemoveClass("hierarchy-model-thumbs-colored");
        mgr->MarkStyleDirtySubtree(root);
    }

    // Rebind every bound row: the bind runs the light-tint logic (which resets the inline
    // overrides based on the Colored Hierarchy Icons flag) and the model-thumb override, so rows
    // with the model-thumb class end up colored when either flag is on.
    RePresentHeldRows();
}

void HierarchyPanel::NotifyColoredIconsChanged(bool colored)
{
    std::vector<HierarchyPanel*> snap;
    {
        std::lock_guard<std::mutex> lock(HierarchyPanelRegistryMutex());
        snap.reserve(HierarchyPanelRegistry().size());
        for (auto* p : HierarchyPanelRegistry())
            snap.push_back(p);
    }
    for (auto* p : snap)
    {
        if (p)
            p->ApplyColoredIconsMode(colored);
    }
}

void HierarchyPanel::NotifyModelThumbsAlwaysColoredChanged(bool colored)
{
    std::vector<HierarchyPanel*> snap;
    {
        std::lock_guard<std::mutex> lock(HierarchyPanelRegistryMutex());
        snap.reserve(HierarchyPanelRegistry().size());
        for (auto* p : HierarchyPanelRegistry())
            snap.push_back(p);
    }
    for (auto* p : snap)
    {
        if (p)
            p->ApplyModelThumbsAlwaysColoredMode(colored);
    }
}

void HierarchyPanel::RefreshLightTintForEntity(ECS::EntityHandle handle)
{
    if (!handle.IsValid())
        return;
    if (!m_Tree || !m_World)
        return;
    Editor::RetintHeldHierarchyLightRow(*m_World, handle, *m_Tree, Editor::EncodeHierarchyTreeId(handle));
}

void HierarchyPanel::RePresentHeldRows()
{
    if (!m_Provider || !m_Tree)
        return;
    std::vector<TreeId> held;
    m_Tree->CollectBoundIds(held);
    m_Provider->MarkChangedBatch(held);
    m_Tree->RefreshFromProvider();
}

ECS::EntityHandle HierarchyPanel::EntityShownBy(const UIElement& row) const
{
    if (!m_Tree)
        return {};
    const TreeId tid = m_Tree->BoundIdOf(&row);
    if (tid == 0 || tid == kRootId)
        return {};
    return Editor::DecodeHierarchyTreeId(tid);
}

std::vector<ECS::EntityHandle> HierarchyPanel::ResolveRowActionTargets(
    ECS::EntityHandle clicked) const
{
    std::vector<ECS::EntityHandle> roots;
    if (!m_World || !clicked.IsValid() || !m_World->IsValid(clicked))
        return roots;

    roots.push_back(clicked);
    if (!m_Selection)
        return roots;

    const std::vector<UI::Interaction::ItemId> selectedIds = m_Selection->GetSelection();
    const UI::Interaction::ItemId clickedId = static_cast<UI::Interaction::ItemId>(
        Editor::EncodeHierarchyTreeId(clicked));
    if (selectedIds.size() <= 1 ||
        std::find(selectedIds.begin(), selectedIds.end(), clickedId) == selectedIds.end())
        return roots;

    roots.clear();
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> seen;
    seen.reserve(selectedIds.size());
    for (UI::Interaction::ItemId selectedId : selectedIds)
    {
        const TreeId treeId = static_cast<TreeId>(selectedId);
        if (treeId == 0 || treeId == kRootId)
            continue;
        const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(treeId);
        if (!entity.IsValid() || !m_World->IsValid(entity))
            continue;
        if (seen.insert(entity).second)
            roots.push_back(entity);
    }
    if (roots.empty())
        roots.push_back(clicked);
    return roots;
}

void HierarchyPanel::SetWorld(ECS::World* world)
{
    m_World = world;
    m_SelectionClaimedResetGen.reset();
    m_LastLifecycleResetGen = world ? world->GetLifecycleResetGeneration() : 0;
    if (!m_Tree)
        return;
    if (!m_Provider)
        m_Provider = std::make_unique<HierarchyDataProvider>(world);
    else
        m_Provider->SetWorld(world);
    if (m_Selection)
        m_Selection->Clear();
    m_Tree->SetDataProvider(m_Provider.get());
    this->PostAction([this]()
                     {
                         if (m_Provider && m_Tree)
                             m_Provider->Sync(*m_Tree);
                         if (m_Tree)
                         {
                             RefreshSceneDiffDecorations();
                         }
                         if (!m_CurrentSearchText.empty())
                         {
                             const std::string query = m_CurrentSearchText;
                             ApplySearchFilter(query);
                     } });
}

void HierarchyPanel::SetGhostRows(std::vector<GhostRow> rows)
{
    if (!m_Provider)
        return;
    std::vector<HierarchyDataProvider::GhostRow> providerRows;
    providerRows.reserve(rows.size());
    for (GhostRow& row : rows)
        providerRows.push_back({row.Id, row.ParentId, std::move(row.Label)});
    m_Provider->SetGhostRows(std::move(providerRows));
}

void HierarchyPanel::SetSceneDiffIndicatorToggle(std::function<void()> toggle)
{
    if (m_VcsController)
        m_VcsController->SetIndicatorVisibilityToggle(std::move(toggle));
}

void HierarchyPanel::RefreshSceneDiffDecorations()
{
    if (m_VcsController)
        m_VcsController->Refresh();
}

void HierarchyPanel::Update()
{
    m_EditWindows.Update(m_Context && m_Context->PlayMode && m_Context->PlayMode->IsPlayingOrPaused());
    if (!m_World || !m_Provider || !m_Tree)
        return;

    m_RowActivity.Refresh(*m_World, *m_Tree, *m_Provider);

    if (m_VcsController)
        m_VcsController->Update();

    // World::Clear and a scene swap: a Refresh, which also restores the scene's hierarchy state. A scene load
    // sends a Commit notification too, so a queued Refresh serves the swap.
    if (m_World->GetLifecycleResetGeneration() != m_LastLifecycleResetGen)
    {
        if (m_RefreshQueued)
        {
            m_LastLifecycleResetGen = m_World->GetLifecycleResetGeneration();
            return;
        }
        Refresh(true);
        return;
    }

    // A deferred scene build adds components to entities over many frames. A row whose components change is bound
    // again and asks for its model thumbnail, so the rows wait for the build's end, whose Commit notification
    // refreshes them. The check comes after the reset above: the rows of the new scene show at once.
    if (m_Context && m_Context->SceneBuildProgress)
    {
        uint64_t processed = 0;
        uint64_t total = 0;
        if (m_Context->SceneBuildProgress(processed, total))
            return;
    }

    SyncRows();
}

void HierarchyPanel::SyncRows()
{
    // A queued Refresh reads the same changes, with its own selection and scene-UI handling.
    if (m_RefreshQueued)
        return;

    const HierarchyDataProvider::SyncResult rows = m_Provider->Sync(*m_Tree);
#if !defined(NDEBUG) && !defined(GE_DEBUGFAST)
    if (rows.AnyRowDiffers())
        m_Provider->DebugVerifyAgainstRebuild();
#endif

    // Refresh uses the same helper under the same flag: the edit behind the lost rows owns the undo step. A world
    // that loses unselected entities in each frame asks for no walk of the tree here.
    if ((rows.Rebuilt || rows.RowsLost > 0) && SelectionHoldsDeadEntity())
    {
        ScopedFlag suppress(m_SuppressSelectionUndo);
        RevalidateAndSyncSelection();
    }
    // A component search can list an entity by its enable state or its Scene View eye. They change no row, but a
    // row whose entity got or lost a component was compared.
    if ((rows.AnyRowDiffers() || rows.RowsCompared > 0) && !m_CurrentSearchText.empty())
    {
        const std::string query = m_CurrentSearchText;
        ApplySearchFilter(query);
    }
}

void HierarchyPanel::Refresh(bool restoreHierarchyUiFromSceneAfterCommit)
{
    if (!m_Tree || !m_Provider)
        return;
    // The refresh rebinds every row.
    m_EntityRename.Cancel();
    // A world-change-driven refresh may drop the selected row (e.g. after a delete) or
    // otherwise re-sync selection. That selection change is a consequence of the world
    // edit, not a user selection action, so it must not record its own selection-undo
    // command — otherwise the triggering edit (delete/undo/redo) needs an extra Ctrl+Z.
    // This refresh is deferred (PostAction from the world-structure-changed notify), so a
    // synchronous suppress at the call site can't cover it; guard the whole refresh here.
    // ScopedFlag restores even if a callee throws, so a mid-refresh bad_alloc can't leave
    // selection-undo permanently suppressed.
    ScopedFlag suppress(m_SuppressSelectionUndo);
    m_Provider->Sync(*m_Tree);
    // The edit behind this refresh can change what a held row shows with no change that the rows track, for
    // example the model of a MeshRenderer.
    m_Provider->MarkAllChanged();
    m_LastLifecycleResetGen = m_World ? m_World->GetLifecycleResetGeneration() : 0;
    // Full VCS refresh, not just a tree repaint: a structural commit — undo
    // and redo included — changes which baseline-only entities are live, which
    // decides the ghost rows. It loads no diff.
    if (m_VcsController)
        m_VcsController->Refresh();
    if (restoreHierarchyUiFromSceneAfterCommit)
        RestoreHierarchyUiFromSceneAfterSceneCommit();

    if (m_PlayModeSelectionStash.has_value())
        RestoreStashedSelectionAfterPlayModeTransition();
    else
        RevalidateAndSyncSelection();

    if (!m_CurrentSearchText.empty())
    {
        const std::string query = m_CurrentSearchText;
        ApplySearchFilter(query);
    }
}

std::optional<HierarchyPanel::PlayModeSelectionStash> HierarchyPanel::CaptureSelectionForPlayModeTransition() const
{
    if (!m_Selection || !m_World)
        return std::nullopt;

    PlayModeSelectionStash stash{};
    const std::vector<UI::Interaction::ItemId> sel = m_Selection->GetSelection();
    if (sel.empty())
        return std::nullopt;

    const TreeId anchorTid = static_cast<TreeId>(m_Selection->GetAnchor());
    ECS::EntityHandle anchorHandle = Editor::DecodeHierarchyTreeId(anchorTid);
    std::string anchorTag;
    if (anchorHandle.IsValid() && m_World->IsValid(anchorHandle))
    {
        anchorTag = GetEntitySceneTagString(*m_World, anchorHandle);
        stash.EntitiesOrdered.push_back(anchorHandle);
    }

    std::unordered_set<std::string> seenTags;
    if (!anchorTag.empty())
    {
        stash.SceneTagsOrdered.push_back(anchorTag);
        seenTags.insert(anchorTag);
    }

    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> seenEntities;
    if (anchorHandle.IsValid())
        seenEntities.insert(anchorHandle);

    for (auto itemId : sel)
    {
        const TreeId tid = static_cast<TreeId>(itemId);
        if (tid == 0 || tid == kRootId)
            continue;

        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(tid);
        if (!h.IsValid() || !m_World->IsValid(h))
            continue;

        if (seenEntities.insert(h).second)
            stash.EntitiesOrdered.push_back(h);

        std::string tag = GetEntitySceneTagString(*m_World, h);
        if (tag.empty() || seenTags.count(tag) != 0)
            continue;
        seenTags.insert(tag);
        stash.SceneTagsOrdered.push_back(std::move(tag));
    }

    if (stash.EntitiesOrdered.empty() && stash.SceneTagsOrdered.empty())
        return std::nullopt;

    return stash;
}

void HierarchyPanel::StashSelectionForPlayModeTransition()
{
    m_PlayModeSelectionStash = CaptureSelectionForPlayModeTransition();
}

void HierarchyPanel::ApplySelectionFromPlayModeStash(const PlayModeSelectionStash& stash)
{
    if (!m_Selection || !m_Tree || !m_World || !m_Provider)
        return;

    std::vector<ECS::EntityHandle> resolved;
    resolved.reserve(stash.EntitiesOrdered.size());

    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> seen;
    for (const std::string& tag : stash.SceneTagsOrdered)
    {
        if (tag.empty())
            continue;
        ECS::EntityHandle h = FindEntityBySceneTag(*m_World, tag);
        if (!h.IsValid() || !m_World->IsValid(h))
            continue;
        if (seen.insert(h).second)
            resolved.push_back(h);
    }

    if (resolved.empty())
    {
        for (ECS::EntityHandle h : stash.EntitiesOrdered)
        {
            if (!h.IsValid() || !m_World->IsValid(h))
                continue;
            if (seen.insert(h).second)
                resolved.push_back(h);
        }
    }

    if (resolved.empty())
        return;

    if (resolved.size() == 1)
    {
        SyncSelectionWithSceneViewPick(resolved.front());
        return;
    }

    SelectEntities(resolved);
}

void HierarchyPanel::RestoreStashedSelectionAfterPlayModeTransition()
{
    if (!m_PlayModeSelectionStash.has_value())
        return;

    const PlayModeSelectionStash stash = std::move(*m_PlayModeSelectionStash);
    m_PlayModeSelectionStash.reset();
    ApplySelectionFromPlayModeStash(stash);
}

bool HierarchyPanel::SelectionHoldsDeadEntity() const
{
    const std::vector<UI::Interaction::ItemId> selected = GetSelectionItemIds();
    return std::any_of(selected.begin(), selected.end(), [this](UI::Interaction::ItemId id)
                       {
        const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(static_cast<TreeId>(id));
        return id != kRootId && entity.IsValid() && !m_World->IsValid(entity); });
}

void HierarchyPanel::RevalidateAndSyncSelection()
{
    if (!m_Selection || !m_Tree || !m_World)
        return;

    const std::vector<UI::Interaction::ItemId> sel = m_Selection->GetSelection();
    if (sel.empty())
    {
        m_Tree->SyncSelectionVisuals();
        return;
    }

    std::vector<UI::Interaction::ItemId> validIds;
    validIds.reserve(sel.size());
    for (auto itemId : sel)
    {
        const TreeId tid = static_cast<TreeId>(itemId);
        if (tid == 0 || tid == kRootId)
            continue;

        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(tid);
        if (!h.IsValid() || !m_World->IsValid(h))
            continue;

        validIds.push_back(itemId);
    }

    if (validIds.empty())
    {
        m_Selection->Clear();
        m_Tree->SyncSelectionVisuals();
        return;
    }

    UI::Interaction::ItemId anchor = m_Selection->GetAnchor();
    if (std::find(validIds.begin(), validIds.end(), anchor) == validIds.end())
        anchor = validIds.front();

    ApplySelectionProgrammatic(validIds, anchor);
}

void HierarchyPanel::ApplySortSettings()
{
    if (!m_Provider)
        return;
    m_Provider->SetSortMode(m_SortMode);
    m_Provider->SetSortDirection(m_SortDirection);
    Refresh();
}

void HierarchyPanel::ApplyRenderLayerVisibility()
{
    if (!m_Tree)
        return;
    m_Tree->RefreshFromProvider();
}

// has-* follows whether a bar is really on screen, so the size bar and a bottom search only
// ride up when there is a bar to make room for.
void HierarchyPanel::SetHorizontalBarPresent(bool present)
{
    if (m_Tree)
    {
        if (present)
            m_Tree->AddClass("has-horizontal-scroll");
        else
            m_Tree->RemoveClass("has-horizontal-scroll");
    }
    if (m_NavigationBar)
        m_NavigationBar->SetAboveHorizontalScrollbar(present);
}

Scene::SceneHierarchyUi HierarchyPanel::CaptureHierarchyUiForSceneSave()
{
    Scene::SceneHierarchyUi out{};
    if (!m_Tree || !m_World)
        return out;

    m_Tree->ForEachExpanded([&](TreeId id)
                            {
        if (id == 0 || id == kRootId)
            return;
        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(id);
        if (!h.IsValid() || !m_World->IsValid(h))
            return;
        std::string t = GetEntitySceneTagString(*m_World, h);
        if (!t.empty())
            out.expandedSceneEntityTags.push_back(std::move(t)); });
    std::sort(out.expandedSceneEntityTags.begin(), out.expandedSceneEntityTags.end());

    if (!m_Selection)
        return out;

    const std::vector<UI::Interaction::ItemId> sel = m_Selection->GetSelection();
    const TreeId anchorTid = static_cast<TreeId>(m_Selection->GetAnchor());
    ECS::EntityHandle anchorHandle = Editor::DecodeHierarchyTreeId(anchorTid);
    std::string anchorTag;
    if (anchorHandle.IsValid() && m_World->IsValid(anchorHandle))
        anchorTag = GetEntitySceneTagString(*m_World, anchorHandle);

    std::unordered_set<std::string> seen;
    if (!anchorTag.empty())
    {
        out.selectionSceneEntityTagsOrdered.push_back(anchorTag);
        seen.insert(anchorTag);
    }
    for (auto itemId : sel)
    {
        const TreeId tid = static_cast<TreeId>(itemId);
        if (tid == 0 || tid == kRootId)
            continue;
        ECS::EntityHandle h = Editor::DecodeHierarchyTreeId(tid);
        if (!h.IsValid() || !m_World->IsValid(h))
            continue;
        std::string t = GetEntitySceneTagString(*m_World, h);
        if (t.empty() || seen.count(t) != 0)
            continue;
        seen.insert(t);
        out.selectionSceneEntityTagsOrdered.push_back(std::move(t));
    }

    return out;
}

void HierarchyPanel::RestoreHierarchyUiFromSceneAfterSceneCommit()
{
    if (!m_Tree || !m_Provider || !m_World || !m_Selection)
        return;

    std::optional<Editor::SceneHierarchyUiFromFile> pending;
    if (m_PendingHierarchyUiProvider)
        pending = m_PendingHierarchyUiProvider();

    if (!pending.has_value())
        return;

    m_Tree->ClearExpansionState();

    if (pending->Ui)
    {
        for (const std::string& tag : pending->Ui->expandedSceneEntityTags)
        {
            if (tag.empty())
                continue;
            ECS::EntityHandle h = FindEntityBySceneTag(*m_World, tag);
            if (h.IsValid())
            {
                const TreeId tid = Editor::EncodeHierarchyTreeId(h);
                if (tid != 0 && tid != kRootId && m_Provider->IsExpandable(tid))
                    m_Tree->SetExpanded(tid, true);
            }
        }
    }

    if (m_SelectionClaimedResetGen.has_value() &&
        *m_SelectionClaimedResetGen == m_World->GetLifecycleResetGeneration())
    {
        for (const UI::Interaction::ItemId itemId : m_Selection->GetSelection())
        {
            const TreeId treeId = static_cast<TreeId>(itemId);
            if (treeId == 0 || treeId == kRootId)
                continue;
            const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(treeId);
            if (entity.IsValid() && m_World->IsValid(entity))
                ExpandAncestors(entity);
        }
        m_Tree->RefreshFromProvider();
        return;
    }

    m_Tree->RefreshFromProvider();

    if (pending->Ui)
    {
        const auto& ordered = pending->Ui->selectionSceneEntityTagsOrdered;
        if (!ordered.empty())
        {
            std::vector<UI::Interaction::ItemId> ids;
            ids.reserve(ordered.size());
            for (const std::string& tag : ordered)
            {
                if (tag.empty())
                    continue;
                ECS::EntityHandle h = FindEntityBySceneTag(*m_World, tag);
                if (h.IsValid())
                {
                    const TreeId tid = Editor::EncodeHierarchyTreeId(h);
                    if (tid != 0 && tid != kRootId)
                        ids.push_back(static_cast<UI::Interaction::ItemId>(tid));
                }
            }
            if (!ids.empty())
            {
                const UI::Interaction::ItemId anchor = ids.front();
                ApplySelectionProgrammatic(ids, anchor);
            }
            else
            {
                m_Selection->Clear();
                m_Tree->SyncSelectionVisuals();
            }
        }
        else
        {
            m_Selection->Clear();
            m_Tree->SyncSelectionVisuals();
        }
    }
    else
    {
        m_Selection->Clear();
        m_Tree->SyncSelectionVisuals();
    }
}

void HierarchyPanel::SetTreeRowHeight(float px)
{
    if (m_Tree)
    {
        m_Tree->SetRowHeight(px);
    }
}

float HierarchyPanel::GetTreeRowHeight() const
{
    return m_Tree ? m_Tree->GetRowHeight() : 20.0f;
}

void HierarchyPanel::SetTreeChildIndent(float px)
{
    if (m_Tree)
    {
        m_Tree->SetChildIndent(px);
    }
}

void HierarchyPanel::SetTreeIconSize(float px)
{
    m_LastTreeIconSizePx = std::clamp(px, kMinEditorTreeIconSizePx, kMaxEditorHierarchyTreeIconSizePx);
    if (m_Tree)
    {
        ApplyTreeTitleIconLayoutVars(m_Tree, m_LastTreeIconSizePx);
        m_Tree->SetIconSize(m_LastTreeIconSizePx);
        m_Tree->RefreshFromProvider();
    }
    if (m_NavigationBar)
        m_NavigationBar->SetItemSize(m_LastTreeIconSizePx);
}

void HierarchyPanel::ApplyTreeIconSizeFromScroll(float scrollY)
{
    if (!m_OnTreeIconSizeWheelCommit)
        return;
    const float resized = EditorTreeIconSizeAfterResizeGesture(
        m_LastTreeIconSizePx, scrollY, kMaxEditorHierarchyTreeIconSizePx);
    if (std::fabs(resized - m_LastTreeIconSizePx) > 0.1f)
        m_OnTreeIconSizeWheelCommit(resized);
}

void HierarchyPanel::ClearSearchHighlights()
{
    for (UIElement* el : m_SearchHighlightedElements)
    {
        if (el)
            el->RemoveClass("search-match");
    }
    m_SearchHighlightedElements.clear();
    m_SearchMatchIds.clear();
    m_CurrentSearchText.clear();
}

void HierarchyPanel::ApplySearchFilter(const std::string& searchText)
{
    ClearSearchHighlights();
    m_SearchVisibleIds.clear();
    m_CurrentSearchText = searchText;
    if (searchText.empty() || !m_Provider || !m_Tree)
    {
        if (m_Tree)
            m_Tree->SetVisibilityFilter({});
        return;
    }

    const Editor::HierarchySearchQuery query = Editor::HierarchySearchQuery::Parse(searchText);
    if (query.Empty())
    {
        m_Tree->SetVisibilityFilter({});
        return;
    }

    // Resolve type names once per query. Component names are registered dynamically, so this
    // automatically covers engine, game, managed, and package components without a hardcoded list.
    struct SearchableComponentType
    {
        ECS::ComponentTypeId Id = 0;
        std::string FullName;
        std::string LeafName;
    };
    std::vector<SearchableComponentType> componentTypes;
    for (const std::string& registeredName : ECS::ComponentRegistry::GetAllComponentNames())
    {
        const auto* info = ECS::ComponentRegistry::GetComponentInfo(registeredName);
        if (!info)
            continue;
        SearchableComponentType type;
        type.Id = info->TypeId;
        type.FullName = ToLowerAscii(registeredName);
        type.LeafName = std::string(UnqualifiedName(type.FullName));
        componentTypes.push_back(std::move(type));
    }

    std::unordered_set<TreeId> ancestorsToExpand;
    std::function<bool(TreeId, const std::string&)> collectMatching = [&](TreeId id, const std::string& parentPath) -> bool
    {
        bool matches = false;
        std::string path = parentPath;
        if (id != 0 && id != kRootId)
        {
            const char* label = m_Provider->GetLabel(id);
            const std::string_view name = label ? std::string_view(label) : std::string_view{};
            path += "/";
            path += name;
            const std::string idText = std::to_string(id);
            const ECS::EntityHandle entity = Editor::DecodeHierarchyTreeId(id);
            matches = query.Matches(
                {name, idText, path,
                 [this, entity, &componentTypes](std::string_view value, bool exact)
                 {
                     if (!m_World || !entity.IsValid() || !m_World->IsValid(entity))
                         return false;
                     for (const SearchableComponentType& type : componentTypes)
                     {
                         const bool nameMatches = exact
                                                      ? (type.FullName == value || type.LeafName == value)
                                                      : (type.FullName.find(value) != std::string::npos ||
                                                         type.LeafName.find(value) != std::string::npos);
                         if (nameMatches && m_World->HasComponent(entity, type.Id))
                             return true;
                     }
                     return false;
                 }},
                m_SearchFieldScope);
            if (matches)
            {
                m_SearchMatchIds.insert(id);
            }
        }

        bool descendantMatches = false;
        int childCount = m_Provider->GetChildCount(id);
        for (int i = 0; i < childCount; ++i)
        {
            TreeId childId = m_Provider->GetChildId(id, i);
            if (childId == 0 || childId == kRootId)
                continue;
            if (collectMatching(childId, path))
                descendantMatches = true;
        }

        const bool visible = matches || descendantMatches;
        if (visible && id != 0 && id != kRootId)
            m_SearchVisibleIds.insert(id);
        if (descendantMatches && id != 0 && id != kRootId)
            ancestorsToExpand.insert(id);
        return visible;
    };
    int rootCount = m_Provider->GetRootCount();
    for (int r = 0; r < rootCount; ++r)
        collectMatching(m_Provider->GetRootId(r), {});

    for (TreeId id : ancestorsToExpand)
        m_Tree->SetExpanded(id, true);
    m_Tree->SetVisibilityFilter([this](TreeId id)
                                { return m_SearchVisibleIds.count(id) != 0; });
}

bool HierarchyPanel::AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const
{
    return typeId == UI::Interaction::GetPayloadTypeId<Editor::BookmarkDragPayload>() ||
           typeId == UI::Interaction::GetPayloadTypeId<Editor::OnlineAssetDragPayload>();
}

bool HierarchyPanel::HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const
{
    if (!ContainsPoint(x, y))
        return false;
    out.TargetId = 0;
    out.Location = UI::Interaction::DropLocation::OnEmptySpace;
    out.IndentDepth = 0;
    return true;
}

UI::Interaction::DropFeedback HierarchyPanel::CanDrop(const UI::Interaction::DropRequest& request) const
{
    if (const auto* pl = request.payload.TryGet<Editor::BookmarkDragPayload>())
    {
        (void)pl;
        if (m_OnNavigateToBookmark)
            return {true, {}};
        return {false, "No navigate callback"};
    }
    if (request.payload.Is<Editor::OnlineAssetDragPayload>())
        return {true, {}};

    // Asset paths (textures, models, etc.) from Assets panel
    if (const auto* pathsPl = request.payload.TryGet<Editor::AssetPathsDragPayload>())
    {
        if (pathsPl->paths.empty())
            return {false, "Empty payload"};
        if (std::string refusal = Editor::DescribeRefusedDrop(pathsPl->paths); !refusal.empty())
            return {false, std::move(refusal)};
        return {true, {}};
    }

    return {false, "Wrong payload"};
}

void HierarchyPanel::CommitDropStep(const std::vector<ECS::EntityHandle>& droppedRoots,
                                    const std::vector<UI::Interaction::ItemId>& selectionBefore,
                                    UI::Interaction::ItemId anchorBefore)
{
    if (!m_World || droppedRoots.empty())
        return;
    if (!m_Undo)
    {
        NotifyWorldStructure(m_ChangeNotifications, m_World);
        return;
    }
    m_Undo->CommitAlreadyApplied(std::make_unique<Editor::SceneViewDropUndoCommand>(
        Editor::SceneViewDropUndoCommand::NameFor(*m_World, droppedRoots), m_World, m_ChangeNotifications,
        droppedRoots, selectionBefore, anchorBefore, GetSelectionItemIds(), GetSelectionAnchor(),
        [this](const std::vector<UI::Interaction::ItemId>& ids, UI::Interaction::ItemId anchor)
        { ApplySelection(ids, anchor); }),
        Editor::WorldStructureNotifier(m_ChangeNotifications, m_World));
}

void HierarchyPanel::DeferFileDrop(const std::filesystem::path& assetPath, const GUID& assetGuid,
                                   const std::string& entityName)
{
    if (!m_Context || !m_Context->Assets)
        return;
    Editor::RunWhenAssetLoaded(*m_Context->Assets, assetGuid, AssetLoadPriority::High, this, m_World,
        [this, assetPath, assetGuid, entityName]() { FinishFileDrop(assetPath, assetGuid, entityName); },
        PathToNativeUtf8(assetPath.filename()));
}

bool HierarchyPanel::FinishTreeTextureDrop(const std::filesystem::path& texturePath, ECS::EntityHandle parent)
{
    if (m_Undo)
        m_Undo->CommitPendingEdit();

    if (!m_Context || !m_World || !m_Context->Assets || !m_Context->RenderServices)
        return false;
    const bool is2D = m_Context->IsSceneView2D && m_Context->IsSceneView2D();
    const ECS::EntityHandle sprite = Editor::CreateSpriteEntityFromTexture(
        *m_World, *m_Context->RenderServices, *m_Context->Assets, texturePath,
        Mathematics::Vector3{0.0f, 0.0f, 0.0f}, is2D);
    if (!sprite.IsValid())
        return false;
    if (parent.IsValid() && m_World->IsValid(parent))
    {
        Parent p{};
        p.Entity = parent;
        m_World->AddComponentImmediate(sprite, p);
    }
    NotifyWorldStructure(m_ChangeNotifications, m_World);
    if (m_Context->OnSceneDirty)
        m_Context->OnSceneDirty();
    if (m_Provider)
        m_Provider->Sync(*m_Tree);
    m_Tree->RefreshFromProvider();
    SelectEntity(sprite);
    return true;
}

void HierarchyPanel::DeferTreeTextureDrop(const std::filesystem::path& texturePath, const GUID& textureGuid,
                                          ECS::EntityHandle parent)
{
    Editor::RunWhenAssetLoaded(*m_Context->Assets, textureGuid, AssetLoadPriority::High, this, m_World,
        [this, texturePath, parent]() { FinishTreeTextureDrop(texturePath, parent); },
        PathToNativeUtf8(texturePath.filename()));
}

void HierarchyPanel::FinishFileDrop(const std::filesystem::path& assetPath, const GUID& assetGuid,
                                    const std::string& entityName)
{
    if (m_Undo)
        m_Undo->CommitPendingEdit();

    if (!m_Context || !m_World || !m_Context->Assets)
        return;
    auto& am = *m_Context->Assets;
    const std::string ext = LowerCaseExtension(assetPath);
    const bool isTexture = IsPlacedPictureFile(assetPath);
    const bool isModel = Editor::IsPlacedModelFile(assetPath);
    const bool isLensFlare = GetAssetTypeFromExtension(ext) == AssetType::LensFlareDefinition;
    SharedPtr<Asset> asset = am.GetAsset(assetGuid);

    ECS::EntityHandle createdEntity{};
    if (isLensFlare)
    {
        createdEntity = Editor::MakeSceneEntity(*m_World, PathToNativeUtf8(assetPath.stem()), MakeIdentityTransform());
        if (createdEntity.IsValid())
        {
            Components::LensFlareSource source{};
            source.Flare.Set(assetGuid);
            m_World->AddComponentImmediate(createdEntity, source);
            Logger::Log::Info("HierarchyPanel: dropped lens flare '{}'", PathToNativeUtf8(assetPath));
        }
    }
    else if (isModel)
    {
        auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
        if (modelAsset && modelAsset->IsLoaded())
        {
            auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
                *m_Context->RenderServices, *m_World,
                *modelAsset, assetGuid, entityName, Editor::GetFbxModelEntityFactoryOptions(assetPath));
            if (result.IsValid())
            {
                Editor::ExportModelMaterials(assetPath, assetGuid, result.submeshEntities, *m_World, am);
                createdEntity = result.rootEntity;
                Logger::Log::Info("HierarchyPanel: dropped model '{}'", PathToNativeUtf8(assetPath));
            }
        }
    }
    else if (isTexture)
    {
        auto* textureAsset = dynamic_cast<TextureAsset*>(asset.get());
        if (textureAsset && textureAsset->IsLoaded())
        {
            const bool is2D = m_Context && m_Context->IsSceneView2D && m_Context->IsSceneView2D();
            auto spriteResult = Editor::CreateSpriteEntityFromTexture(
                *m_World, *m_Context->RenderServices, am, assetPath,
                Mathematics::Vector3{}, is2D);
            if (spriteResult.IsValid())
            {
                createdEntity = spriteResult;
                Logger::Log::Info("HierarchyPanel: dropped texture '{}'", PathToNativeUtf8(assetPath));
            }
        }
    }

    if (createdEntity.IsValid())
    {
        NotifyWorldStructure(m_ChangeNotifications, m_World);
        if (m_Context && m_Context->OnSceneDirty)
            m_Context->OnSceneDirty();

        if (m_Provider)
            m_Provider->Sync(*m_Tree);
        m_Tree->RefreshFromProvider();
        SelectEntity(createdEntity);
    }
}

void HierarchyPanel::PerformDrop(const UI::Interaction::DropRequest& request)
{
    if (m_Undo)
        m_Undo->CommitPendingEdit();

    // Asset paths drop (textures, models from Assets panel)
    if (const auto* pathsPl = request.payload.TryGet<Editor::AssetPathsDragPayload>())
    {
        if (!m_Context || !m_World || pathsPl->paths.empty())
            return;

        const std::filesystem::path& assetPath = pathsPl->paths[0];
        const std::string ext = LowerCaseExtension(assetPath);
        const bool isTexture = IsPlacedPictureFile(assetPath);
        const bool isModel = Editor::IsPlacedModelFile(assetPath);
        const bool isLensFlare = GetAssetTypeFromExtension(ext) == AssetType::LensFlareDefinition;

        if (GetAssetTypeFromExtension(ext) == AssetType::Prefab && m_Context->Assets)
        {
            const std::vector<UI::Interaction::ItemId> selectionBefore = GetSelectionItemIds();
            const UI::Interaction::ItemId anchorBefore = GetSelectionAnchor();
            Components::Transform at{};
            at.SetIdentity();
            const ECS::EntityHandle root = Editor::PrefabService(*m_Context->Assets).Place(*m_World, assetPath, at, {});
            if (!root.IsValid())
                return;
            if (m_Provider)
                m_Provider->Sync(*m_Tree);
            m_Tree->RefreshFromProvider();
            SelectEntity(root);
            CommitDropStep({root}, selectionBefore, anchorBefore);
            return;
        }
        if (!isTexture && !isModel && !isLensFlare)
        {
            Editor::ShowSceneViewNotice(Editor::DescribeUnplaceableFile(assetPath));
            return;
        }

        auto& am = *m_Context->Assets;
        const GUID assetGuid = am.ResolveAssetGuid(assetPath);
        if (assetGuid.IsNull())
            return;
        // A model or texture not loaded yet becomes its entity once the load lands; the drop
        // never waits for an import or a cook. A lens flare needs only its GUID.
        if (isLensFlare || am.IsAssetLoaded(assetGuid))
        {
            FinishFileDrop(assetPath, assetGuid, PathToNativeUtf8(assetPath.stem()));
            return;
        }
        DeferFileDrop(assetPath, assetGuid, PathToNativeUtf8(assetPath.stem()));
        return;
    }

    if (const auto* pl = request.payload.TryGet<Editor::BookmarkDragPayload>())
    {
        // Online asset bookmark — synthesize an OnlineAssetDragPayload and re-dispatch.
        if (pl->bookmark.Reference.rfind("polyhaven:", 0) == 0)
        {
            const std::string slug = pl->bookmark.Reference.substr(10);
            Editor::OnlineAssetDragPayload syntheticOnline;
            syntheticOnline.slug = slug;
            syntheticOnline.name = pl->bookmark.Name;
            syntheticOnline.type = "models";
            syntheticOnline.entries.push_back({slug, pl->bookmark.Name});

            UI::Interaction::DropRequest syntheticReq = request;
            syntheticReq.payload = UI::Interaction::DragPayload::Create(std::move(syntheticOnline));
            PerformDrop(syntheticReq);
            return;
        }

        if (m_OnNavigateToBookmark)
            m_OnNavigateToBookmark(pl->bookmark);
        return;
    }

    if (const auto* onlinePayload = request.payload.TryGet<Editor::OnlineAssetDragPayload>())
    {
        if (!m_Context || !m_World || onlinePayload->slug.empty())
            return;

        std::vector<Editor::OnlineAssetEntry> items;
        if (!onlinePayload->entries.empty())
            items = onlinePayload->entries;
        else
            items.push_back({onlinePayload->slug, onlinePayload->name});

        const std::filesystem::path assetsRoot = m_Context->AssetsRoot;
        ECS::EntityHandle lastCreated{};

        if (onlinePayload->type == "hdris")
        {
            for (const auto& item : items)
            {
                const ECS::EntityHandle skybox =
                    Editor::CreateSkyboxEntityFromPolyhavenHdri(*m_World, *m_Context, item.slug, item.name,
                                                                m_ChangeNotifications);
                if (skybox.IsValid())
                    lastCreated = skybox;
            }

            if (lastCreated.IsValid())
            {
                NotifyWorldStructure(m_ChangeNotifications, m_World);
                if (m_Provider)
                    m_Provider->Sync(*m_Tree);
                m_Tree->RefreshFromProvider();
                SelectEntity(lastCreated);
            }
            return;
        }

        for (const auto& item : items)
        {
            ECS::EntityHandle createdEntity{};

            // Check project assets first, then temp cache for completed early downloads.
            std::filesystem::path mainFilePath = PolyhavenService::FindDownloadedFile(item.slug, assetsRoot);
            if (mainFilePath.empty())
            {
                std::filesystem::path cachedFile = PolyhavenService::FindCachedDownloadFile(item.slug);
                if (!cachedFile.empty())
                {
                    std::filesystem::path projectDir = assetsRoot / "Polyhaven" / item.slug;
                    mainFilePath = PolyhavenService::MoveDownloadToProject(cachedFile, cachedFile.parent_path(), projectDir);
                }
            }
            if (!mainFilePath.empty() && m_Context->Assets && m_Context->RenderServices)
            {
                const bool isModel = Editor::IsPlacedModelFile(mainFilePath);
                const bool isTexture = IsPlacedPictureFile(mainFilePath);

                if (isModel)
                {
                    auto& am = *m_Context->Assets;
                    GameEngine::GUID assetGuid = am.ResolveAssetGuid(mainFilePath);
                    if (!assetGuid.IsNull())
                    {
                        SharedPtr<Asset> asset = am.GetAsset(assetGuid);
                        if (!asset)
                        {
                            DeferFileDrop(mainFilePath, assetGuid, item.name);
                            continue;
                        }
                        auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
                        if (modelAsset && modelAsset->IsLoaded())
                        {
                            auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
                                *m_Context->RenderServices, *m_World,
                                *modelAsset, assetGuid, item.name, Editor::GetFbxModelEntityFactoryOptions(mainFilePath));
                            if (result.IsValid())
                            {
                                Editor::ExportModelMaterials(mainFilePath, assetGuid, result.submeshEntities, *m_World, am);
                                createdEntity = result.rootEntity;
                                Logger::Log::Info("HierarchyPanel: dropped model '{}' (panel)", item.slug);
                            }
                            else
                            {
                                Logger::Log::Warning("HierarchyPanel: CreateFromModel failed for '{}' (panel)", item.slug);
                            }
                        }
                    }
                    else
                    {
                        Logger::Log::Warning("HierarchyPanel: ResolveAssetGuid null for '{}' path={} (panel)",
                                             item.slug, PathToNativeUtf8(mainFilePath));
                    }
                }
                else if (isTexture)
                {
                    // Texture drop: create a textured plane sprite.
                    auto& am = *m_Context->Assets;
                    GameEngine::GUID texGuid = am.ResolveAssetGuid(mainFilePath);
                    if (!texGuid.IsNull())
                    {
                        SharedPtr<Asset> asset = am.GetAsset(texGuid);
                        if (!asset)
                        {
                            DeferFileDrop(mainFilePath, texGuid, item.name);
                            continue;
                        }
                        auto* textureAsset = dynamic_cast<TextureAsset*>(asset.get());
                        if (textureAsset && textureAsset->IsLoaded())
                        {
                            const bool is2D = m_Context && m_Context->IsSceneView2D && m_Context->IsSceneView2D();
                            auto spriteResult = Editor::CreateSpriteEntityFromTexture(
                                *m_World, *m_Context->RenderServices, am, mainFilePath,
                                Mathematics::Vector3{}, is2D);
                            if (spriteResult.IsValid())
                            {
                                createdEntity = spriteResult;
                                Logger::Log::Info("HierarchyPanel: dropped texture '{}' as plane sprite (panel)", item.slug);
                            }
                            else
                            {
                                Logger::Log::Warning("HierarchyPanel: CreateSpriteEntityFromTexture failed for '{}' (panel)", item.slug);
                            }
                        }
                    }
                }
            }

            if (!createdEntity.IsValid() && m_Context->RenderServices)
            {
                Logger::Log::Info("HierarchyPanel: creating placeholder for '{}' (panel)", item.slug);
                Mathematics::WorldPosition dropPos{};
                Mathematics::WorldPosition defaultCamPos{0.0, 0.0, -5.0};
                std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(item.slug);
                auto placeholderResult = PolyhavenPlaceholderFactory::Create(
                    *m_World, *m_Context->RenderServices, m_Context->Assets,
                    item.slug, onlinePayload->type, dropPos, defaultCamPos, thumbPath);

                if (placeholderResult.entity.IsValid())
                {
                    createdEntity = placeholderResult.entity;
                    // Hide the placeholder billboard; the scene download pill is the indicator.
                    if (m_World->HasComponent<Components::MeshRenderer>(createdEntity))
                        ECS::Entity(m_World, createdEntity).SetEnabled<Components::MeshRenderer>(false);
                    if (m_Context->DownloadManager)
                    {
                        if (m_Context->DownloadManager->IsDownloadingOrCompleted(item.slug))
                            m_Context->DownloadManager->AssignPlaceholder(item.slug, createdEntity, m_World);
                        else
                            m_Context->DownloadManager->StartDownloadForPlaceholder(
                                item.slug, onlinePayload->type, assetsRoot, createdEntity, m_World);
                    }
                }
            }

            if (createdEntity.IsValid())
            {
                lastCreated = createdEntity;
                Editor::GivePlacesToNewRows(*m_World, std::span(&createdEntity, 1));
            }
        }

        NotifyWorldStructure(m_ChangeNotifications, m_World);
        if (m_Context && m_Context->OnSceneDirty)
            m_Context->OnSceneDirty();

        if (m_Provider)
            m_Provider->Sync(*m_Tree);
        m_Tree->RefreshFromProvider();
        if (lastCreated.IsValid())
            SelectEntity(lastCreated);
        return;
    }
}

void HierarchyPanel::SetDropPreview(const UI::Interaction::DropPreviewState& state)
{
    (void)state;
}

std::vector<UI::Interaction::ItemId> HierarchyPanel::GetSelectionItemIds() const
{
    if (!m_Selection)
        return {};
    return m_Selection->GetSelection();
}

UI::Interaction::ItemId HierarchyPanel::GetSelectionAnchor() const
{
    return m_Selection ? m_Selection->GetAnchor() : 0;
}

void HierarchyPanel::ApplySelectionStep(HierarchyPanel& panel, const SelectionStep& step)
{
    if (!panel.m_Selection)
        return;
    panel.m_SuppressSelectionUndo = true;
    panel.m_Selection->SetSelection(step.Items, step.Anchor);
    // Sync the baseline so the next user selection compares against the restored one
    // (otherwise undo appears broken).
    panel.m_LastSelectionIds = panel.m_Selection->GetSelection();
    panel.m_LastSelectionAnchor = panel.m_Selection->GetAnchor();
    if (panel.m_Tree)
    {
        panel.m_Tree->RefreshFromProvider();
        panel.m_Tree->SyncSelectionVisuals();
    }
    panel.m_SuppressSelectionUndo = false;
}

void HierarchyPanel::ApplySelection(const std::vector<UI::Interaction::ItemId>& ids, UI::Interaction::ItemId anchor)
{
    if (!m_Selection || !m_Tree || !m_World)
        return;

    m_SelectionClaimedResetGen = m_World->GetLifecycleResetGeneration();
    const TreeId anchorId = static_cast<TreeId>(anchor);
    const ECS::EntityHandle anchorEntity =
        (anchorId != 0 && anchorId != kRootId) ? Editor::DecodeHierarchyTreeId(anchorId) : ECS::EntityHandle{};
    const bool reveal = anchorEntity.IsValid() && m_World->IsValid(anchorEntity);
    if (reveal)
        ExpandAncestors(anchorEntity);

    // The selection-changed callback of the tree tells the listeners, as for a click.
    ApplySelectionStep(*this, {ids, anchor});

    if (reveal)
        m_Tree->ScrollToItem(anchorId);
}

void HierarchyPanel::ApplySelectionProgrammatic(const std::vector<UI::Interaction::ItemId>& ids,
                                                UI::Interaction::ItemId anchor)
{
    if (!m_Selection || !m_Tree)
        return;

    // SyncSelectionVisuals fires the TreeView selection-changed callback which in turn
    // invokes m_OnSelectEntity/m_OnSelectEntities. When this programmatic apply is itself
    // driven by a SceneView marquee pick, re-entering those callbacks bounces back into
    // HierarchyPanel::SelectEntities and recurses forever. Guard with m_SkipOnSelectEntity
    // the same way SyncSelectionWithSceneViewPick does.
    struct SkipGuard
    {
        bool& flag;
        explicit SkipGuard(bool& f)
            : flag(f) { flag = true; }
        ~SkipGuard() { flag = false; }
    } guard{m_SkipOnSelectEntity};

    m_SuppressSelectionUndo = true;
    m_Selection->SetSelection(ids, anchor);
    m_LastSelectionIds = m_Selection->GetSelection();
    m_LastSelectionAnchor = m_Selection->GetAnchor();
    m_SuppressSelectionUndo = false;

    m_Tree->RefreshFromProvider();
    m_Tree->SyncSelectionVisuals();
}

void HierarchyPanel::SyncSelectionWithSceneViewPick(ECS::EntityHandle entity)
{
    if (!m_Selection || !m_Tree || !m_World || !m_Provider)
        return;

    // When the hierarchy itself initiated the selection (e.g. Cmd/Shift-click), don't
    // let the SceneView round-trip reset the multi-selection back to a single item.
    if (m_SkipSyncFromSceneView)
        return;

    // Mirror TreeView::RefreshFromProvider: applying selection during drag/drop or nested input
    // routing can re-enter TreeView and corrupt state. Defer to the next safe UI tick.
    if (UIElement::IsInEventDispatch())
    {
        const ECS::EntityHandle captured = entity;
        const bool skipSync = m_SkipSyncFromSceneView;
        this->PostSafeAction([this, captured, skipSync]()
                             {
                                 if (skipSync) return;
                                 SyncSelectionWithSceneViewPick(captured); });
        return;
    }

    struct SkipGuard
    {
        bool& flag;
        explicit SkipGuard(bool& f)
            : flag(f)
        {
            flag = true;
        }
        ~SkipGuard() { flag = false; }
    } guard{m_SkipOnSelectEntity};

    if (entity.IsValid() && !m_World->IsValid(entity))
        return;
    // A generated entity has no row: the row of its nearest listed ancestor shows the pick.
    entity = HierarchyDataProvider::ListedSelfOrAncestor(*m_World, entity);

    if (!entity.IsValid())
    {
        m_Selection->Clear();
    }
    else
    {
        const TreeId tid = Editor::EncodeHierarchyTreeId(entity);
        if (tid == 0 || tid == kRootId)
            return;

        ExpandAncestors(entity);
        m_Selection->SetSingle(static_cast<UI::Interaction::ItemId>(tid));
    }

    m_SelectionClaimedResetGen = m_World->GetLifecycleResetGeneration();

    m_Tree->RefreshFromProvider();
    m_Tree->SyncSelectionVisuals();

    // Scroll the picked row into view (after RefreshFromProvider so the
    // expanded ancestors are part of the flattened row list).
    if (entity.IsValid())
    {
        const TreeId tid = Editor::EncodeHierarchyTreeId(entity);
        if (tid != 0 && tid != kRootId)
            m_Tree->ScrollToItem(tid);
    }
}

// Expand every ancestor of `entity` so its row is present in the flattened
// tree. Callers must RefreshFromProvider afterwards.
void HierarchyPanel::ExpandAncestors(ECS::EntityHandle entity)
{
    ECS::EntityHandle cur = entity;
    while (cur.IsValid() && m_World->IsValid(cur))
    {
        auto* p = m_World->GetComponent<Parent>(cur);
        if (!p || !p->Entity.IsValid() || !m_World->IsValid(p->Entity))
            break;
        const TreeId parentTid = Editor::EncodeHierarchyTreeId(p->Entity);
        if (parentTid != 0 && parentTid != kRootId)
            m_Tree->SetExpanded(parentTid, true);
        cur = p->Entity;
    }
}

void HierarchyPanel::SelectEntities(const std::vector<ECS::EntityHandle>& entities)
{
    if (!m_Provider || !m_Tree || !m_World || !m_Selection || entities.empty())
        return;

    // A hierarchy click is forwarded to the Scene View so its gizmos and transform tool stay
    // synchronized. The Scene View reports the resulting full selection back through this method;
    // do not treat that round-trip as a Scene View pick and reveal/scroll the row in its source tree.
    if (m_SkipSyncFromSceneView)
        return;

    // A generated entity has no row: the row of its nearest listed ancestor shows the pick.
    std::vector<UI::Interaction::ItemId> ids;
    const UI::Interaction::ItemId anchor = HierarchyDataProvider::ListedRowIds(*m_World, entities, ids);
    if (ids.empty())
        return;

    m_SelectionClaimedResetGen = m_World->GetLifecycleResetGeneration();

    // Reveal the most recent valid pick (the scene view's primary is the last
    // entry): expand its ancestors before the refresh, scroll after.
    ECS::EntityHandle reveal{};
    for (auto it = entities.rbegin(); it != entities.rend() && !reveal.IsValid(); ++it)
        reveal = HierarchyDataProvider::ListedSelfOrAncestor(*m_World, *it);
    if (reveal.IsValid())
        ExpandAncestors(reveal);

    ApplySelectionProgrammatic(ids, anchor);

    if (reveal.IsValid())
        m_Tree->ScrollToItem(Editor::EncodeHierarchyTreeId(reveal));
}

void HierarchyPanel::SelectEntity(ECS::EntityHandle entity)
{
    if (!m_Provider || !m_Tree || !m_World || !m_World->IsValid(entity))
        return;

    // A structure change or world reset can precede the next UI drain, so bring the rows up to date before the
    // test for the entity's row. The queued refresh then finds no change, and still serves the selection and search.
    if (m_RefreshQueued || m_World->GetLifecycleResetGeneration() != m_LastLifecycleResetGen)
    {
        m_Provider->Sync(*m_Tree);
        m_Tree->RefreshFromProvider();
    }
    if (!m_Provider->HasRow(entity))
        return;

    if (m_Selection)
        m_Selection->SetSingle(Editor::EncodeHierarchyTreeId(entity));
    m_SelectionClaimedResetGen = m_World->GetLifecycleResetGeneration();
    m_Tree->RefreshFromProvider();
    if (m_OnSelectEntity)
        m_OnSelectEntity(entity);
}

} // namespace GameEngine
