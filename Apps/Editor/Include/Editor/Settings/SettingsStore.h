#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace GameEngine
{
class EventSubscription;
}

namespace GameEngine::Editor
{
// The settings of one JSON file. Several editors share a file, so Save writes only the top-level keys that this store
// set or removed since Load, into what the file holds then. For one key, the last writer wins.
// A file with merge markers, or with text that is no JSON, is never written: SettingsFiles keeps the changes until a
// person has repaired it.
class SettingsStore
{
  public:
    explicit SettingsStore(std::filesystem::path filePath);

    const std::filesystem::path& GetFilePath() const { return m_FilePath; }

    // Takes the settings of the file; a missing file has none. For a broken file, those from before the break, with
    // the changes that wait, and then `outError` has the reason. False when nobody knows them: the store then has only
    // the changes that wait. A list or a group made from them is safe to save, because the value of the repaired file
    // stays. Who keeps settings in memory loads them again after the repair (SettingsFiles::Repaired).
    bool Load(std::string* outError = nullptr);

    // Writes the changes since Load with one rename, and takes what the file then holds. Equal bytes are not written.
    // True also when the changes wait for the repair of a broken file. False, with the file as before, when it cannot
    // be read or written.
    bool Save(std::string* outError = nullptr);

    // Direct JSON access (advanced use).
    nlohmann::json& Json() { return m_Json; }
    const nlohmann::json& Json() const { return m_Json; }

    // Common helpers.
    bool Contains(std::string_view key) const;
    bool Remove(std::string_view key);

    bool TryGetBool(std::string_view key, bool& out) const;
    bool TryGetInt64(std::string_view key, int64_t& out) const;
    bool TryGetDouble(std::string_view key, double& out) const;
    bool TryGetString(std::string_view key, std::string& out) const;

    void SetBool(std::string_view key, bool v);
    void SetInt64(std::string_view key, int64_t v);
    void SetDouble(std::string_view key, double v);
    void SetString(std::string_view key, std::string_view v);
    void SetJson(std::string_view key, const nlohmann::json& v);

    // Schema version helpers.
    int GetSchemaVersion() const;
    void SetSchemaVersion(int v);

  private:
    void NoteLoaded();

    std::filesystem::path m_FilePath;
    nlohmann::json m_Json;
    // m_Json after the last Load or Save.
    nlohmann::json m_LoadedJson;
};

// High-level conventions (paths only; callers decide whether/when to load/save).
SettingsStore OpenEditorPreferences();
// Calls `load` when the editor preferences are right again after a break, with settings that the stores did not have.
// Each owner that keeps some of them and saves them together needs it: its next save would else put the values from
// before into the repaired file.
[[nodiscard]] EventSubscription SubscribePreferencesRepaired(std::function<void()> load);
SettingsStore OpenProjectSettings(const std::filesystem::path& workspaceRoot);
SettingsStore OpenUserProjectSettings(const std::filesystem::path& workspaceRoot);

// The settings below `key` ("rendering") of the project; an empty object when there are none. A page reads with this
// what it writes back, and never the file itself: a broken file has no values, so the page would save its defaults.
nlohmann::json ReadProjectSettingsGroup(const std::filesystem::path& workspaceRoot, std::string_view key);

} // namespace GameEngine::Editor
