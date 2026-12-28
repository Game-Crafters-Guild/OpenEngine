#pragma once

#include "Events/Event.h"
#include "Types/Types.h"

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

/// The files below SettingsStore, as this process knows them. A file that is broken (it has merge markers or does not
/// parse) is never written: its changes wait in memory until a person repairs it. Any thread can read and write. The
/// rest is for the main thread.
namespace GameEngine::Editor::SettingsFiles
{

enum class Fault : uint8
{
    MergeMarkers,
    NotJson,
    Unreadable, // another program holds the file, or this user may not read it
    Unwritable, // the file is right, but the system refuses to write the changes that waited for it
};

/// A file that the editor cannot read, or that cannot get the changes that waited for its repair.
struct BrokenFile
{
    std::filesystem::path File;
    Fault Why{};
    /// Where a person corrects it: "line 12", or "line 3, column 7: " and the reason. For Unwritable, the reason.
    std::string Place;
    /// The stores have the settings from before the break. Else they have only the changes that wait.
    bool KnowsSettings = false;
    /// Changes of settings wait for the repair.
    bool HasChanges = false;
};

/// Gives `settings` what `file` holds; nothing for a missing file. For a broken file it gives the settings that the
/// process read last, or those of the first side of the merge, with the changes that wait. False when it knows none.
/// `outError`, when given, gets the reason for each broken file, also with a true answer.
bool Read(const std::filesystem::path& file, nlohmann::json& settings, std::string* outError);

/// Puts the keys that differ between `before` and `settings` into `file`, under a lock that other editors take too,
/// and gives `settings` what the file then holds. True also when the changes wait: for the repair of a broken file, or
/// for the next TryAgain when the file was not readable at first and is now. False when the file cannot be read or
/// written; it is as before then.
bool Write(const std::filesystem::path& file, const nlohmann::json& before, nlohmann::json& settings,
           std::string* outError);

/// Each broken file that a person must repair.
std::vector<BrokenFile> ListBroken();

/// What a person does about `broken`, and what the editor does until then.
std::string Describe(const BrokenFile& broken);

/// Reads each broken file again that changed since the last look. One that is right gets the changes that wait. A value
/// that the file has now, and that is not the one from before the change, stays. Gives a text for each file that did
/// not take all changes; the log has it too.
std::vector<std::string> TryAgain();

/// TryAgain for each broken file, also for one that did not change: a person asks for it.
std::vector<std::string> TryAgainNow();

/// Copies the broken `file` to a free name, `outOldFile`, and replaces it by one with only the changes that wait. A
/// file that a person repaired in the meantime stays: `outOldFile` is empty, and `outText` has the text of TryAgain.
/// False, with the reason and the fix in `outText`, when the system refuses it; nothing is lost then.
bool StartWithDefaults(const std::filesystem::path& file, std::filesystem::path& outOldFile, std::string& outText);

/// Writes only the changes that wait for `file` into a new file beside it, `outNewFile`, and forgets them.
bool WriteChangesApart(const std::filesystem::path& file, std::filesystem::path& outNewFile, std::string& outError);

/// Forgets each broken file for which no change waits. The next read of one finds it again.
void ForgetUnchanged();

/// Forgets each broken file and the changes that wait.
void ForgetBroken();

/// The path of a file that is right again, or new, with settings that the stores did not have. Who holds a copy of its
/// settings loads them again. Raised by TryAgain and StartWithDefaults.
Event<const std::filesystem::path&>& Repaired();

} // namespace GameEngine::Editor::SettingsFiles
