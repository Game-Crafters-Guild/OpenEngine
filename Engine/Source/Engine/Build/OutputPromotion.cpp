#include "Engine/Build/OutputPromotion.h"

#include "Engine/Build/DirectoryCopy.h"
#include "FileSystem/RenameWithRetry.h"
#include "Scripting/PathResolver.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;

namespace GameEngine {

namespace {

constexpr const char* kCancelledKeepingPrevious = "Build cancelled; the previous output was kept";
constexpr const char* kCancelled = "Build cancelled";

bool IsCancelled(const std::function<bool()>& shouldCancel)
{
    return shouldCancel && shouldCancel();
}

// The system message without its trailing period, for use inside a sentence.
std::string ErrorText(const std::error_code& ec)
{
    std::string text = ec.message();
    while (!text.empty() && (text.back() == '.' || std::isspace(static_cast<unsigned char>(text.back()))))
        text.pop_back();
    return text;
}

// `path` for a message, with only the native separator: a saved folder setting can use '/' on Windows.
std::string ShownPath(const fs::path& path)
{
    return PathToNativeUtf8(path.lexically_normal());
}

// The folder that `output` names, with no trailing separator, so that `concat` makes a name beside the folder, not
// in it. A drive root keeps its separator and has no file name.
fs::path WithoutTrailingSeparator(const fs::path& output)
{
    const fs::path folder = output.lexically_normal();
    return folder.has_filename() ? folder : folder.parent_path();
}

void RestoreBackup(const fs::path& backup, const fs::path& output, std::vector<std::string>& errors)
{
    std::error_code ec;
    fs::rename(backup, output, ec);
    if (ec)
        errors.push_back("Previous output remains recoverable at: " + ShownPath(backup));
}

// Deletes the replaced output after a successful promotion. It is renamed to
// `discard` first: a file another process has mapped (a loaded DLL) can
// survive the delete, and what survives must not look like an interrupted
// promotion's backup, which blocks the next build.
void DeleteReplacedOutput(const fs::path& backup, const fs::path& discard, std::vector<std::string>& warnings)
{
    std::error_code ec;
    fs::rename(backup, discard, ec);
    const fs::path& replaced = ec ? backup : discard;
    fs::remove_all(replaced, ec);
    if (ec)
        warnings.push_back("Could not delete all of the replaced output at " + ShownPath(replaced) +
                           "; a program may still be using a file in it");
}

constexpr std::string_view kRecordFileName = "export-record.json";
constexpr const char* kRecordEntriesKey = "entries";
constexpr std::size_t kNamedEntryLimit = 3;
constexpr std::string_view kReplacesTheFolder = ", and an export replaces the whole folder";
constexpr std::string_view kMoveTheFilesOut = "Move those files out, or choose another build path";
constexpr std::string_view kDeleteTheOldExport =
    "Move out any files of yours, delete the old export, or choose another build path";
constexpr std::string_view kChooseAnotherPath = "Choose another build path";
// A file that every export writes at the top of its folder: game.config (desktop) or player-manifest.json (Web).
constexpr std::array<std::string_view, 2> kExportMarkFiles = {"game.config", "player-manifest.json"};

// Files that a file manager writes into the folders that it shows.
constexpr std::array<std::string_view, 3> kFolderViewFiles = {"desktop.ini", "Thumbs.db", ".DS_Store"};
// Files that the game writes beside its executable when it runs from the folder.
constexpr std::array<std::string_view, 1> kRunTimeFiles = {ScriptingPaths::kHostTraceFileName};

// True for the entry `name` of `folder` when no export records it but the next export may replace it: a regular
// file (not a folder or a link) with the exact name of a file manager's file or of a file that the game writes.
bool IsFileOfTheSystem(const fs::path& folder, std::string_view name)
{
    const auto matches = [name](std::string_view file) { return EqualsIgnoreCase(name, file); };
    if (!std::ranges::any_of(kFolderViewFiles, matches) && !std::ranges::any_of(kRunTimeFiles, matches))
        return false;
    std::error_code ec;
    return fs::is_regular_file(fs::symlink_status(folder / PathFromUtf8(name), ec));
}

// The UTF-8 names of the entries at the top of `folder`, sorted. Empty with `ec` set when the folder cannot be read.
std::vector<std::string> TopLevelNames(const fs::path& folder, std::error_code& ec)
{
    std::vector<std::string> names;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        names.push_back(PathToUtf8(it->path().filename()));
    if (ec)
        return {};
    std::ranges::sort(names);
    return names;
}

// The entry names of the record in `folder`, or nothing when the record cannot be read.
std::optional<FlatSet<std::string>> ReadRecordedNames(const fs::path& folder)
{
    std::ifstream file(folder / PathFromUtf8(kRecordFileName), std::ios::binary);
    if (!file)
        return std::nullopt;
    const nlohmann::json record = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
    if (!record.is_object() || !record.contains(kRecordEntriesKey) || !record[kRecordEntriesKey].is_array())
        return std::nullopt;
    FlatSet<std::string> names;
    for (const nlohmann::json& entry : record[kRecordEntriesKey])
    {
        if (!entry.is_string())
            return std::nullopt;
        names.Insert(entry.get<std::string>());
    }
    return names;
}

// Up to kNamedEntryLimit of `names`, then how many more there are: "a, b, c, and 2 more".
std::string ListSomeEntries(const std::vector<std::string>& names)
{
    const std::size_t shown = std::min(names.size(), kNamedEntryLimit);
    const std::vector<std::string_view> listed(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(shown));
    if (shown == names.size())
        return Join(listed, ", ", shown > 2 ? ", and " : " and ");
    return Join(listed, ", ") + ", and " + std::to_string(names.size() - shown) + " more";
}

// The reason first, so that a status line of one line shows it, then the fix, then the folder.
std::string RefuseFolder(const fs::path& output, std::string_view reason, std::string_view fix)
{
    return std::string(reason) + ". " + std::string(fix) + ": '" + ShownPath(output) + "'";
}

std::string RefuseFilesThatNoExportWrote(const fs::path& output, const std::vector<std::string>& names)
{
    return RefuseFolder(output,
                        "The build folder holds files that no export wrote (" + ListSomeEntries(names) + ")" +
                            std::string(kReplacesTheFolder),
                        kMoveTheFilesOut);
}

// Writes the export record into `folder`: the names of the entries at the top of `folder`.
bool WriteExportRecord(const fs::path& folder, std::string& error)
{
    std::error_code ec;
    std::vector<std::string> names = TopLevelNames(folder, ec);
    if (ec)
    {
        error = "Cannot read the finished export in '" + ShownPath(folder) + "' (" + ErrorText(ec) + ")";
        return false;
    }
    std::erase(names, kRecordFileName);

    const fs::path recordPath = folder / PathFromUtf8(kRecordFileName);
    std::ofstream file(recordPath, std::ios::binary | std::ios::trunc);
    file << nlohmann::json{{kRecordEntriesKey, names}}.dump(2) << '\n';
    file.close();
    if (!file)
    {
        error = "Cannot write the export record '" + ShownPath(recordPath) +
                "'. Check that the drive has free space and that the folder is writable, then export again.";
        return false;
    }
    return true;
}

} // namespace

// Invariant: when this returns false, `output` holds what it held before the
// call and `staging` still holds the candidate. The one exception is a backup
// that cannot be moved back, which is reported with its path. `.previous`
// exists only while a promotion is in progress; `.discard` is a replaced
// output that may be deleted at any time.
bool PromoteBuildOutput(const fs::path& staging,
                        const fs::path& outputAsWritten,
                        std::vector<std::string>& errors,
                        std::vector<std::string>& warnings,
                        const std::function<bool()>& shouldCancel)
{
    const fs::path output = WithoutTrailingSeparator(outputAsWritten);
    const fs::path backup = fs::path(output).concat(".previous");
    const fs::path discard = fs::path(output).concat(".discard");
    std::error_code ec;
    fs::remove_all(discard, ec);
    if (fs::exists(backup, ec))
    {
        errors.push_back("A build stopped while replacing " + ShownPath(output) +
                         ", so that folder may be incomplete. The game it was replacing is in " +
                         ShownPath(backup) + ". Move that folder back or delete it, then build again.");
        return false;
    }
    if (!fs::is_directory(staging, ec))
    {
        errors.push_back("Cannot promote completed output: " + ShownPath(staging) + " is missing");
        return false;
    }

    const bool hadOutput = fs::exists(output, ec);
    if (hadOutput && !FileSystem::RenameWithRetry(output, backup, shouldCancel, ec))
    {
        errors.push_back(IsCancelled(shouldCancel)
                             ? std::string(kCancelledKeepingPrevious)
                             : "Cannot replace " + ShownPath(output) + ": a file in it is in use (" + ErrorText(ec) +
                                   "). Close the running game or any program using files in that folder, then "
                                   "build again.");
        return false;
    }

    if (!FileSystem::RenameWithRetry(staging, output, shouldCancel, ec))
    {
        if (IsCancelled(shouldCancel))
        {
            errors.push_back(hadOutput ? kCancelledKeepingPrevious : kCancelled);
            if (hadOutput)
                RestoreBackup(backup, output, errors);
            return false;
        }
        const std::string renameError = ErrorText(ec);
        std::error_code copyEc;
        if (!CopyDirectoryKeepingLinks(staging, output, copyEc, shouldCancel))
        {
            if (copyEc)
                errors.push_back("Cannot promote completed output: " + renameError + "; copy failed: " +
                                 ErrorText(copyEc));
            else
                errors.push_back(hadOutput ? kCancelledKeepingPrevious : kCancelled);
            std::error_code cleanupEc;
            fs::remove_all(output, cleanupEc);
            if (hadOutput)
                RestoreBackup(backup, output, errors);
            return false;
        }
        fs::remove_all(staging, ec);
        if (ec)
            warnings.push_back("Output was copied; could not remove the staging directory: " + ShownPath(staging));
    }

    if (hadOutput)
        DeleteReplacedOutput(backup, discard, warnings);
    return true;
}

fs::path ExportStagingFolder(const fs::path& output)
{
    return WithoutTrailingSeparator(output).concat(".staging");
}

bool PromoteFinishedExport(const fs::path& staging,
                           const fs::path& output,
                           std::vector<std::string>& errors,
                           std::vector<std::string>& warnings,
                           const std::function<bool()>& shouldCancel)
{
    // A program can write into the output folder while the export runs, so the check runs again here.
    if (std::string refusal = DescribeUnrecordedEntriesRefusal(output); !refusal.empty())
    {
        errors.push_back(std::move(refusal));
        errors.push_back("The finished build is in '" + ShownPath(staging) + "'. The next export replaces that folder.");
        return false;
    }
    if (std::string recordError; !WriteExportRecord(staging, recordError))
    {
        errors.push_back(std::move(recordError));
        return false;
    }
    return PromoteBuildOutput(staging, output, errors, warnings, shouldCancel);
}

std::string DescribeUnrecordedEntriesRefusal(const fs::path& output)
{
    // The staging folder and the replaced output are named beside the folder, so the folder must have a name.
    const fs::path folderName = WithoutTrailingSeparator(output).filename();
    if (folderName.empty() || folderName == "." || folderName == "..")
        return RefuseFolder(output,
                            "The build path is the root of a drive or has no folder name" +
                                std::string(kReplacesTheFolder),
                            "Add the name of a new folder to the build path");
    std::error_code ec;
    const fs::file_status status = fs::status(output, ec);
    if (status.type() == fs::file_type::not_found)
        return {};
    if (!ec && !fs::is_directory(status))
        return RefuseFolder(output, "The build path names a file, not a folder", kChooseAnotherPath);
    std::vector<std::string> names = ec ? std::vector<std::string>() : TopLevelNames(output, ec);
    if (ec)
        return RefuseFolder(output, "The entries of the build folder cannot be read (" + ErrorText(ec) + ")",
                            kChooseAnotherPath);
    std::erase_if(names, [&output](const std::string& name) { return IsFileOfTheSystem(output, name); });
    if (names.empty())
        return {};

    if (std::ranges::find(names, kRecordFileName) == names.end())
    {
        const bool earlierExport = std::ranges::any_of(names, [](const std::string& name) {
            return std::ranges::find(kExportMarkFiles, name) != kExportMarkFiles.end();
        });
        if (earlierExport)
            return RefuseFolder(output,
                                "The build folder holds an export made by an earlier version, with no export record" +
                                    std::string(kReplacesTheFolder),
                                kDeleteTheOldExport);
        return RefuseFilesThatNoExportWrote(output, names);
    }

    const std::optional<FlatSet<std::string>> recorded = ReadRecordedNames(output);
    if (!recorded)
        return RefuseFolder(output,
                            "The export record of the build folder (" + std::string(kRecordFileName) +
                                ") cannot be read, so the export cannot tell its own files from others",
                            kDeleteTheOldExport);
    std::erase_if(names, [&recorded](const std::string& name) {
        return name == kRecordFileName || recorded->Contains(name);
    });
    if (names.empty())
        return {};
    return RefuseFilesThatNoExportWrote(output, names);
}

} // namespace GameEngine
