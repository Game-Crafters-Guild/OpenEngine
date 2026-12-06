#pragma once

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{
struct RecordedFileOpen;

/// The Player's --file-open-list: records the files that the engine's shared file reader opens from Start to
/// destruction (FileOpenRecorder), and writes the list to the path once, at destruction.
class PlayerFileOpenList
{
public:
    /// Creates (or truncates) the file at `path` and starts the record. Nullopt, with the fix logged, when the file
    /// cannot be created. An empty `path` records and writes nothing.
    static std::optional<PlayerFileOpenList> Start(std::filesystem::path path, std::filesystem::path contentRoot);

    PlayerFileOpenList(PlayerFileOpenList&& other);
    ~PlayerFileOpenList();
    PlayerFileOpenList(const PlayerFileOpenList&) = delete;
    PlayerFileOpenList& operator=(const PlayerFileOpenList&) = delete;
    PlayerFileOpenList& operator=(PlayerFileOpenList&&) = delete;

    /// The text of the list, as UTF-8: two comment lines, then one "opens<TAB>bytes<TAB>path" line per file, sorted
    /// by path. A path under `contentRoot` is relative to it; another path stays absolute. Spellings of one file
    /// that are lexically equal after normalization are one line.
    static std::string Format(const std::vector<RecordedFileOpen>& files, const std::filesystem::path& contentRoot);

private:
    PlayerFileOpenList(std::filesystem::path path, std::filesystem::path contentRoot, std::ofstream file);

    std::filesystem::path m_Path;
    std::filesystem::path m_ContentRoot;
    std::ofstream m_File;
    // False for an empty path and in a moved-from list: the destructor then stops no record and writes nothing.
    bool m_Recording = false;
};

} // namespace GameEngine
