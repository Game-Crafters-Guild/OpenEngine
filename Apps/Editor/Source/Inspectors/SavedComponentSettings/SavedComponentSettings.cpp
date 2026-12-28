#include "Inspectors/SavedComponentSettings/SavedComponentSettings.h"

#include "Editor/Settings/SettingsStore.h"
#include "Logger/Logger.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kSettingsKey = "inspector.savedComponentSettings";
constexpr std::string_view kNamePrefix = "Setting ";

// Nothing for an item that is not { "name": "...", "lines": ["...", ...] }.
std::optional<ComponentSettings> ReadItem(const nlohmann::json& item)
{
    if (!item.is_object())
        return std::nullopt;
    const auto name = item.find("name");
    const auto lines = item.find("lines");
    if (name == item.end() || !name->is_string() || lines == item.end() || !lines->is_array())
        return std::nullopt;
    ComponentSettings settings{name->get<std::string>(), {}};
    for (const nlohmann::json& line : *lines)
    {
        if (line.is_string())
            settings.Lines.push_back(line.get<std::string>());
    }
    return settings;
}

// The number of "Setting <number>". Later settings of a component have a higher one. 0 for another name.
std::uint64_t NumberOf(const ComponentSettings& settings)
{
    const std::string_view name = settings.Name;
    return name.starts_with(kNamePrefix) ? ParseUnsigned(name.substr(kNamePrefix.size())).value_or(0) : 0;
}
} // namespace

void SavedComponentSettings::Read(const std::filesystem::path& workspaceRoot)
{
    if (workspaceRoot != m_WorkspaceRoot)
    {
        m_WorkspaceRoot = workspaceRoot;
        m_Entries.clear();
    }
    if (workspaceRoot.empty())
        return;
    SettingsStore store = OpenProjectSettings(workspaceRoot);
    std::string error;
    if (!ReadEntries(store, error))
        Logger::Log::Warning("The saved component settings are not read: {}", error);
}

bool SavedComponentSettings::ReadEntries(SettingsStore& store, std::string& outError)
{
    if (!store.Load(&outError))
        return false;
    m_Entries.clear();
    const auto root = store.Json().find(kSettingsKey);
    if (root == store.Json().end() || !root->is_array())
        return true;

    for (const nlohmann::json& entry : *root)
    {
        const auto component = entry.is_object() ? entry.find("component") : entry.end();
        const auto items = entry.is_object() ? entry.find("items") : entry.end();
        if (component == entry.end() || !component->is_string() || items == entry.end() || !items->is_array())
            continue;
        Entry read{component->get<std::string>(), {}};
        for (const nlohmann::json& item : *items)
        {
            if (std::optional<ComponentSettings> settings = ReadItem(item))
                read.Items.push_back(std::move(*settings));
        }
        if (!read.Items.empty())
            m_Entries.push_back(std::move(read));
    }
    std::ranges::sort(m_Entries, {}, &Entry::Component);
    return true;
}

std::vector<const ComponentSettings*> SavedComponentSettings::Of(ECS::ComponentTypeId typeId) const
{
    std::vector<const ComponentSettings*> settings;
    for (const Entry& entry : m_Entries)
    {
        if (!IsNameOfComponent(entry.Component, typeId))
            continue;
        for (const ComponentSettings& item : entry.Items)
            settings.push_back(&item);
    }
    std::ranges::stable_sort(settings, {}, [](const ComponentSettings* item) { return NumberOf(*item); });
    return settings;
}

SavedComponentSettings::Notice SavedComponentSettings::DescribeHidden(ECS::ComponentTypeId typeId) const
{
    for (const Entry& entry : m_Entries)
    {
        const std::string unclear = Scene::SceneSchemaRegistry::DescribeUnclearName(entry.Component);
        if (unclear.empty() || !Scene::SceneSchemaRegistry::CanMean(entry.Component, typeId))
            continue;
        const std::string name = '"' + entry.Component + '"';
        return {FormatCount(entry.Items.size(), "Setting", "Settings") + " of " + name + " Not Shown",
                "Settings saved under the name " + name + " are kept, but not shown: " + unclear +
                    ". They come back when only one component has this name."};
    }
    return {};
}

bool SavedComponentSettings::Add(ECS::ComponentTypeId typeId, std::vector<std::string> lines, std::string& outError)
{
    if (m_WorkspaceRoot.empty())
    {
        outError = "No project is open. Open a project, then save the settings again.";
        return false;
    }
    SettingsStore store = OpenProjectSettings(m_WorkspaceRoot);
    std::string readError;
    if (!ReadEntries(store, readError))
    {
        outError = "The project settings file " + PathToNativeUtf8(store.GetFilePath()) +
                   " cannot be read. Repair it, then save the settings again. " + readError;
        return false;
    }

    // The settings under the other names count too: they can come back beside these.
    std::uint64_t lastNumber = 0;
    for (const Entry& entry : m_Entries)
    {
        if (!IsNameOfComponent(entry.Component, typeId) &&
            !Scene::SceneSchemaRegistry::CanMean(entry.Component, typeId))
            continue;
        for (const ComponentSettings& item : entry.Items)
            lastNumber = std::max(lastNumber, NumberOf(item));
    }

    std::vector<Entry> entries = m_Entries;
    const std::string_view component = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(typeId);
    auto entry = std::ranges::lower_bound(entries, component, {}, &Entry::Component);
    if (entry == entries.end() || entry->Component != component)
        entry = entries.insert(entry, Entry{std::string(component), {}});
    std::vector<ComponentSettings>& items = entry->Items;
    items.push_back({std::string(kNamePrefix) + std::to_string(lastNumber + 1), std::move(lines)});
    if (items.size() > kMaxPerName)
        items.erase(items.begin(), items.end() - kMaxPerName);

    nlohmann::json root = nlohmann::json::array();
    for (const Entry& written : entries)
    {
        nlohmann::json settings = nlohmann::json::array();
        for (const ComponentSettings& item : written.Items)
            settings.push_back({{"name", item.Name}, {"lines", item.Lines}});
        root.push_back({{"component", written.Component}, {"items", std::move(settings)}});
    }
    store.SetJson(kSettingsKey, root);
    if (!store.Save(&outError))
        return false;
    m_Entries = std::move(entries);
    return true;
}

} // namespace GameEngine::Editor
