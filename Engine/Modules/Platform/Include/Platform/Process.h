#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace GameEngine::Platform
{
// A process identity for diagnostics and names shared by concurrent processes.
inline uint64_t GetCurrentProcessId()
{
#if defined(_WIN32)
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

/// One edit to the environment a child process inherits from this process.
struct EnvironmentEdit
{
    /// The variable's name: not empty and free of '='. Compared case-insensitively
    /// on Windows, exactly elsewhere.
    std::string Name;
    /// The value to set, replacing any inherited one; no value removes the variable.
    std::optional<std::string> Value;
};

#if defined(_WIN32)
/// The CreateProcessW environment block for a child: this process's environment
/// with `edits` applied in order, sorted by name without regard to case as
/// CreateProcess requires, each entry NUL-terminated and the block closed by one
/// more NUL. Empty when `edits` is empty, so the child inherits. Nullopt when an
/// edit's name is empty or holds '=': such a name would match or write the
/// drive-directory entries ("=C:=C:\...") instead of a variable.
std::optional<std::wstring> BuildChildEnvironmentBlock(std::span<const EnvironmentEdit> edits);

/// One argument in the form of a CreateProcessW command line that CommandLineToArgvW and the C runtime read back as
/// written: quoted when it is empty or holds a space, tab, new line, vertical tab or quote, with each run of
/// backslashes before a quote or at the end doubled. cmd.exe does not read this form.
std::wstring QuoteWindowsArgument(std::wstring_view argument);
#else
/// A child's environment as NAME=value entries (ProgramStart::Environment): this process's environment with `edits`
/// applied in order. Nullopt when an edit's name is empty or holds '='.
std::optional<std::vector<std::string>> BuildChildEnvironment(std::span<const EnvironmentEdit> edits);

/// Sends `signal` to every process of the group that the child `leader` leads, then to `leader` itself, which can be in
/// another group. Call it before the wait that reaps `leader`: until then no other process can get its id.
void SignalProcessGroup(pid_t leader, int signal) noexcept;

/// Sends `signal` to every process of the session that the child `leader` started with setsid(), in any process group,
/// and returns how many run. Signal 0 only counts them. A process that made a session of its own is not one of them.
/// Call it before the wait that reaps `leader`: until then no other session can get its id.
std::size_t SignalSession(pid_t leader, int signal);
#endif

/// What a file that FindPrograms() found is, which decides whether a caller may start it.
enum class FoundProgramKind : uint8_t
{
    /// A native program: a `.exe` on Windows, a regular file with an execute bit elsewhere.
    Executable,
    /// A Windows `.cmd` or `.bat` script, which runs through cmd.exe and reparses its arguments.
    CommandScript,
    /// A `.exe` in a Windows `WindowsApps` folder that is not a link, a junction or a folder: an alias that starts an
    /// installed app package.
    AppExecutionAlias,
};

/// One file that FindPrograms() found.
struct FoundProgram
{
    std::filesystem::path Path;
    FoundProgramKind Kind = FoundProgramKind::Executable;
};

/// The folders of the PATH that a child started with `edits` gets, in order, without empty entries: the value of
/// the last edit of PATH (no folders when it removes PATH), else this process's PATH. Pass no edits for this
/// process's own PATH. Read wide on Windows, so a folder name outside the ANSI code page is kept.
std::vector<std::filesystem::path> PathFolders(std::span<const EnvironmentEdit> edits);

/// Every program named `name` in the absolute `folders`, in order, each file once; it starts none.
/// Windows tries `.exe`, `.cmd`, `.bat`, or only the one `name` ends with (any case); macOS and Linux
/// a file with an execute bit. A relative folder is skipped. Pass PathFolders() of the launch's edits (no edits
/// for this process's PATH) and install folders.
std::vector<FoundProgram> FindPrograms(std::string_view name, std::span<const std::filesystem::path> folders);

/// The first native program `name` in the folders of this process's PATH, or empty: never a command script, never
/// the current folder. It starts no process: a fork from a job worker during engine init copies the locks that other
/// threads hold, and the main thread can then wait forever.
std::filesystem::path FindNativeProgramOnPath(std::string_view name);

#if defined(_WIN32)
/// What the file that a given program path names is. A start runs only Executable and AppExecutionAlias.
enum class GivenProgramKind : uint8_t
{
    /// A native program (`.exe`).
    Executable,
    /// An app execution alias (FoundProgramKind::AppExecutionAlias).
    AppExecutionAlias,
    /// A `.cmd` or `.bat` script, which runs through cmd.exe and reads its arguments again.
    CommandScript,
    /// The file name holds a stream separator ':' or ends in a dot or a space, which the system drops before it opens
    /// the file.
    NotPlainName,
    /// A path without a drive and a root folder. A bare name is one too.
    RelativePath,
    /// No file of that name is in its folder.
    NoFile,
    /// A file or a folder that is none of the kinds above.
    OtherFile,
};

/// The file that a given program path names, and its kind.
struct GivenProgram
{
    /// The file that FindPrograms() found, in the preferred form, for Executable, AppExecutionAlias and CommandScript;
    /// else empty. Start this path, not the given one: the system completes and normalizes a given name.
    std::filesystem::path Path;
    GivenProgramKind Kind = GivenProgramKind::NoFile;
};

/// The kind of the file that the full path `program` names. FindPrograms() searches only the path's own folder, and a
/// match counts only when its file name is the given one, or the given one plus ".exe" when the given one has no
/// extension, in any letter case. It starts nothing. The detached start, the argument-list start and the
/// version-control start use it.
GivenProgram ClassifyGivenProgram(const std::filesystem::path& program);

/// Why a start runs nothing for a given program of `kind`, as one clause of its refusal ("it is a relative path");
/// empty for Executable and AppExecutionAlias, which start. Each start ends the refusal with its own fix.
std::string_view GivenProgramRefusal(GivenProgramKind kind);

/// The full path of `fileName` in the Windows system folder, or empty when the system gives no folder; it checks no
/// file. Start a program of that folder by this path: the search for a bare name reads the current folder first.
std::filesystem::path SystemFolderProgram(std::wstring_view fileName);
#endif
} // namespace GameEngine::Platform
