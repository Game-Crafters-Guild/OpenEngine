#pragma once

#include "AssetCore/AssetFileContent.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{
class Asset;

enum class SaveAnswer
{
    Saved,
    WriteFailed,
    FileChanged,    ///< the file holds something else than the copy in memory was made from
    FileUnreadable, ///< the file is there and does not read, so nobody knows what a save would delete
    NotLoaded,      ///< the file reads and does not load, so the asset does not hold what a save would delete
};

/// What a save of a file did. For each answer but Saved, `Reason` is the cause and what the file holds now, as for
/// FileSystem::PublishFile.
struct SaveResult
{
    SaveAnswer Answer = SaveAnswer::Saved;
    std::string Reason;

    bool operator==(SaveAnswer answer) const { return Answer == answer; }
};

/// Writes `bytes` as the whole of `file` (FileSystem::ReplaceFileContents) when the file still holds `opened`, and puts
/// the new content into `opened`. The two are compared last, when the new file is ready to take the place of the old
/// one. `opened` is empty for a file that was never read. A file that is gone has nothing to lose, so it is written.
/// Every other answer leaves the file and `opened` as they were. After a question to the user, `opened` is the content
/// that the question was about, also kUnreadableAssetFile.
[[nodiscard]] SaveResult SaveOver(const std::filesystem::path& file, std::optional<AssetFileContent>& opened,
                                  std::string_view bytes);

/// What a save of `asset` over its own file would answer now, without a write. Saved: nothing is in its way. Ask it
/// before an edit changes the asset in memory. The file is compared with what the asset holds of it
/// (Asset::KeepSourceContent).
[[nodiscard]] SaveResult CheckAssetSave(const Asset& asset);

/// Writes `bytes`, a saved form of `asset`, as the whole of `file`. For the asset's own file it asks CheckAssetSave and
/// then does SaveOver, also when `file` has other letters than the asset's path and is the same file by the rule of the
/// registry (AssetPaths::NormalizePathForMap). For another file it writes, unless the asset did not load.
[[nodiscard]] SaveResult ReplaceAssetFile(const Asset& asset, const std::filesystem::path& file,
                                          std::string_view bytes);

/// The answer NotLoaded with its reason, for a save that stops before ReplaceAssetFile.
SaveResult NotLoadedSaveResult();

/// What went wrong with a save of `file`, and the fix, for a log line or a notice. `retry` says what to do again after
/// it.
std::string DescribeFailedSave(const std::filesystem::path& file, const SaveResult& result, std::string_view retry);

/// True for Saved. Otherwise false, with one error line of DescribeFailedSave that starts with `kind`.
[[nodiscard]] bool LogFailedSave(std::string_view kind, const std::filesystem::path& file, const SaveResult& result);

} // namespace GameEngine
