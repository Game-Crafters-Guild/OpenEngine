#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace GameEngine {

/// Replaces `output` with the completed build in `staging`.
///
/// The previous output is moved aside to `<output>.previous` and deleted only
/// once the new output is complete; no copy of it is kept. What cannot be
/// deleted then is left in `<output>.discard` and cleared by the next
/// promotion. A `<output>.previous` left by an interrupted promotion blocks
/// the next one until the user resolves it.
///
/// The move of `staging` is retried briefly (a scanner or indexer can hold a
/// freshly written file without delete sharing), then falls back to a copy.
/// `shouldCancel` is polled before each rename attempt and between copied
/// entries.
///
/// Returns false with a message in `errors` when the new output could not be
/// put in place. Cleanup that fails after a successful promotion (the backup,
/// or staging after a copy) is reported in `warnings`.
bool PromoteBuildOutput(const std::filesystem::path& staging,
                        const std::filesystem::path& output,
                        std::vector<std::string>& errors,
                        std::vector<std::string>& warnings,
                        const std::function<bool()>& shouldCancel = {});

/// The folder that an export writes before it replaces `output`: `<output>.staging`, beside `output`, also when
/// `output` ends in a separator.
std::filesystem::path ExportStagingFolder(const std::filesystem::path& output);

/// The last steps of an export whose finished build is in `staging`. It checks `output` again
/// (DescribeUnrecordedEntriesRefusal), because a program can write into it while the export runs. Then it writes
/// the export record into `staging` (the names of the entries at its top, in `export-record.json`), so the next
/// export can tell its own entries from the entries of the user. Then PromoteBuildOutput replaces `output`.
///
/// Returns false with the reason in `errors`. After a refusal, `output` is as it was and the finished build stays
/// in `staging`; the next export replaces `staging`.
bool PromoteFinishedExport(const std::filesystem::path& staging,
                           const std::filesystem::path& output,
                           std::vector<std::string>& errors,
                           std::vector<std::string>& warnings,
                           const std::function<bool()>& shouldCancel = {});

/// Empty when an export may replace `output`: the folder does not exist, holds nothing, or holds a previous
/// export and nothing else. Else the refusal: the reason first (a drive root or a path with no folder name, up to
/// three entries that no export wrote, an export of an earlier version with no record, or a record that cannot be
/// read), then the fix, then the folder.
/// Only reads `output`.
///
/// The files of a file manager (`desktop.ini`, `Thumbs.db`, `.DS_Store`) and the script host's trace file, which a
/// development export writes when it runs from the folder, do not cause a refusal. The next export replaces them.
std::string DescribeUnrecordedEntriesRefusal(const std::filesystem::path& output);

} // namespace GameEngine
