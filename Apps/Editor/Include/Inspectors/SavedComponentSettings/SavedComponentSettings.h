#pragma once

#include "Inspectors/SavedComponentSettings/ComponentSettings.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine::Editor
{
class SettingsStore;

/// The component settings of the open project, from its project settings file. Each entry has the name that a scene file
/// gives the component, not its type, so the entry of a component whose module is not loaded stays in the file. A
/// component can have two entries: its name in a scene file changes when another component gets the same short name.
/// Main thread.
class SavedComponentSettings
{
  public:
    static constexpr std::size_t kMaxPerName = 24;

    /// A disabled row of a menu and its tooltip. Both are empty when there is nothing to say.
    struct Notice
    {
        std::string Row;
        std::string Tooltip;
    };

    /// Reads the settings of the project in `workspaceRoot`. Another program can change the file, so each menu reads it
    /// again. When the file cannot be read, the settings from the last read stay. An empty path means that no project is
    /// open: there are no settings, and Add says so.
    void Read(const std::filesystem::path& workspaceRoot);

    /// The settings under each name of the component `typeId` (IsNameOfComponent), the oldest first. Valid until the
    /// next Read or Add.
    std::vector<const ComponentSettings*> Of(ECS::ComponentTypeId typeId) const;

    /// What the menu of the component `typeId` says about settings that Of leaves out, because they have a short name
    /// that several components have now.
    Notice DescribeHidden(ECS::ComponentTypeId typeId) const;

    /// Adds settings of the component `typeId`, with the next free name ("Setting 3"), to those that the file has now,
    /// and writes the file. The oldest settings under a name of a component go when it has more than kMaxPerName.
    /// False, with the reason in `outError`, when the file cannot be read or written: then nothing is added.
    bool Add(ECS::ComponentTypeId typeId, std::vector<std::string> lines, std::string& outError);

  private:
    struct Entry
    {
        std::string Component;
        std::vector<ComponentSettings> Items;
    };

    // False when the file cannot be read; m_Entries is then as before.
    bool ReadEntries(SettingsStore& store, std::string& outError);

    std::filesystem::path m_WorkspaceRoot;
    std::vector<Entry> m_Entries; // in the order of the names
};

} // namespace GameEngine::Editor
