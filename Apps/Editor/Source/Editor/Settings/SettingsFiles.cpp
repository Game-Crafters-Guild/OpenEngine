#include "Editor/Settings/SettingsFiles.h"

#include "Assets/AssetPathKey.h"
#include "FileSystem/ConflictMarkers.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Serialization/JsonRead.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace GameEngine::Editor::SettingsFiles
{
namespace
{
namespace fs = std::filesystem;
using nlohmann::json;

constexpr const char* kSchemaVersionKey = "schemaVersion";

// What tells that a file changed, without reading it. The permissions are here because the end of a write protection
// changes no other fact.
struct Stamp
{
    std::optional<FileSystem::FileFacts> Facts;
    fs::perms Permissions = fs::perms::unknown;

    bool operator==(const Stamp&) const = default;
};

struct KnownFile
{
    fs::path File;
    // The text that this process read or wrote last. Empty optional: none, or the file is missing.
    std::optional<String> Text;

    // While the file is broken: why, and the settings of the stores before and after the changes that wait.
    std::optional<Fault> Why;
    std::string Place;
    std::optional<Stamp> LastLook; // none: the next TryAgain looks in any case
    bool KnowsSettings = false;
    json Before;
    json Now;
    bool IsReported = false;
};

// One look at a file.
struct Look
{
    // From before the read, so that a later write is seen.
    Stamp At;
    std::optional<Fault> Why;
    std::string Place;
    json Settings = json::object();
    String Text;
    bool IsThere = true;
};

std::mutex& Mutex()
{
    static std::mutex s_Mutex;
    return s_Mutex;
}

// Needs Mutex().
std::vector<KnownFile>& AllKnown()
{
    static std::vector<KnownFile> s_Files;
    return s_Files;
}

// Needs Mutex(). The next call can move the files.
KnownFile& Known(const fs::path& file)
{
    std::vector<KnownFile>& files = AllKnown();
    const auto known = std::ranges::find(files, file, &KnownFile::File);
    return known != files.end() ? *known : files.emplace_back(KnownFile{.File = file});
}

fs::path LockFilePath(fs::path file)
{
    file += ".lock";
    return file;
}

// The settings in `text`. Without any, `place` gets where a person corrects it.
std::optional<json> Parse(std::string_view text, std::string& place)
{
    if (text.empty())
        return json::object();
    json settings;
    if (!Serialization::ParseJson(text, settings, place, Serialization::JsonComments::Ignored))
    {
        constexpr std::string_view kLead = "parse error at ";
        if (place.starts_with(kLead))
            place.erase(0, kLead.size());
        return std::nullopt;
    }
    if (settings.is_object())
        return settings;
    place = "line 1: the settings stand in one pair of { and }";
    return std::nullopt;
}

Stamp ReadStamp(const fs::path& file)
{
    std::error_code error;
    return {.Facts = FileSystem::ReadFileFacts(file), .Permissions = fs::status(file, error).permissions()};
}

Look LookAt(const fs::path& file)
{
    Look look{.At = ReadStamp(file)};
    const OptionalFileRead read = ReadOptionalFileText(file, look.Text);
    look.IsThere = read != OptionalFileRead::Absent;
    if (read == OptionalFileRead::Unreadable)
        look.Why = Fault::Unreadable;
    if (read != OptionalFileRead::Whole)
        return look;
    if (std::optional<json> settings = Parse(look.Text, look.Place))
    {
        look.Settings = *std::move(settings);
        return look;
    }
    const std::size_t markerLine = FirstConflictMarkerLine(look.Text);
    look.Why = markerLine > 0 ? Fault::MergeMarkers : Fault::NotJson;
    if (markerLine > 0)
        look.Place = std::format("line {}", markerLine);
    return look;
}

// Another program can hold a file for a moment only, so the next look that succeeds counts.
bool WaitsForRepair(const KnownFile& known)
{
    return known.Why && known.Why != Fault::Unreadable;
}

BrokenFile Broken(const KnownFile& known)
{
    return {.File = known.File,
            .Why = *known.Why,
            .Place = known.Place,
            .KnowsSettings = known.KnowsSettings,
            .HasChanges = known.Now != known.Before};
}

// A program that saves in place cuts the file first, so an empty one is no repair.
bool IsRepaired(const Look& look)
{
    return !look.Why && (!look.IsThere || !look.Text.empty());
}

void Report(KnownFile& known)
{
    known.IsReported = true;
    Logger::Log::Error("{}\n'{}' keeps its contents until then.", Describe(Broken(known)), PathToUtf8(known.File));
}

// Notes that `known` is broken. The settings from before are those that the process read last, because what the editor
// holds in memory comes from them.
void NoteBroken(KnownFile& known, const Look& look)
{
    const bool isNew = !known.Why;
    if (!isNew && look.Why == Fault::Unreadable)
        return; // this look says nothing new
    known.IsReported = known.IsReported && known.Why == look.Why;
    known.Why = look.Why;
    known.Place = look.Place;
    known.LastLook = look.At;
    if (isNew || (!known.KnowsSettings && known.Now == known.Before))
    {
        std::optional<std::string> text = known.Text;
        if (!text && look.Why == Fault::MergeMarkers)
            text = FirstSideOfConflicts(look.Text);
        std::string place;
        std::optional<json> before = text ? Parse(*text, place) : std::nullopt;
        known.KnowsSettings = before.has_value();
        known.Before = std::move(before).value_or(json::object());
        known.Now = known.Before;
    }
    // Another program can hold a file for a moment, so TryAgain reports that.
    if (!known.IsReported && look.Why != Fault::Unreadable)
        Report(known);
}

// The file is right, or new: it holds `text`.
void NoteRight(KnownFile& known, std::optional<String> text)
{
    known = KnownFile{.File = std::move(known.File), .Text = std::move(text)};
}

// Gives `settings` the keys that differ between `before` and `after`.
void TakeChanges(json& settings, const json& before, const json& after)
{
    for (const auto& [key, value] : after.items())
        if (!before.contains(key) || before.at(key) != value)
            settings[key] = value;
    for (const auto& item : before.items())
        if (!after.contains(item.key()))
            settings.erase(item.key());
}

// The value of `key`; null when `settings` has none.
const json& ValueOf(const json& settings, const std::string& key)
{
    static const json s_None;
    const auto value = settings.find(key);
    return value == settings.end() ? s_None : *value;
}

// A page that reads 0.2 into a float writes 0.20000000298 back, which is no change. The same holds for a list of them.
bool IsSame(const json& left, const json& right)
{
    if (left.is_number() && right.is_number() && (left.is_number_float() || right.is_number_float()))
        return left.get<float>() == right.get<float>();
    if (left.is_array() && right.is_array())
        return std::equal(left.begin(), left.end(), right.begin(), right.end(), IsSame);
    return left == right;
}

// TakeChanges for a file that others changed meanwhile: a value that it has and that `before` has not stays, and its
// name goes into `kept`. A key of the file that is a `group` ("rendering") takes each of its own changes.
void TakeChangesWhereUnchanged(json& settings, const json& before, const json& after, const std::string& group,
                               std::vector<std::string>& kept)
{
    std::vector<std::string> keys;
    for (const auto& item : after.items())
        keys.push_back(item.key());
    for (const auto& item : before.items())
        if (!after.contains(item.key()))
            keys.push_back(item.key());
    const auto isObjectOrNone = [](const json& value)
    { return value.is_object() || value.is_null(); };
    for (const std::string& key : keys)
    {
        const json& old = ValueOf(before, key);
        const json& wanted = ValueOf(after, key);
        const json& present = ValueOf(settings, key);
        if (IsSame(wanted, old) || IsSame(wanted, present))
            continue;
        if (group.empty() && wanted.is_object() && isObjectOrNone(old) && isObjectOrNone(present))
        {
            if (present.is_null())
                settings[key] = json::object();
            TakeChangesWhereUnchanged(settings[key], old, wanted, key + ".", kept);
        }
        else if (!present.is_null() && !IsSame(present, old))
            kept.push_back(std::format("'{}{}'", group, key));
        else if (wanted.is_null())
            settings.erase(key);
        else
            settings[key] = wanted;
    }
}

bool EnsureParentDirectory(const fs::path& file, std::string* outError)
{
    const fs::path parent = file.parent_path();
    if (parent.empty())
        return true;
    std::error_code error;
    fs::create_directories(parent, error);
    if (error && outError)
        *outError = "Failed to create directory: " + PathToUtf8(parent) + " (" + error.message() + ")";
    return !error;
}

// Writes `settings` into `file` with one rename, and gives `outText` the bytes. Equal bytes are not written again: that
// would wake the file watcher and version control for an edit that nobody made.
bool WriteFile(const fs::path& file, json& settings, String& outText, std::string* outError)
{
    if (!settings.contains(kSchemaVersionKey))
        settings[kSchemaVersionKey] = 1;
    try
    {
        outText = settings.dump(/*indent=*/2);
        outText.push_back('\n');
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("Failed to serialize JSON: ") + e.what();
        return false;
    }
    if (String present; ReadFileTextShared(file, present) && present == outText)
        return true;
    FileSystem::RemoveOrphanedTemporaryFiles(file.has_parent_path() ? file.parent_path() : fs::path("."),
                                             PathToUtf8(file.filename()));
    std::string reason;
    if (FileSystem::ReplaceFileContents(file, outText, &reason))
        return true;
    if (outError)
        *outError = "Failed to write or replace settings file: " + PathToUtf8(file) + ": " + reason;
    return false;
}

std::string Join(const std::vector<std::string>& names)
{
    std::string joined;
    for (const std::string& name : names)
        joined += (joined.empty() ? "" : ", ") + name;
    return joined;
}

// Says that the repaired `known` has values of its own for the settings in `kept`. Without the settings from before,
// each default that an owner saved with its group is in there, so the names would say little.
std::string DescribeKept(const KnownFile& known, const std::vector<std::string>& kept)
{
    const std::string name = PathToUtf8(known.File.filename());
    if (known.KnowsSettings || kept.size() == 1)
        return std::format("{} has a value of its own now for {}. It stays, and your change of it is not saved. Make "
                           "the change again if you still want it.",
                           name, Join(kept));
    return std::format("{} has values of its own for {} settings that the editor wanted to save. They stay. If you "
                       "changed one of them in the meantime, make the change again.",
                       name, kept.size());
}

// Gives the repaired `known`, found by `look`, the changes that wait, and `outNotSaved` a text for those that it does
// not take. When the system refuses the write, they wait on. True when the file has settings that the stores did not
// have. Needs the lock of the file and Mutex().
bool TakeRepair(KnownFile& known, Look look, std::string& outNotSaved)
{
    json settings = look.Settings;
    std::vector<std::string> kept;
    TakeChangesWhereUnchanged(settings, known.Before, known.Now, {}, kept);
    if (!kept.empty())
    {
        outNotSaved = DescribeKept(known, kept);
        Logger::Log::Warning("{}", outNotSaved);
    }
    const bool hasOthers = !known.KnowsSettings || settings != known.Now;
    std::optional<String> text = look.IsThere ? std::optional(std::move(look.Text)) : std::nullopt;
    if (settings != look.Settings)
    {
        String written;
        std::string error;
        if (!WriteFile(known.File, settings, written, &error))
        {
            const bool wasReported = known.IsReported && known.Why == Fault::Unwritable;
            known = KnownFile{.File = std::move(known.File),
                              .Text = std::move(text),
                              .Why = Fault::Unwritable,
                              .Place = std::move(error),
                              .LastLook = std::move(look.At),
                              .KnowsSettings = true,
                              .Before = std::move(look.Settings),
                              .Now = std::move(settings),
                              .IsReported = wasReported};
            if (!wasReported)
                Report(known);
            return hasOthers;
        }
        text = std::move(written);
    }
    Logger::Log::Info("'{}' is right again, so the editor reads it and saves to it", PathToUtf8(known.File));
    NoteRight(known, std::move(text));
    return hasOthers;
}

// Reads the broken `file` again. True when it has settings that the stores did not have.
bool LookAgain(const fs::path& file, std::string& outNotSaved)
{
    const FileSystem::ScopedFileLock fileLock(LockFilePath(file));
    Look look = LookAt(file);
    const std::lock_guard<std::mutex> lock(Mutex());
    KnownFile& known = Known(file);
    if (!known.Why)
        return false;
    if (IsRepaired(look) || (!look.Why && !WaitsForRepair(known)))
        return TakeRepair(known, std::move(look), outNotSaved);
    if (look.Why)
        NoteBroken(known, look);
    if (!known.IsReported)
        Report(known);
    return false;
}

std::vector<std::string> LookAgain(const std::vector<fs::path>& files)
{
    std::vector<std::string> notSaved;
    for (const fs::path& file : files)
    {
        std::string text;
        if (LookAgain(file, text))
            Repaired().Invoke(file);
        if (!text.empty())
            notSaved.push_back(std::move(text));
    }
    return notSaved;
}

// Fills `file` with only the changes that wait for `known`.
bool WriteOnlyChanges(const KnownFile& known, const fs::path& file, String& outText, std::string& outError)
{
    json changes = json::object();
    std::vector<std::string> kept;
    TakeChangesWhereUnchanged(changes, known.Before, known.Now, {}, kept);
    return WriteFile(file, changes, outText, &outError);
}
} // namespace

bool Read(const fs::path& file, json& settings, std::string* outError)
{
    const FileSystem::ScopedFileLock fileLock(LockFilePath(file));
    Look look = LookAt(file);
    const std::lock_guard<std::mutex> lock(Mutex());
    KnownFile& known = Known(file);
    if (look.Why == Fault::Unreadable && known.Text && !WaitsForRepair(known))
    {
        settings = Parse(*known.Text, look.Place).value_or(json::object());
        if (outError)
            *outError = "Failed to read settings file: " + PathToUtf8(file);
        return true;
    }
    if (look.Why)
        NoteBroken(known, look);
    if (!look.Why && !WaitsForRepair(known))
    {
        known.Text = look.IsThere ? std::optional(std::move(look.Text)) : std::nullopt;
        settings = std::move(look.Settings);
        return true;
    }
    if (outError)
        *outError = Describe(Broken(known));
    settings = known.Now;
    return known.KnowsSettings;
}

bool Write(const fs::path& file, const json& before, json& settings, std::string* outError)
{
    if (!EnsureParentDirectory(file, outError))
        return false;
    // Held across the read, the merge and the write, so that two editors wait for each other.
    const FileSystem::ScopedFileLock fileLock(LockFilePath(file));
    Look look = LookAt(file);
    {
        const std::lock_guard<std::mutex> lock(Mutex());
        KnownFile& known = Known(file);
        if (look.Why && look.Why != Fault::Unreadable)
            NoteBroken(known, look);
        if (WaitsForRepair(known))
        {
            TakeChanges(known.Now, before, settings);
            settings = known.Now;
            if (known.Why == Fault::Unwritable)
                known.LastLook.reset(); // each change is a new try, made by TryAgain
            return true;
        }
        if (look.Why)
        {
            if (outError)
                *outError = "Refusing to save settings over unreadable file (" + PathToUtf8(file) + ")";
            return false;
        }
        if (known.Why && !known.KnowsSettings && !look.Settings.empty())
        {
            // Another program held the file, so the owner of a group of settings can have its defaults and save them
            // over the group. The change waits for TryAgain, which keeps each value that the file has.
            TakeChanges(known.Now, before, settings);
            return true;
        }
    }
    json merged = settings;
    if (look.IsThere)
    {
        merged = std::move(look.Settings);
        TakeChanges(merged, before, settings);
    }
    if (!WriteFile(file, merged, look.Text, outError))
        return false;
    settings = std::move(merged);
    const std::lock_guard<std::mutex> lock(Mutex());
    Known(file).Text = std::move(look.Text);
    return true;
}

std::vector<BrokenFile> ListBroken()
{
    std::vector<BrokenFile> broken;
    const std::lock_guard<std::mutex> lock(Mutex());
    for (const KnownFile& known : AllKnown())
        if (known.Why && known.IsReported)
            broken.push_back(Broken(known));
    return broken;
}

std::string Describe(const BrokenFile& broken)
{
    const std::string name = PathToUtf8(broken.File.filename());
    const std::string_view inUse = broken.KnowsSettings ? "the settings that it read last" : "its default settings";
    switch (broken.Why)
    {
    case Fault::Unreadable:
        return std::format("Close the program that has {} open, or make the file readable for this user. Until then, "
                           "the editor uses {} and saves no change to it. Then it reads the file again by itself.",
                           name, inUse);
    case Fault::MergeMarkers:
        return std::format("Delete the merge markers in {0}, from {1} on, and keep the lines that you want. Then git "
                           "add {0}. Until the markers are gone, the editor uses {2} and keeps each change of a "
                           "setting in memory. Then it reads the file again and saves the changes by itself.",
                           name, broken.Place,
                           broken.KnowsSettings ? "the settings from before the merge" : inUse);
    case Fault::Unwritable:
        return std::format("Make {0} and its folder writable, and free space on the drive. Until then, the editor "
                           "keeps your changes of the settings in {0} in memory. {1}",
                           name, broken.Place);
    case Fault::NotJson:
        break;
    }
    return std::format("Correct {}, {}. Until the file is right, the editor uses {} and keeps each change of a setting "
                       "in memory. Then it reads the file again and saves the changes by itself.",
                       name, broken.Place, inUse);
}

std::vector<std::string> TryAgain()
{
    std::vector<fs::path> files;
    {
        const std::lock_guard<std::mutex> lock(Mutex());
        for (const KnownFile& known : AllKnown())
            if (known.Why && (!WaitsForRepair(known) || known.LastLook != ReadStamp(known.File)))
                files.push_back(known.File);
    }
    return LookAgain(files);
}

std::vector<std::string> TryAgainNow()
{
    std::vector<fs::path> files;
    {
        const std::lock_guard<std::mutex> lock(Mutex());
        for (const KnownFile& known : AllKnown())
            if (known.Why)
                files.push_back(known.File);
    }
    return LookAgain(files);
}

bool StartWithDefaults(const fs::path& file, fs::path& outOldFile, std::string& outText)
{
    outOldFile.clear();
    outText.clear();
    bool hasOthers = true;
    {
        const FileSystem::ScopedFileLock fileLock(LockFilePath(file));
        Look look = LookAt(file);
        const std::lock_guard<std::mutex> lock(Mutex());
        KnownFile& known = Known(file);
        if (!known.Why)
            return true;
        if (IsRepaired(look))
            hasOthers = TakeRepair(known, std::move(look), outText);
        else
        {
            const fs::path oldFile = FreeRecoveredPath(file);
            if (!FileSystem::CopyFileContents(file, oldFile))
            {
                outText = std::format("'{}' was not replaced, because the editor cannot write its copy '{}'. Make the "
                                      "folder writable and free space on its drive, then try again.",
                                      PathToUtf8(file), PathToUtf8(oldFile));
                return false;
            }
            String text;
            if (!WriteOnlyChanges(known, file, text, outText))
                return false;
            Logger::Log::Info("'{}' is new, with the default settings. '{}' is the old file.", PathToUtf8(file),
                              PathToUtf8(oldFile));
            NoteRight(known, std::move(text));
            outOldFile = oldFile;
        }
    }
    if (hasOthers)
        Repaired().Invoke(file);
    return true;
}

bool WriteChangesApart(const fs::path& file, fs::path& outNewFile, std::string& outError)
{
    // Two editors that close at one time take two names.
    const FileSystem::ScopedFileLock fileLock(LockFilePath(file));
    const std::lock_guard<std::mutex> lock(Mutex());
    KnownFile& known = Known(file);
    outNewFile = FreeRecoveredPath(file);
    if (String text; !WriteOnlyChanges(known, outNewFile, text, outError))
        return false;
    known.Now = known.Before;
    return true;
}

void ForgetUnchanged()
{
    const std::lock_guard<std::mutex> lock(Mutex());
    for (KnownFile& known : AllKnown())
        if (known.Why && known.Now == known.Before)
            NoteRight(known, std::move(known.Text));
}

void ForgetBroken()
{
    const std::lock_guard<std::mutex> lock(Mutex());
    for (KnownFile& known : AllKnown())
        if (known.Why)
            NoteRight(known, std::move(known.Text));
}

Event<const fs::path&>& Repaired()
{
    static Event<const fs::path&> s_Repaired;
    return s_Repaired;
}

} // namespace GameEngine::Editor::SettingsFiles
