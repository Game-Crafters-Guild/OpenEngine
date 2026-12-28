#pragma once

#include "ECS/ECS.h"
#include "ECS/ModuleRegistration.h"
#include "Mathematics/Vector2.h"
#include "PluginAPI/EnginePlugin.h"
#include "Platform/ContextMenu.h"
#include "Rendering/Core/Handle.h"
#include "Types/FlatMap.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
struct EditorContext;
class UIElement;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class EditorModuleRegistries;
class EditWindowScope;
class UndoRedoService;

struct HierarchyContextMenuContext
{
    ECS::World* World = nullptr;
    ECS::EntityHandle TargetEntity{};
    bool HasTargetEntity = false;
    const EditorContext* EditorCtx = nullptr;
};

struct HierarchyCommandContext
{
    ECS::World* World = nullptr;
    ECS::EntityHandle TargetEntity{};
    bool HasTargetEntity = false;
    /// The entities the command acts on: the selection when it holds TargetEntity, TargetEntity alone
    /// otherwise; for a key, the selection.
    std::vector<ECS::EntityHandle> TargetEntities;
    const EditorContext* EditorCtx = nullptr;
    EditorChangeNotifications* ChangeNotifications = nullptr;
    UndoRedoService* Undo = nullptr;
    /// An element of the panel that ran the command. A command that opens a dialog attaches it to
    /// the root of this element's window, so the dialog covers the whole window.
    UIElement* DialogHost = nullptr;
    /// Optional: the scope for a window that the command opens for TargetEntity; null when the entity is
    /// gone. The scope closes the window when another scene opens. Ask for it when the window opens.
    std::function<EditWindowScope*()> EditWindows;

    std::function<void(ECS::EntityHandle)> SelectEntity;
    std::function<void(ECS::EntityHandle)> NotifyEntityCreated;
    std::function<void()> NotifyWorldStructureChanged;
    /// Selects the asset file at the path in the Assets panel and shows it there.
    std::function<void(const std::filesystem::path&)> PingAsset;
};

// One draw the scene-view selection/hover outline mask should render for a
// plugin-owned entity (runtime-generated meshes the generic MeshRenderer path
// cannot see). The plugin resolves everything itself against Engine.dll —
// mesh registry validity, textures (RenderServices), wind — and hands the
// editor pure data; the editor owns pipelines, palettes and submission.
struct SelectionMaskPart
{
    uint64_t MeshGpuHandleId = 0; // raw MeshGPUHandle id (0 = mesh not built)
    bool AllowSkinning = false;
    Rendering::TextureHandle AlphaTexture{}; // valid handle enables alpha-tested masking
    float AlphaCutoff = 0.5f;
    Mathematics::Vector2 UvScale{1.0f, 1.0f};
    Mathematics::Vector2 UvOffset{0.0f, 0.0f};
    float WindStrength[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float WindParams[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    float WindSeed = 0.0f;
};

class IEditorPlugin
{
public:
    virtual ~IEditorPlugin() = default;

    virtual const Plugins::PluginDescriptor& GetDescriptor() const = 0;

    virtual void RegisterInspectors() {}
    virtual void BuildHierarchyContextMenu(ContextMenuBuilder& /*builder*/,
                                           const HierarchyContextMenuContext& /*context*/) {}
    virtual bool HandleHierarchyCommand(uint32_t /*commandId*/,
                                        const HierarchyCommandContext& /*context*/)
    {
        return false;
    }
    /// The Hierarchy command that the key `key` with `mods` runs while the Hierarchy has focus, as its
    /// menu entry runs it; 0 for a key the plugin does not bind.
    virtual uint32_t HierarchyCommandForKey(int /*key*/, int /*mods*/) const { return 0; }
    // Selection/hover outline contribution for entities whose rendered meshes
    // are plugin-generated. Append zero or more parts; entities the plugin
    // does not own must be left untouched.
    // The outline dispatch runs per hovered/selected entity, so it is
    // capability-gated: a plugin that implements CollectSelectionMaskParts
    // must also return true here or it is never consulted.
    virtual bool ContributesSelectionMask() const { return false; }
    virtual void CollectSelectionMaskParts(ECS::World& /*world*/,
                                           ECS::EntityHandle /*entity*/,
                                           std::vector<SelectionMaskPart>& /*outParts*/) {}
};

class EditorPluginRegistry
{
public:
    using EnabledResolver = std::function<bool(std::string_view pluginId, bool defaultEnabled)>;

    static EditorPluginRegistry& Get();

    void RegisterPlugin(IEditorPlugin& plugin);
    std::vector<IEditorPlugin*> GetPlugins() const;
    std::vector<IEditorPlugin*> GetEnabledPlugins() const;

    void SetEnabledResolver(EnabledResolver resolver);
    bool IsEnabled(const Plugins::PluginDescriptor& descriptor) const;
    bool IsEnabled(std::string_view pluginId, bool defaultEnabled = true) const;

    // Drops the memoized per-plugin enabled states and the derived selection
    // mask contributor list. Call when the answers' source changes — project
    // open (enablement lives in the project's settings file) or a future
    // enablement toggle. Resolution is otherwise cached: the resolver reads
    // settings from disk, which must never happen on per-frame paths.
    void InvalidateEnabledCache();

    void RegisterInspectors();
    void BuildHierarchyContextMenu(ContextMenuBuilder& builder,
                                   const HierarchyContextMenuContext& context);
    bool HandleHierarchyCommand(uint32_t commandId,
                                const HierarchyCommandContext& context);
    /// The command the first enabled plugin binds to `key` with `mods` in the Hierarchy; 0 when none does.
    uint32_t HierarchyCommandForKey(int key, int mods) const;
    void CollectSelectionMaskParts(ECS::World& world,
                                   ECS::EntityHandle entity,
                                   std::vector<SelectionMaskPart>& outParts);

    // C12 editor-kind unload refusal diagnostics: append a description of
    // every plugin attributed to `moduleId` (the plugin object and all of its
    // hook code live in the module's image and pin it mapped).
    void AppendModulePins(std::string_view moduleId, std::vector<std::string>& outPins) const;

private:
    friend class EditorModuleRegistries;

    EditorPluginRegistry() = default;

    /// Drops every plugin stamped with `{moduleId, generation}` before an aborted module image is
    /// unmapped, without calling virtual methods on the dropped plugin. Returns the count purged.
    std::size_t PurgeModulePlugins(std::string_view moduleId, std::uint64_t generation);

    // Registration + the module stamp active when it was made (mirrors
    // Plugins::EnginePluginRegistry::Entry).
    struct Entry
    {
        IEditorPlugin* Plugin = nullptr;
        // Copied at registration: a purge reads the id without a call into the plugin.
        std::string PluginId;
        ECS::ModuleRegistrationStamp Module;
    };

    const std::vector<IEditorPlugin*>& MaskContributors() const;

    std::vector<Entry> m_Plugins;
    EnabledResolver m_EnabledResolver;
    // Memoized IsEnabled answers keyed by plugin id, plus the derived
    // enabled-and-contributing list the per-entity outline dispatch iterates.
    // mutable: filled lazily from const accessors on the main thread — the
    // same single-thread contract as registration.
    mutable FlatMap<std::string, bool> m_EnabledCache;
    mutable std::vector<IEditorPlugin*> m_MaskContributors;
    mutable bool m_MaskContributorsDirty = true;
    // Editor-kind package modules load after the editor's one-time inspector
    // registration pass; once that pass has run, late registrations replay it
    // for themselves. Registrations are main-thread (module loads + editor
    // startup), matching the rest of this registry.
    bool m_InspectorsRegistered = false;
};

} // namespace GameEngine::Editor
