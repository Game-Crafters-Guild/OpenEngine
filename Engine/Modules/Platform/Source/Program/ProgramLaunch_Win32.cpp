#include "ProgramLaunch_Win32.h"

#if defined(_WIN32)

#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace GameEngine {
namespace Platform {

namespace {
// The end of each refusal: the program's name comes from a setting (a diff tool) or from a file association (a code
// editor), and the fix is made where it is named.
constexpr const char* kWhereToFixTheProgram =
    "Set the full path of the program's native .exe in the setting or the file association that names it.";

// True for a file name in its plain form: no stream separator, and no final dot or space, which the system drops
// before it opens the file.
bool IsPlainFileName(std::wstring_view name)
{
    return name.find(L':') == std::wstring_view::npos && !name.ends_with(L'.') && !name.ends_with(L' ');
}

// True when `found` is the file that the full path `given` names: the same file name, or the given name plus .exe when
// the given name has no extension, in any letter case.
bool NamesTheFoundFile(const std::filesystem::path& given, const std::filesystem::path& found)
{
    const std::string givenName = PathToUtf8(given.filename());
    const std::string foundName = PathToUtf8(found.filename());
    return EqualsIgnoreCase(foundName, givenName) ||
           (!given.has_extension() && EqualsIgnoreCase(foundName, givenName + ".exe"));
}

// The first native program `executable` in a PATH folder, or empty with the cause logged.
std::filesystem::path NativeProgramOnPath(const std::filesystem::path& executable)
{
    std::filesystem::path found = FindNativeProgramOnPath(PathToUtf8(executable));
    if (found.empty())
        Logger::Log::Warning("Platform: {} was not started: no native program of that name is in a PATH folder. {}",
                             PathToUtf8(executable), kWhereToFixTheProgram);
    return found;
}

// The full path of `fileName` in the folder that `folderQuery` gives, or empty when it gives none.
std::filesystem::path ProgramInFolder(UINT(WINAPI* folderQuery)(LPWSTR, UINT), std::wstring_view fileName)
{
    wchar_t buffer[MAX_PATH];
    const UINT length = folderQuery(buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
        return {};
    return std::filesystem::path(std::wstring_view(buffer, length)) / fileName;
}
} // namespace

GivenProgram ClassifyGivenProgram(const std::filesystem::path& program)
{
    if (!IsPlainFileName(program.filename().native()))
        return {.Kind = GivenProgramKind::NotPlainName};
    if (!program.is_absolute())
        return {.Kind = GivenProgramKind::RelativePath};
    const std::filesystem::path folder = program.parent_path();
    const std::vector<FoundProgram> found = FindPrograms(PathToUtf8(program.filename()), std::span(&folder, 1));
    if (!found.empty() && NamesTheFoundFile(program, found.front().Path))
    {
        std::filesystem::path path = std::filesystem::path(found.front().Path).make_preferred();
        switch (found.front().Kind)
        {
        case FoundProgramKind::Executable:
            return {std::move(path), GivenProgramKind::Executable};
        case FoundProgramKind::AppExecutionAlias:
            return {std::move(path), GivenProgramKind::AppExecutionAlias};
        case FoundProgramKind::CommandScript:
            return {std::move(path), GivenProgramKind::CommandScript};
        }
    }
    std::error_code error;
    return {.Kind = std::filesystem::exists(program, error) ? GivenProgramKind::OtherFile : GivenProgramKind::NoFile};
}

std::string_view GivenProgramRefusal(GivenProgramKind kind)
{
    switch (kind)
    {
    case GivenProgramKind::Executable:
    case GivenProgramKind::AppExecutionAlias:
        return {};
    case GivenProgramKind::CommandScript:
        return "it is a command script, which runs through cmd.exe and reads its arguments again";
    case GivenProgramKind::NotPlainName:
        return "its name is not in its plain form (it holds a stream separator ':' or ends in a dot or a space)";
    case GivenProgramKind::RelativePath:
        return "it is a relative path";
    case GivenProgramKind::NoFile:
        return "no file of that name is in its folder";
    case GivenProgramKind::OtherFile:
        break;
    }
    return "it is not a native program (.exe)";
}

std::filesystem::path ProgramToLaunch(const std::filesystem::path& executable)
{
    GivenProgram given = ClassifyGivenProgram(executable);
    if (given.Kind == GivenProgramKind::Executable || given.Kind == GivenProgramKind::AppExecutionAlias)
        return std::move(given.Path);
    if (given.Kind == GivenProgramKind::RelativePath && !executable.has_parent_path())
        return NativeProgramOnPath(executable);
    Logger::Log::Warning("Platform: {} was not started: {}. {}", PathToUtf8(executable),
                         GivenProgramRefusal(given.Kind), kWhereToFixTheProgram);
    return {};
}

std::filesystem::path WindowsFolderProgram(std::wstring_view fileName)
{
    return ProgramInFolder(::GetSystemWindowsDirectoryW, fileName);
}

std::filesystem::path SystemFolderProgram(std::wstring_view fileName)
{
    return ProgramInFolder(::GetSystemDirectoryW, fileName);
}

} // namespace Platform
} // namespace GameEngine

#endif // _WIN32
