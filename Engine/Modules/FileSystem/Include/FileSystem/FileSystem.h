#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// The engine's file operations. Some replace std::filesystem because it fails on a platform: on web
// (OPFS behind the WASMFS proxy) copy_file fails, and a recursive walk on the UI thread deadlocks.
namespace GameEngine::FileSystem
{

/// Copy one file, replacing an existing destination and creating its parent.
/// Uses native copying where supported; Web streams bytes for OPFS.
bool CopyFileContents(const std::filesystem::path& from, const std::filesystem::path& to);

/// Recursively copy a directory tree (or a single file), replacing existing files.
/// Native copying preserves file permissions; Web streams bytes for OPFS.
/// `to` is the destination path to create, not its parent.
bool CopyTree(const std::filesystem::path& from, const std::filesystem::path& to);

/// Name a temporary file beside `target`, distinct across concurrent native
/// processes and calls in this process. The caller creates the file; this does
/// not reserve it. Use PublishFile after writing the complete contents.
std::filesystem::path MakeTemporarySiblingPath(const std::filesystem::path& target);

/// True when `fileName` has the shape of a MakeTemporarySiblingPath name:
/// `<target>.<pid>-<rest>.tmp`, with a decimal process id.
bool IsTemporarySiblingName(std::string_view fileName);

/// The file name of the target of the temporary sibling `fileName` (MakeTemporarySiblingPath), a view
/// into `fileName`; empty when `fileName` is not a temporary sibling's name.
std::string_view TemporarySiblingTarget(std::string_view fileName);

/// Make the bytes already written to `temp` the contents of `target`, consuming
/// `temp` either way unless both paths already name the same file (a no-op).
/// Every caller that builds a file beside its destination
/// and then puts it in place goes through here.
///
/// Native: a rename, so a concurrent reader sees either the previous contents
/// or the complete new ones. A failed replacement preserves the destination;
/// stage `temp` on the destination volume. Brief permission/busy failures are
/// retried for up to five attempts, with 200 ms between attempts.
/// Persistent permission/busy failures block the calling thread for about 0.8 s.
/// An existing `target` the user cannot write (read-only; on Windows, the read-only attribute) is kept: the call
/// removes `temp`, logs how to fix it and returns false at once, with no retry.
///
/// Web: a stream copy plus a remove, because WASMFS's rename deadlocks.
/// `__syscall_renameat` holds the new parent's directory lock and then walks
/// that parent's ancestors, locking each one — child before parent — while
/// every path lookup locks parent before child (`Directory::Handle::cacheChild`
/// locks the child to set its parent). Two threads in one directory tree close
/// that cycle, and renameat holds a process-wide lock for its whole duration,
/// so the first deadlock stops every later rename in the process. A reader on
/// the web build can therefore observe a partially written `target`; callers
/// revalidate what they read and treat a short or malformed file as a miss.
bool PublishFile(const std::filesystem::path& temp, const std::filesystem::path& target);

/// Make `bytes` the whole contents of `target` through a MakeTemporarySiblingPath file and PublishFile. Native:
/// `target` holds its old bytes or all the new ones, and a failure removes the temporary file. Web publishes by a
/// copy, so a failed publish can cut `target`. False on any failure; the folder of `target` must exist.
[[nodiscard]] bool ReplaceFileContents(const std::filesystem::path& target, std::string_view bytes);

/// Remove the temporary siblings (MakeTemporarySiblingPath) in `directory` whose target's file
/// name ends in `targetSuffix` and whose writing process is no longer running: what a writer that
/// died between its write and its publish leaves behind. The temporary files of a running process,
/// this one included, are kept, so a concurrent writer is never disturbed. A recycled process id
/// keeps an orphan until a later sweep. Returns the number removed.
std::size_t RemoveOrphanedTemporaryFiles(const std::filesystem::path& directory, std::string_view targetSuffix);

/// Remove each entry of the folder of kept.front() (every kept file is in it) that is not in `kept`, whose UTF-8 name
/// starts with `prefix` and ends with `suffix` (any end when empty): an empty folder too. The prefix ends where no
/// other entry's name continues it, such as after a fixed-width field and a separator. `stillCurrent`, when set, is
/// asked before each removal; once false, nothing more is removed. An entry open elsewhere stays. Never on the frame
/// thread.
void RemoveSupersededSiblings(std::span<const std::filesystem::path> kept, std::string_view prefix,
                              std::string_view suffix, const std::function<bool()>& stillCurrent);

/// RemoveOrphanedTemporaryFiles for the one file `target`: only a temporary sibling whose target's file
/// name is the whole file name of `target` is removed, so a file of a longer name that ends in it stays.
/// Returns the number removed.
std::size_t RemoveOrphanedTemporarySiblingsOf(const std::filesystem::path& target);

/// Direct subdirectories of `root`, one level only — the single read the UI
/// thread may make on every platform. Recursing from the UI thread deadlocks
/// on web; gate a recursive walk on Platform::SupportsSynchronousDirectoryWalk.
std::vector<std::filesystem::path> ListDirectories(const std::filesystem::path& root);

/// Every regular file under the folder `root`, at any depth. The walk does not enter a symbolic
/// link to a folder; an error ends it with a warning. Recursive: gate it on
/// Platform::SupportsSynchronousDirectoryWalk on the UI thread.
std::vector<std::filesystem::path> ListFilesUnder(const std::filesystem::path& root);

/// The one directory the platform keeps every user project in, or empty where
/// a project may live wherever the user chooses (desktop). On web it is the
/// persistent storage mount: the only tree that survives a reload, so it is
/// where projects are created and imported and the complete set of projects
/// the page has.
std::filesystem::path ProjectLibraryRoot();

/// Whether two paths that differ only in letter case name different files: on a native build the rule of the
/// default volume (kDefaultVolumeLetterCase: false on Windows and macOS, true elsewhere); true on the browser's
/// MEMFS/OPFS. Registry keys are normalized only where this is false.
bool IsCaseSensitive();

/// `path` as the file system spells it, with every symbolic link resolved (std::filesystem::weakly_canonical of
/// ExtendedLengthPath(path), the form that a read opens). A path on a drive or a share comes back absolute, without
/// the `\\?\` prefix. A missing tail is kept as a plain path reads it (on Windows, without trailing dots and spaces);
/// the folders above a missing file resolve on Windows only within the 260 characters of a plain path. Gives `path`
/// unchanged when the file system cannot resolve it.
std::filesystem::path PathAsOnDisk(const std::filesystem::path& path);

/// `path` in the extended-length form (`\\?\C:\...`, `\\?\UNC\...`), resolved as the system resolves a plain path.
/// A tree call (remove_all, a recursive walk) takes its root in this form; a call on one file takes SystemPathOf.
/// An empty, `\\?\` or `\\.\` path stays as given; a device name comes back as `\\.\`. Other platforms: `path`.
std::filesystem::path ExtendedLengthPath(const std::filesystem::path& path);

/// The path to give a system call on one file (an open, a rename, a removal): `path` itself when it is absolute and
/// shorter than any length the system refuses, with no copy, else ExtendedLengthPath(path), kept in `extended`.
/// Every other platform: `path`.
const std::filesystem::path& SystemPathOf(const std::filesystem::path& path, std::filesystem::path& extended);
/// Deleted: the result can be `path` itself, so a temporary `path` would leave it dangling.
const std::filesystem::path& SystemPathOf(const std::filesystem::path&& path, std::filesystem::path& extended) = delete;

/// The system's message for `failure`, for a text that goes on after it: without the period that ends the message on
/// Windows.
std::string SystemReason(const std::error_code& failure);

/// When `path`, in the form that the file calls give the system (ExtendedLengthPath), is longer than the system
/// opens, its length and the limit, in characters of the native path: "33004 characters, more than the 32766
/// characters that the file system opens". The limit is 32766 on Windows, PATH_MAX - 1 elsewhere (4095 on Linux,
/// 1023 on macOS). Empty when the system opens `path`. The system's error for such a path changes with the layout of
/// the path, so a failure text asks this, not the code.
std::string LengthPastTheSystemLimit(const std::filesystem::path& path);

/// The system's reason for a failed open or write of a file stream: the message of `errno`, which the C runtime sets
/// then, or `fallback` when `errno` is 0. Set `errno` to 0 before the open, because the stream gives no error code.
std::string StreamFailureReason(std::string_view fallback);

} // namespace GameEngine::FileSystem
