#include "Editor/Registries/EditorMenuRegistry.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{
// Win32 menu commands carry a 16-bit id (LOWORD(wParam)); this range must
// stay clear of the built-in editor commands (0x1000/0x2000 utility items,
// 0x3000-0x30FF panel openers), the context-menu/UI-replay ids
// (0x4000-0x5Bxx), and the script items (0xA000-0xEFFF).
constexpr uint32_t kNativeMenuCmdFirst = 0x6000u;
constexpr uint32_t kNativeMenuCmdLast = 0x6FFFu;
// Folder context-menu items: next to the native range, clear of the same users.
constexpr uint32_t kDirectoryMenuCmdFirst = 0x7000u;
constexpr uint32_t kDirectoryMenuCmdLast = 0x70FFu;
// Asset menu items: next to the folder range.
constexpr uint32_t kAssetMenuCmdFirst = 0x7100u;
constexpr uint32_t kAssetMenuCmdLast = 0x71FFu;
} // namespace

EditorMenuRegistry& EditorMenuRegistry::Get()
{
    static EditorMenuRegistry s_Instance;
    return s_Instance;
}

ScopedSubscription EditorMenuRegistry::RegisterMenuItem(EditorMenuItemDescriptor descriptor)
{
    const int32_t index = AddMenuItem(std::move(descriptor));
    if (index < 0)
        return {};
    const size_t slot = static_cast<size_t>(index);
    const uint32_t generation = m_Items[slot].Generation;
    return ScopedSubscription(m_Keepalive, [this, slot, generation]() { RemoveMenuItem(slot, generation); });
}

int32_t EditorMenuRegistry::AddMenuItem(EditorMenuItemDescriptor descriptor)
{
    if (descriptor.Path.empty() || !descriptor.Action)
    {
        Logger::Log::Error("EditorMenuRegistry: rejecting menu item registration without {}",
                           descriptor.Path.empty() ? "a Path" : ("an Action ('" + descriptor.Path + "')"));
        return -1;
    }
    if (descriptor.Path.find('/') == std::string::npos)
    {
        Logger::Log::Error("EditorMenuRegistry: menu item '{}' needs at least \"Menu/Item\"; ignored",
                           descriptor.Path);
        return -1;
    }

    const auto samePath = [&](const Entry& existing) {
        return existing.Descriptor.Path == descriptor.Path;
    };
    const auto existing = std::find_if(m_Items.begin(), m_Items.end(), samePath);
    if (existing != m_Items.end())
    {
        // Replace-forward: the previous action's module DLL stays mapped for
        // the process lifetime, so swapping the descriptor is safe and the
        // stale action stops being dispatched. The command id stays stable —
        // a rebuilt toolbar and an un-rebuilt one dispatch the same item.
        if (existing->Descriptor.Action)
        {
            Logger::Log::Info("EditorMenuRegistry: menu item '{}' re-registered (module reload); "
                              "replacing forward",
                              descriptor.Path);
        }
        existing->Descriptor = std::move(descriptor);
        existing->Module = ECS::GetActiveRegistrationModule();
        ++existing->Generation;
        m_Dirty = true;
        return static_cast<int32_t>(existing - m_Items.begin());
    }
    const uint32_t id = kNativeMenuCmdFirst + static_cast<uint32_t>(m_Items.size());
    if (id > kNativeMenuCmdLast)
    {
        Logger::Log::Error("EditorMenuRegistry: native menu command range exhausted ({} items); "
                           "'{}' not registered",
                           m_Items.size(), descriptor.Path);
        return -1;
    }
    m_Items.push_back(Entry{std::move(descriptor), id, ECS::GetActiveRegistrationModule()});
    m_Dirty = true;
    return static_cast<int32_t>(m_Items.size() - 1);
}

void EditorMenuRegistry::RemoveMenuItem(size_t index, uint32_t generation)
{
    if (index >= m_Items.size() || m_Items[index].Generation != generation || !m_Items[index].Descriptor.Action)
        return;
    m_Items[index].Descriptor.Action = nullptr;
    m_Items[index].Module = {};
    m_Dirty = true;
}

std::vector<EditorMenuItemSnapshot> EditorMenuRegistry::Snapshot() const
{
    std::vector<EditorMenuItemSnapshot> out;
    out.reserve(m_Items.size());
    for (const Entry& entry : m_Items)
    {
        if (entry.Descriptor.Action)
            out.push_back(EditorMenuItemSnapshot{entry.CommandId, entry.Descriptor.Path, entry.Descriptor.Priority,
                                                 entry.Descriptor.ShortcutGroup, entry.Descriptor.ShortcutName,
                                                 entry.Descriptor.SeparatorBefore});
    }
    std::sort(out.begin(), out.end(),
              [](const EditorMenuItemSnapshot& a, const EditorMenuItemSnapshot& b) {
                  if (a.Priority != b.Priority)
                      return a.Priority < b.Priority;
                  return a.Path < b.Path;
              });
    return out;
}

bool EditorMenuRegistry::TryInvoke(uint32_t commandId) const
{
    const auto it = std::find_if(m_Items.begin(), m_Items.end(),
                                 [&](const Entry& e) { return e.CommandId == commandId; });
    if (it == m_Items.end() || !it->Descriptor.Action)
        return false;
    it->Descriptor.Action();
    return true;
}

void EditorMenuRegistry::RegisterDirectoryMenuItem(EditorDirectoryMenuItemDescriptor descriptor)
{
    if (descriptor.Path.empty() || !descriptor.Action)
    {
        Logger::Log::Error("EditorMenuRegistry: rejecting folder menu item registration without {}",
                           descriptor.Path.empty() ? "a Path" : ("an Action ('" + descriptor.Path + "')"));
        return;
    }
    const auto existing = std::find_if(m_DirectoryItems.begin(), m_DirectoryItems.end(),
                                       [&](const DirectoryEntry& e) { return e.Descriptor.Path == descriptor.Path; });
    if (existing != m_DirectoryItems.end())
    {
        existing->Descriptor = std::move(descriptor);
        existing->Module = ECS::GetActiveRegistrationModule();
        return;
    }
    const uint32_t id = kDirectoryMenuCmdFirst + static_cast<uint32_t>(m_DirectoryItems.size());
    if (id > kDirectoryMenuCmdLast)
    {
        Logger::Log::Error("EditorMenuRegistry: folder menu command range exhausted ({} items); '{}' not registered",
                           m_DirectoryItems.size(), descriptor.Path);
        return;
    }
    m_DirectoryItems.push_back(DirectoryEntry{std::move(descriptor), id, ECS::GetActiveRegistrationModule()});
}

std::vector<EditorDirectoryMenuItemSnapshot> EditorMenuRegistry::DirectoryMenuSnapshot() const
{
    std::vector<EditorDirectoryMenuItemSnapshot> out;
    out.reserve(m_DirectoryItems.size());
    for (const DirectoryEntry& entry : m_DirectoryItems)
    {
        if (entry.Descriptor.Action)
            out.push_back(EditorDirectoryMenuItemSnapshot{entry.CommandId, entry.Descriptor.Path,
                                                          entry.Descriptor.Priority, entry.Descriptor.Icon});
    }
    return out;
}

bool EditorMenuRegistry::TryInvokeDirectoryItem(
    uint32_t commandId, const std::filesystem::path& folder,
    const std::function<void(const std::filesystem::path& created)>& revealCreated,
    const std::function<void(std::string_view itemPath, const std::filesystem::path& folder)>& reportCreateFailed) const
{
    const auto it = std::find_if(m_DirectoryItems.begin(), m_DirectoryItems.end(),
                                 [&](const DirectoryEntry& e) { return e.CommandId == commandId; });
    if (it == m_DirectoryItems.end() || !it->Descriptor.Action)
        return false;
    // The Action can register items, which moves the entries: copy what is needed before it runs.
    const std::string itemPath = it->Descriptor.Path;
    const auto action = it->Descriptor.Action;
    const EditorMenuItemOutcome outcome = action(folder);
    if (outcome.IsCreateFailed())
    {
        if (reportCreateFailed)
            reportCreateFailed(itemPath, folder);
    }
    else if (!outcome.GetCreatedFile().empty() && revealCreated)
    {
        revealCreated(outcome.GetCreatedFile());
    }
    return true;
}

void EditorMenuRegistry::RegisterAssetMenuItem(EditorAssetMenuItemDescriptor descriptor)
{
    if (descriptor.Path.empty() || !descriptor.Action || !descriptor.AppliesTo)
    {
        Logger::Log::Error("EditorMenuRegistry: rejecting asset menu item registration without {}",
                           descriptor.Path.empty() ? "a Path"
                           : !descriptor.Action    ? ("an Action ('" + descriptor.Path + "')")
                                                   : ("an AppliesTo ('" + descriptor.Path + "')"));
        return;
    }
    const auto existing = std::find_if(m_AssetItems.begin(), m_AssetItems.end(),
                                       [&descriptor](const AssetEntry& e) { return e.Descriptor.Path == descriptor.Path; });
    if (existing != m_AssetItems.end())
    {
        existing->Descriptor = std::move(descriptor);
        existing->Module = ECS::GetActiveRegistrationModule();
        return;
    }
    const uint32_t id = kAssetMenuCmdFirst + static_cast<uint32_t>(m_AssetItems.size());
    if (id > kAssetMenuCmdLast)
    {
        Logger::Log::Error("EditorMenuRegistry: asset menu command range exhausted ({} items); '{}' not registered",
                           m_AssetItems.size(), descriptor.Path);
        return;
    }
    m_AssetItems.push_back(AssetEntry{std::move(descriptor), id, ECS::GetActiveRegistrationModule()});
}

std::vector<EditorAssetMenuItemSnapshot>
EditorMenuRegistry::AssetMenuSnapshot(std::span<const std::filesystem::path> files) const
{
    std::vector<EditorAssetMenuItemSnapshot> out;
    for (const AssetEntry& entry : m_AssetItems)
    {
        if (entry.Descriptor.Action && entry.Descriptor.AppliesTo(files))
            out.push_back(EditorAssetMenuItemSnapshot{entry.CommandId, entry.Descriptor.Path,
                                                      entry.Descriptor.Priority, entry.Descriptor.Icon});
    }
    return out;
}

bool EditorMenuRegistry::TryInvokeAssetItem(
    uint32_t commandId, std::span<const std::filesystem::path> files, UndoRedoService* undo,
    const std::function<void(const std::filesystem::path& created)>& revealCreated,
    const std::function<void(std::string_view itemPath, const std::filesystem::path& folder)>& reportCreateFailed) const
{
    const auto it = std::find_if(m_AssetItems.begin(), m_AssetItems.end(),
                                 [commandId](const AssetEntry& e) { return e.CommandId == commandId; });
    if (it == m_AssetItems.end() || !it->Descriptor.Action)
        return false;
    // The Action can register items, which moves the entries: copy what is needed before it runs.
    const std::string itemPath = it->Descriptor.Path;
    const auto action = it->Descriptor.Action;
    const EditorMenuItemOutcome outcome = action(files, undo);
    if (outcome.IsCreateFailed())
    {
        if (reportCreateFailed)
            reportCreateFailed(itemPath, files.empty() ? std::filesystem::path() : files.front().parent_path());
    }
    else if (!outcome.GetCreatedFile().empty() && revealCreated)
    {
        revealCreated(outcome.GetCreatedFile());
    }
    return true;
}

void EditorMenuRegistry::RegisterCommand(EditorCommandDescriptor descriptor)
{
    if (descriptor.CommandId == 0u || !descriptor.Invoke)
    {
        Logger::Log::Error("EditorMenuRegistry: rejecting command registration without {} (id {:#x})",
                           descriptor.CommandId == 0u ? "a CommandId" : "an Invoke",
                           descriptor.CommandId);
        return;
    }
    if ((descriptor.CommandId >= kNativeMenuCmdFirst && descriptor.CommandId <= kNativeMenuCmdLast) ||
        (descriptor.CommandId >= kDirectoryMenuCmdFirst && descriptor.CommandId <= kAssetMenuCmdLast))
    {
        Logger::Log::Error("EditorMenuRegistry: command id {:#x} lies in a range the registry assigns "
                           "({:#x}-{:#x} menu items, {:#x}-{:#x} folder menu items, {:#x}-{:#x} asset menu items); "
                           "pick an id outside them",
                           descriptor.CommandId, kNativeMenuCmdFirst, kNativeMenuCmdLast, kDirectoryMenuCmdFirst,
                           kDirectoryMenuCmdLast, kAssetMenuCmdFirst, kAssetMenuCmdLast);
        return;
    }

    const auto existing = std::find_if(m_Commands.begin(), m_Commands.end(), [&](const CommandEntry& e) {
        return e.Descriptor.CommandId == descriptor.CommandId;
    });
    if (existing != m_Commands.end())
    {
        existing->Descriptor = std::move(descriptor);
        existing->Module = ECS::GetActiveRegistrationModule();
        return;
    }
    m_Commands.push_back(CommandEntry{std::move(descriptor), ECS::GetActiveRegistrationModule()});
}

EditorCommandResult EditorMenuRegistry::InvokeCommand(uint32_t commandId, std::string* outError) const
{
    const auto it = std::find_if(m_Commands.begin(), m_Commands.end(), [&](const CommandEntry& e) {
        return e.Descriptor.CommandId == commandId;
    });
    if (it == m_Commands.end())
        return EditorCommandResult::NotFound;
    return it->Descriptor.Invoke(outError) ? EditorCommandResult::Succeeded : EditorCommandResult::Failed;
}

bool EditorMenuRegistry::ConsumeDirty()
{
    return std::exchange(m_Dirty, false);
}

std::size_t EditorMenuRegistry::PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;

    std::size_t purged = 0;
    for (Entry& entry : m_Items)
    {
        if (entry.Descriptor.Action && entry.Module.Matches(moduleId, generation))
        {
            entry.Descriptor.Action = nullptr;
            entry.Module = {};
            ++entry.Generation;
            m_Dirty = true;
            ++purged;
        }
    }
    for (DirectoryEntry& entry : m_DirectoryItems)
    {
        if (entry.Descriptor.Action && entry.Module.Matches(moduleId, generation))
        {
            entry.Descriptor.Action = nullptr;
            entry.Module = {};
            ++purged;
        }
    }
    for (AssetEntry& entry : m_AssetItems)
    {
        if (entry.Descriptor.Action && entry.Module.Matches(moduleId, generation))
        {
            entry.Descriptor.Action = nullptr;
            entry.Descriptor.AppliesTo = nullptr;
            entry.Module = {};
            ++purged;
        }
    }
    purged += std::erase_if(m_Commands, [moduleId, generation](const CommandEntry& entry)
                            { return entry.Module.Matches(moduleId, generation); });
    return purged;
}

void EditorMenuRegistry::AppendModulePins(std::string_view moduleId,
                                          std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    for (const Entry& entry : m_Items)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("menu item '" + entry.Descriptor.Path + "'");
    }
    for (const DirectoryEntry& entry : m_DirectoryItems)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("folder menu item '" + entry.Descriptor.Path + "'");
    }
    for (const AssetEntry& entry : m_AssetItems)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("asset menu item '" + entry.Descriptor.Path + "'");
    }
    for (const CommandEntry& entry : m_Commands)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("command " + std::to_string(entry.Descriptor.CommandId));
    }
}

} // namespace GameEngine::Editor
