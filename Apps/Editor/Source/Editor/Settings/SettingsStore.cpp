#include "Editor/Settings/SettingsStore.h"

#include "Editor/EditorPaths.h"
#include "Editor/Settings/SettingsFiles.h"
#include "Events/Event.h"

#include <utility>

namespace GameEngine::Editor
{
namespace fs = std::filesystem;

SettingsStore::SettingsStore(fs::path filePath)
    : m_FilePath(std::move(filePath))
{
    m_Json = nlohmann::json::object();
    SetSchemaVersion(1);
    m_LoadedJson = m_Json;
}

int SettingsStore::GetSchemaVersion() const
{
    try
    {
        if (m_Json.contains("schemaVersion") && m_Json["schemaVersion"].is_number_integer())
            return m_Json["schemaVersion"].get<int>();
    }
    catch (...)
    {
    }
    return 1;
}

void SettingsStore::SetSchemaVersion(int v)
{
    if (!m_Json.is_object())
        m_Json = nlohmann::json::object();
    m_Json["schemaVersion"] = v;
}

bool SettingsStore::Load(std::string* outError)
{
    if (m_FilePath.empty())
    {
        if (outError)
            *outError = "SettingsStore file path is empty";
        return false;
    }

    const bool isKnown = SettingsFiles::Read(m_FilePath, m_Json, outError);
    NoteLoaded();
    return isKnown;
}

bool SettingsStore::Save(std::string* outError)
{
    if (m_FilePath.empty())
    {
        if (outError)
            *outError = "SettingsStore file path is empty";
        return false;
    }

    nlohmann::json settings = m_Json.is_object() ? m_Json : nlohmann::json::object();
    if (!SettingsFiles::Write(m_FilePath, m_LoadedJson, settings, outError))
        return false;
    // Keys that other processes wrote must not read as removed by this store in the next Save.
    m_Json = std::move(settings);
    NoteLoaded();
    return true;
}

void SettingsStore::NoteLoaded()
{
    if (!m_Json.contains("schemaVersion"))
        SetSchemaVersion(1);
    m_LoadedJson = m_Json;
}

bool SettingsStore::Contains(std::string_view key) const
{
    if (!m_Json.is_object())
        return false;
    return m_Json.contains(std::string(key));
}

bool SettingsStore::Remove(std::string_view key)
{
    if (!m_Json.is_object())
        return false;
    return m_Json.erase(std::string(key)) > 0;
}

bool SettingsStore::TryGetBool(std::string_view key, bool& out) const
{
    try
    {
        const auto it = m_Json.find(std::string(key));
        if (it == m_Json.end() || !it->is_boolean())
            return false;
        out = it->get<bool>();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool SettingsStore::TryGetInt64(std::string_view key, int64_t& out) const
{
    try
    {
        const auto it = m_Json.find(std::string(key));
        if (it == m_Json.end() || !(it->is_number_integer() || it->is_number_unsigned()))
            return false;
        out = it->get<int64_t>();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool SettingsStore::TryGetDouble(std::string_view key, double& out) const
{
    try
    {
        const auto it = m_Json.find(std::string(key));
        if (it == m_Json.end() || !(it->is_number_float() || it->is_number_integer() || it->is_number_unsigned()))
            return false;
        out = it->get<double>();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool SettingsStore::TryGetString(std::string_view key, std::string& out) const
{
    try
    {
        const auto it = m_Json.find(std::string(key));
        if (it == m_Json.end() || !it->is_string())
            return false;
        out = it->get<std::string>();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

void SettingsStore::SetBool(std::string_view key, bool v)
{
    if (!m_Json.is_object())
        m_Json = nlohmann::json::object();
    m_Json[std::string(key)] = v;
}

void SettingsStore::SetInt64(std::string_view key, int64_t v)
{
    if (!m_Json.is_object())
        m_Json = nlohmann::json::object();
    m_Json[std::string(key)] = v;
}

void SettingsStore::SetDouble(std::string_view key, double v)
{
    if (!m_Json.is_object())
        m_Json = nlohmann::json::object();
    m_Json[std::string(key)] = v;
}

void SettingsStore::SetString(std::string_view key, std::string_view v)
{
    if (!m_Json.is_object())
        m_Json = nlohmann::json::object();
    m_Json[std::string(key)] = std::string(v);
}

void SettingsStore::SetJson(std::string_view key, const nlohmann::json& v)
{
    if (!m_Json.is_object())
        m_Json = nlohmann::json::object();
    m_Json[std::string(key)] = v;
}

SettingsStore OpenEditorPreferences()
{
    const EditorGlobalPaths g = GetEditorGlobalPaths();
    return SettingsStore(g.preferencesFile);
}

EventSubscription SubscribePreferencesRepaired(std::function<void()> load)
{
    return SettingsFiles::Repaired().Subscribe(
        [load = std::move(load)](const fs::path& file)
        {
            if (file == GetEditorGlobalPaths().preferencesFile)
                load();
        });
}

SettingsStore OpenProjectSettings(const fs::path& workspaceRoot)
{
    const EditorGlobalPaths g = GetEditorGlobalPaths();
    const EditorProjectPaths p = GetEditorProjectPaths(workspaceRoot, g);
    return SettingsStore(p.projectSettingsFile);
}

SettingsStore OpenUserProjectSettings(const fs::path& workspaceRoot)
{
    const EditorGlobalPaths g = GetEditorGlobalPaths();
    const EditorProjectPaths p = GetEditorProjectPaths(workspaceRoot, g);
    return SettingsStore(p.userProjectSettingsFile);
}

nlohmann::json ReadProjectSettingsGroup(const fs::path& workspaceRoot, std::string_view key)
{
    if (workspaceRoot.empty())
        return nlohmann::json::object();
    SettingsStore store = OpenProjectSettings(workspaceRoot);
    (void)store.Load();
    const auto group = store.Json().find(std::string(key));
    return group != store.Json().end() && group->is_object() ? *group : nlohmann::json::object();
}

} // namespace GameEngine::Editor
