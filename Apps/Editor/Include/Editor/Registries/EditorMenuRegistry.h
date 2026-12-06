#pragma once

#include "ECS/ModuleRegistration.h"
#include "Types/ScopedSubscription.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
class EditorModuleRegistries;

// What a package module registers to add a native toolbar menu item — the
// native sibling of the script-driven ScriptMenuRegistry items. Path is a
// '/'-separated menu path with at least "Menu/Item" (e.g. "Tools/Import
// Unity Package..."); intermediate segments become submenus, seeded with the
// editor's built-in menus so packages extend rather than duplicate them.
struct EditorMenuItemDescriptor
{
    std::string Path;
    int32_t Priority = 0; // lower sorts first among native items; ties by Path
    std::function<void()> Action;
    // The Shortcuts catalog entry (group, name) whose binding the item shows; empty for none.
    std::string ShortcutGroup;
    std::string ShortcutName;
    // Draws a separator line above the item in its menu.
    bool SeparatorBefore = false;
};

// Snapshot row the toolbar build consumes: the registry owns command-id
// assignment (a range disjoint from built-in and script commands) and the
// toolbar dispatches ids back through TryInvoke.
struct EditorMenuItemSnapshot
{
    uint32_t CommandId = 0;
    std::string Path;
    int32_t Priority = 0;
    std::string ShortcutGroup;
    std::string ShortcutName;
    bool SeparatorBefore = false;
};

/// What a folder menu item's Action did. It has no default: an Action returns one of the three factories, so an item
/// cannot report a failed create, or hide one, by leaving a field at its default.
class EditorDirectoryItemOutcome
{
  public:
    /// The item wrote `file` in the folder; the Assets panel selects it and starts its rename. An empty `file` is a
    /// failed create, so an item can pass on the path of a create function that returns an empty path on a failure.
    static EditorDirectoryItemOutcome Created(std::filesystem::path file)
    {
        const bool failed = file.empty();
        return EditorDirectoryItemOutcome(std::move(file), failed);
    }
    /// The item did its work and has no file to show, for example because it queued work.
    static EditorDirectoryItemOutcome NoFile() { return EditorDirectoryItemOutcome({}, false); }
    /// The item had to write a file and wrote none. The Assets panel tells the user that the item was not created in
    /// the folder and that the Log has the details; the item logs the cause and the fix as an error.
    static EditorDirectoryItemOutcome CreateFailed() { return EditorDirectoryItemOutcome({}, true); }

    /// The file to show; empty after NoFile and after a failed create.
    const std::filesystem::path& GetCreatedFile() const { return m_CreatedFile; }
    /// True after CreateFailed and after Created with an empty path: the panel then reports the failed create.
    bool IsCreateFailed() const { return m_CreateFailed; }

  private:
    EditorDirectoryItemOutcome(std::filesystem::path createdFile, bool createFailed)
        : m_CreatedFile(std::move(createdFile)), m_CreateFailed(createFailed)
    {
    }

    std::filesystem::path m_CreatedFile;
    bool m_CreateFailed;
};

/// An item of the Assets panel's folder context menu. Path is its place there ("Item" or "Submenu/Item"); Icon is an
/// EditorIcons path or empty. Action receives the folder the menu was opened on and returns what it did.
struct EditorDirectoryMenuItemDescriptor
{
    std::string Path;
    // The folder menu sorts by (priority, path). The built-in Create rows sit at -1100 to -954, the other rows at 0
    // and 50.
    int32_t Priority = 0;
    std::string Icon;
    std::function<EditorDirectoryItemOutcome(const std::filesystem::path& folder)> Action;
};

// Snapshot row the folder context menu consumes; the registry assigns the ids.
struct EditorDirectoryMenuItemSnapshot
{
    uint32_t CommandId = 0;
    std::string Path;
    int32_t Priority = 0;
    std::string Icon;
};

// A command reached by a fixed id instead of a menu path: UI replay and the
// debug server's execute_command drive it (the ids live in
// Automation/UiReplayCommandIds.h). The owner of the feature registers it, so
// the dispatch site never names the feature. Invoke returns false and fills
// outError (when non-null) on failure.
struct EditorCommandDescriptor
{
    uint32_t CommandId = 0;
    std::function<bool(std::string* outError)> Invoke;
};

enum class EditorCommandResult
{
    NotFound,
    Succeeded,
    Failed,
};

// Registration is main-thread (module loads + editor startup), matching the
// other editor registries. Module lifetime is loud no-unload: a module
// rebuild re-registers under the same Path and the NEW descriptor wins
// (replace-forward, command id kept stable).
class EditorMenuRegistry
{
public:
    static EditorMenuRegistry& Get();

    // The item lives while the returned handle lives. Destroying the handle removes the
    // item and keeps its command id for a later registration under the same Path. A later
    // registration under the same Path replaces the item; the old handle then removes nothing.
    [[nodiscard]] ScopedSubscription RegisterMenuItem(EditorMenuItemDescriptor descriptor);

    std::vector<EditorMenuItemSnapshot> Snapshot() const;

    // Toolbar command dispatch. Returns false when the id is not a native
    // menu command (the caller falls through to the script registry).
    bool TryInvoke(uint32_t commandId) const;

    // Folder context-menu items. A same-Path registration replaces forward and
    // keeps its command id, like a toolbar item.
    void RegisterDirectoryMenuItem(EditorDirectoryMenuItemDescriptor descriptor);
    std::vector<EditorDirectoryMenuItemSnapshot> DirectoryMenuSnapshot() const;
    // Runs the folder item registered under commandId on `folder`. The file of a Created outcome goes
    // to `revealCreated`; a failed create sends the item's Path and `folder` to `reportCreateFailed`.
    // Either callback may be empty. Returns false when the id is not a registered folder item.
    bool TryInvokeDirectoryItem(
        uint32_t commandId, const std::filesystem::path& folder,
        const std::function<void(const std::filesystem::path& created)>& revealCreated,
        const std::function<void(std::string_view itemPath, const std::filesystem::path& folder)>& reportCreateFailed)
        const;

    // Fixed-id commands. A same-id registration replaces forward, like a
    // same-Path menu item. Ids inside the native menu range are rejected
    // loudly: the registry assigns those.
    void RegisterCommand(EditorCommandDescriptor descriptor);

    // Runs the fixed-id command registered under commandId. NotFound leaves
    // outError untouched so the caller can try its other dispatchers.
    EditorCommandResult InvokeCommand(uint32_t commandId, std::string* outError) const;

    // True once after any registration since the last consume; the editor
    // polls this to rebuild the native toolbar (packages load at project
    // open, long after the toolbar first builds).
    bool ConsumeDirty();

    // C12 editor-kind unload refusal diagnostics: menu actions hold module
    // code and pin the module's images mapped.
    void AppendModulePins(std::string_view moduleId, std::vector<std::string>& outPins) const;

private:
    friend class EditorModuleRegistries;

    EditorMenuRegistry() = default;

    /// Drops every toolbar item, folder item and command stamped with `{moduleId, generation}`
    /// before an aborted module image is unmapped. Command ids stay reserved in place.
    std::size_t PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation);

    struct Entry
    {
        EditorMenuItemDescriptor Descriptor;
        uint32_t CommandId = 0;
        ECS::ModuleRegistrationStamp Module;
        // Changes at each registration under this Path, so a stale handle removes nothing.
        uint32_t Generation = 0;
    };

    // Returns the entry's index, or -1 when the registration is refused.
    int32_t AddMenuItem(EditorMenuItemDescriptor descriptor);
    void RemoveMenuItem(size_t index, uint32_t generation);

    // Command ids are kNativeMenuCmdFirst + index: entries are never erased.
    // A removed item keeps its Path and id with an empty Action, so the index
    // is a stable, collision-free assignment.
    std::vector<Entry> m_Items;
    // Handles check this before they remove an item, so a handle that outlives the registry does nothing.
    std::shared_ptr<int> m_Keepalive = std::make_shared<int>(0);

    struct DirectoryEntry
    {
        EditorDirectoryMenuItemDescriptor Descriptor;
        uint32_t CommandId = 0;
        ECS::ModuleRegistrationStamp Module;
    };
    std::vector<DirectoryEntry> m_DirectoryItems;

    struct CommandEntry
    {
        EditorCommandDescriptor Descriptor;
        ECS::ModuleRegistrationStamp Module;
    };
    std::vector<CommandEntry> m_Commands;

    bool m_Dirty = false;
};

} // namespace GameEngine::Editor
