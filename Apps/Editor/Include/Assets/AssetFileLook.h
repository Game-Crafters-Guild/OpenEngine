#pragma once

#include "AssetCore/AssetFileContent.h"

#include <chrono>
#include <filesystem>
#include <optional>

namespace GameEngine::Editor
{

/// What `file` holds now, when that is not `last`, the content that the editor read or wrote last (empty: the file was
/// not there). kUnreadableAssetFile for a file that does not read now, because nobody knows what a save would replace,
/// and kMissingAssetFile for one that is gone.
std::optional<AssetFileContent> FindChangedAssetFile(const std::filesystem::path& file,
                                                     const std::optional<AssetFileContent>& last);

/// Looks at one file after a report that another program changed it. It reads the file at kInterval until two reads agree,
/// so a file that the other program still writes or holds for a moment is no change yet. Main thread only.
class AssetFileLook
{
  public:
    static constexpr std::chrono::milliseconds kInterval{100};

    /// A report that the file changed. Each report begins again, so many reports in a row, such as those of a pull, cost
    /// one look.
    void Begin();
    bool IsActive() const { return m_Look.has_value(); }

    /// Call it once per frame while IsActive. True when the look has a result: `outChanged` is then what
    /// FindChangedAssetFile gives for `file` and `last`. A file that does not read gives kUnreadableAssetFile after a
    /// second, and the look goes on, so the change ends by itself when the file reads again.
    bool Update(const std::filesystem::path& file, const std::optional<AssetFileContent>& last,
                std::optional<AssetFileContent>& outChanged);

  private:
    struct Look
    {
        std::chrono::steady_clock::time_point Began;
        std::chrono::steady_clock::time_point Next;
        std::optional<AssetFileContent> Last; // of the read before
    };
    std::optional<Look> m_Look;
};

} // namespace GameEngine::Editor
