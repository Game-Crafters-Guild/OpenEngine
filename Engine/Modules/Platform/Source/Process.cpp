#include "Platform/Process.h"

#include "Platform/WideText.h"
#include "Platform/WindowsNameOrder.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <libproc.h>
#else
extern char** environ;
#endif
#endif

namespace GameEngine::Platform
{
namespace
{
bool IsValidName(std::string_view name)
{
    return !name.empty() && name.find('=') == std::string_view::npos;
}

bool AllNamesValid(std::span<const EnvironmentEdit> edits)
{
    return std::all_of(edits.begin(), edits.end(),
                       [](const EnvironmentEdit& edit) { return IsValidName(edit.Name); });
}
} // namespace

#if defined(_WIN32)
namespace
{
// The name part of an entry. A drive-directory entry ("=C:=C:\dir") starts with
// '=', so its name ends at the second one.
std::wstring_view EntryName(std::wstring_view entry)
{
    return entry.substr(0, entry.find(L'=', 1));
}

bool IsEntryFor(std::wstring_view entry, std::wstring_view name)
{
    return entry.size() > name.size() && entry[name.size()] == L'=' &&
           IsSameWindowsName(entry.substr(0, name.size()), name);
}

bool NameLess(const std::wstring& a, const std::wstring& b)
{
    return CompareWindowsNames(EntryName(a), EntryName(b)) < 0;
}
} // namespace

std::optional<std::wstring> BuildChildEnvironmentBlock(std::span<const EnvironmentEdit> edits)
{
    if (!AllNamesValid(edits))
        return std::nullopt;
    if (edits.empty())
        return std::wstring{};

    std::vector<std::wstring> entries;
    if (LPWCH inherited = ::GetEnvironmentStringsW())
    {
        for (LPWCH entry = inherited; *entry != L'\0'; entry += ::wcslen(entry) + 1)
            entries.emplace_back(entry);
        ::FreeEnvironmentStringsW(inherited);
    }
    for (const EnvironmentEdit& edit : edits)
    {
        const std::wstring name = Utf8ToWide(edit.Name);
        std::erase_if(entries, [&name](const std::wstring& entry) { return IsEntryFor(entry, name); });
        if (edit.Value)
            entries.push_back(name + L"=" + Utf8ToWide(*edit.Value));
    }
    std::stable_sort(entries.begin(), entries.end(), NameLess);

    std::wstring block;
    for (const std::wstring& entry : entries)
    {
        block += entry;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::wstring QuoteWindowsArgument(std::wstring_view argument)
{
    if (argument.empty())
        return L"\"\"";
    if (argument.find_first_of(L" \t\n\v\"") == std::wstring_view::npos)
        return std::wstring(argument);

    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (const wchar_t character : argument)
    {
        if (character == L'\\')
        {
            ++backslashes;
            continue;
        }
        // A quote ends the quoted part unless an odd number of backslashes stands before it.
        quoted.append(character == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        quoted.push_back(character);
        backslashes = 0;
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}
#else
namespace
{
char** InheritedEnvironment()
{
#if defined(__APPLE__)
    // A dylib has no direct access to environ on macOS.
    return *_NSGetEnviron();
#else
    return environ;
#endif
}

bool IsEntryFor(std::string_view entry, std::string_view name)
{
    return entry.size() > name.size() && entry[name.size()] == '=' && entry.starts_with(name);
}
} // namespace

std::optional<std::vector<std::string>> BuildChildEnvironment(std::span<const EnvironmentEdit> edits)
{
    if (!AllNamesValid(edits))
        return std::nullopt;

    std::vector<std::string> entries;
    for (char** entry = InheritedEnvironment(); *entry != nullptr; ++entry)
        entries.emplace_back(*entry);
    for (const EnvironmentEdit& edit : edits)
    {
        std::erase_if(entries, [&edit](const std::string& entry) { return IsEntryFor(entry, edit.Name); });
        if (edit.Value)
            entries.push_back(edit.Name + "=" + *edit.Value);
    }
    return entries;
}

void SignalProcessGroup(pid_t leader, int signal) noexcept
{
    if (leader <= 0)
        return;
    ::kill(-leader, signal);
    ::kill(leader, signal);
}

namespace
{
#if defined(__APPLE__)
std::vector<pid_t> ListProcessIds()
{
    std::vector<pid_t> ids(1024);
    for (;;)
    {
        const int count = ::proc_listallpids(ids.data(), static_cast<int>(ids.size() * sizeof(pid_t)));
        if (count < static_cast<int>(ids.size())) // a full list can lack some
        {
            ids.resize(static_cast<std::size_t>(std::max(count, 0)));
            return ids;
        }
        ids.resize(ids.size() * 2);
    }
}

// getsid() already fails for an ended process that nobody has waited for.
bool HasEnded(pid_t)
{
    return false;
}
#else
std::vector<pid_t> ListProcessIds()
{
    std::vector<pid_t> ids;
    std::error_code error;
    for (std::filesystem::directory_iterator it("/proc", error), end; !error && it != end; it.increment(error))
        if (const std::optional<std::uint64_t> id = ParseUnsigned(it->path().filename().native()))
            ids.push_back(static_cast<pid_t>(*id));
    return ids;
}

// True for an ended process that nobody has waited for. Its state follows the program name in parentheses.
bool HasEnded(pid_t pid)
{
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    std::string stat;
    std::getline(file, stat);
    const std::size_t nameEnd = stat.rfind(')');
    return nameEnd == std::string::npos || nameEnd + 2 >= stat.size() || stat[nameEnd + 2] == 'Z';
}
#endif
} // namespace

std::size_t SignalSession(pid_t leader, int signal)
{
    if (leader <= 0)
        return 0;
    std::size_t running = 0;
    for (const pid_t pid : ListProcessIds())
    {
        if (pid <= 0 || ::getsid(pid) != leader || HasEnded(pid))
            continue;
        ++running;
        ::kill(pid, signal);
    }
    return running;
}
#endif

namespace
{
#if defined(_WIN32)
// PATH as the operating system stores it: UTF-16 on Windows.
using PathVariableText = std::wstring;
constexpr wchar_t kPathListSeparator = L';';
// The extensions a program has on Windows, in the order a folder is searched.
constexpr std::wstring_view kProgramExtensions[] = {L".exe", L".cmd", L".bat"};
constexpr std::string_view kAppExecutionAliasFolder = "WindowsApps";

// Another thread can grow PATH between the size query and the read: the read then asks again.
PathVariableText ProcessPathVariable()
{
    PathVariableText value;
    for (DWORD length = ::GetEnvironmentVariableW(L"PATH", nullptr, 0); length != 0;)
    {
        value.resize(length);
        const DWORD written = ::GetEnvironmentVariableW(L"PATH", value.data(), length);
        if (written < length)
        {
            value.resize(written);
            return value;
        }
        length = written;
    }
    return {};
}

// Windows compares the names of environment variables without regard to case.
bool IsPathVariable(std::string_view name)
{
    return EqualsIgnoreCase(name, "PATH");
}

PathVariableText ToPathVariableText(const std::string& value)
{
    return Utf8ToWide(value);
}

bool IsAppExecutionAliasFolder(const std::filesystem::path& folder)
{
    return EqualsIgnoreCase(PathToUtf8(NormalizeDirectory(folder).filename()), kAppExecutionAliasFolder);
}

// An app execution alias reads as a regular file when its link is not followed; a link, a junction or a folder is not
// an alias.
bool IsAliasFile(const std::filesystem::path& file)
{
    std::error_code error;
    return std::filesystem::symlink_status(file, error).type() == std::filesystem::file_type::regular && !error;
}
#else
// PATH as the operating system stores it: bytes on macOS and Linux.
using PathVariableText = std::string;
constexpr char kPathListSeparator = ':';

PathVariableText ProcessPathVariable()
{
    const char* value = std::getenv("PATH");
    return value ? PathVariableText(value) : PathVariableText();
}

bool IsPathVariable(std::string_view name)
{
    return name == "PATH";
}

PathVariableText ToPathVariableText(const std::string& value)
{
    return value;
}

bool HasExecuteBit(const std::filesystem::path& file)
{
    std::error_code error;
    const std::filesystem::perms permissions = std::filesystem::status(file, error).permissions();
    constexpr std::filesystem::perms kAnyExecute = std::filesystem::perms::owner_exec |
                                                   std::filesystem::perms::group_exec |
                                                   std::filesystem::perms::others_exec;
    return !error && (permissions & kAnyExecute) != std::filesystem::perms::none;
}
#endif

bool IsRegularFile(const std::filesystem::path& file)
{
    std::error_code error;
    return std::filesystem::is_regular_file(file, error);
}

// The form in which two found files compare: the real path, which has the letter case on disk, folded by the rule
// of a resolved path (kResolvedPathLetterCase).
std::filesystem::path IdentityOf(const std::filesystem::path& file)
{
    std::error_code error;
    std::filesystem::path real = std::filesystem::weakly_canonical(file, error);
    if (error)
        real = file.lexically_normal();
    return FoldPathCase(real, kResolvedPathLetterCase);
}

void AddOnce(std::vector<FoundProgram>& found, std::vector<std::filesystem::path>& identities,
             std::filesystem::path file, FoundProgramKind kind)
{
    std::filesystem::path identity = IdentityOf(file);
    if (std::find(identities.begin(), identities.end(), identity) != identities.end())
        return;
    identities.push_back(std::move(identity));
    found.push_back({.Path = std::move(file), .Kind = kind});
}

// The PATH text that a child started with `edits` gets: the last edit of PATH decides.
PathVariableText ChildPathVariable(std::span<const EnvironmentEdit> edits)
{
    for (auto edit = edits.rbegin(); edit != edits.rend(); ++edit)
    {
        if (IsPathVariable(edit->Name))
            return edit->Value ? ToPathVariableText(*edit->Value) : PathVariableText();
    }
    return ProcessPathVariable();
}
} // namespace

std::vector<std::filesystem::path> PathFolders(std::span<const EnvironmentEdit> edits)
{
    std::vector<std::filesystem::path> folders;
    const PathVariableText value = ChildPathVariable(edits);
    PathVariableText entry;
    // Windows reads a separator between double quotes as part of the folder name.
    bool quoted = false;
    for (const auto character : value)
    {
#if defined(_WIN32)
        if (character == L'"')
        {
            quoted = !quoted;
            continue;
        }
#endif
        if (character != kPathListSeparator || quoted)
        {
            entry.push_back(character);
            continue;
        }
        if (!entry.empty())
            folders.emplace_back(entry);
        entry.clear();
    }
    if (!entry.empty())
        folders.emplace_back(entry);
    return folders;
}

std::vector<FoundProgram> FindPrograms(std::string_view name, std::span<const std::filesystem::path> folders)
{
    std::vector<FoundProgram> found;
    std::vector<std::filesystem::path> identities;
    if (name.empty())
        return found;
    std::filesystem::path fileName = PathFromUtf8(name);
#if defined(_WIN32)
    // A name typed with its extension ("git.exe") is searched with that extension only.
    std::span<const std::wstring_view> extensions = kProgramExtensions;
    const std::string typed = PathToUtf8(fileName.extension());
    for (const std::wstring_view& extension : kProgramExtensions)
        if (EqualsIgnoreCase(typed, PathToUtf8(std::filesystem::path(extension))))
        {
            extensions = std::span<const std::wstring_view>(&extension, 1);
            fileName.replace_extension();
        }
#endif
    for (const std::filesystem::path& folder : folders)
    {
        // A relative folder would name the current folder's contents, which no install puts there.
        if (!folder.is_absolute())
            continue;
#if defined(_WIN32)
        const bool alias = IsAppExecutionAliasFolder(folder);
        for (const std::wstring_view extension : extensions)
        {
            std::filesystem::path file = folder / fileName;
            file += extension;
            // In a folder of aliases only a .exe is an alias; a .cmd or .bat there is a command script.
            const bool native = extension == L".exe";
            const bool aliasFile = alias && native;
            if (aliasFile ? !IsAliasFile(file) : !IsRegularFile(file))
                continue;
            const FoundProgramKind kind = aliasFile ? FoundProgramKind::AppExecutionAlias
                                          : native  ? FoundProgramKind::Executable
                                                    : FoundProgramKind::CommandScript;
            AddOnce(found, identities, std::move(file), kind);
        }
#else
        std::filesystem::path file = folder / fileName;
        if (IsRegularFile(file) && HasExecuteBit(file))
            AddOnce(found, identities, std::move(file), FoundProgramKind::Executable);
#endif
    }
    return found;
}

std::filesystem::path FindNativeProgramOnPath(std::string_view name)
{
    const std::vector<FoundProgram> found = FindPrograms(name, PathFolders({}));
    const auto native = std::ranges::find(found, FoundProgramKind::Executable, &FoundProgram::Kind);
    return native != found.end() ? native->Path : std::filesystem::path();
}
} // namespace GameEngine::Platform
