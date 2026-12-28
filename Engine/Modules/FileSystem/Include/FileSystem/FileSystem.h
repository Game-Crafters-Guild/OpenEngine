#pragma once

#include "Types/FunctionRef.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// The engine's file operations. Some replace std::filesystem because it fails on a platform: on web
// (OPFS behind the WASMFS proxy) copy_file fails, and a recursive walk stops the UI thread for one round trip to the
// storage's worker for each entry.
namespace GameEngine::FileSystem
{

/// Copy one file, replacing an existing destination and creating its parent. The copy is made in a temporary file
/// beside `to` and then takes its place (PublishFile): `to` is the whole copy, or what it was before. A symbolic link
/// at `to` stays: the file at the end of its chain is replaced.
/// Native copying keeps the file's permissions, on Windows also its date and attributes; Web streams bytes for OPFS.
/// False on any failure, with a warning that gives the reason, and when both paths name the same file.
bool CopyFileContents(const std::filesystem::path& from, const std::filesystem::path& to);

/// What CopyTree does with an item that the destination has already. Keep and Refuse also change no file that another
/// program makes during the copy (in the browser, none that came before the last step of its copy).
enum class ExistingFiles : std::uint8_t
{
    Replace,
    Keep,   // compares no contents
    Refuse, // the copy fails: for a destination that must be new
};

/// What CopyTree makes of a symbolic link or a junction. The browser's storage has neither.
enum class Links : std::uint8_t
{
    Keep,   // a link with the same target, also a missing one; the copy reads nothing through it
    Follow, // a copy of what the link points at, also a folder; the result holds no link
};

/// Recursively copy a directory tree (or a single file) to the path `to` itself, each file as CopyFileContents does.
/// `existing` says what an item that is there already gets. With Replace, a link of `from` needs a free place, and a
/// link at `to`, or in a tree that is at `to` already, is written through: make sure that `to` is free (IsNameTaken)
/// when that must not be. With Keep, an item of the same kind stays, a link too; one of another kind is a failure.
/// With Refuse, each item at `to` or in the new folder is a failure.
/// False after a failure. With Replace, the copy stops there: a folder that the call made at `to` is removed, and in a
/// folder that was there the files that it copied stay. With Keep, the copy goes on with the other items and removes
/// nothing. With Refuse, the copy stops and removes what it made at `to`, and what another program put there stays; a
/// whole copy gives `made` its items, for a caller that has to give the copy up (RemoveCopied).
/// False, with no copy, when `to` is the folder `from` or is inside it.
/// Links::Keep needs Developer Mode or an administrator on Windows for a symbolic link (not for a junction).
/// Links::Follow refuses a tree with a link that leads back to a folder above it, before it writes.
/// On a failure, `reason` (when not null) gets the first cause, for a text that the caller shows to the user.
bool CopyTree(const std::filesystem::path& from, const std::filesystem::path& to,
              ExistingFiles existing = ExistingFiles::Replace, Links links = Links::Keep,
              std::string* reason = nullptr, std::vector<std::filesystem::path>* made = nullptr);

/// Removes the items `made` of a CopyTree with ExistingFiles::Refuse. A folder in which another program has an item
/// stays. One line in the Log for each item that stays.
void RemoveCopied(std::span<const std::filesystem::path> made);

/// The first item at or below `from` that `to`, its copy with Links::Keep, does not have in the same kind and, for a
/// file, in the same length. Nothing when the copy has each one, and when `from` is gone. Ask this before a removal of
/// `from`. It reads no contents: the system reports a read or a write that failed to the copy itself.
[[nodiscard]] std::optional<std::filesystem::path> FindNotCopied(const std::filesystem::path& from,
                                                                 const std::filesystem::path& to);

/// Name a temporary file beside `target`, distinct across concurrent native
/// processes and calls in this process. The caller creates the file; this does
/// not reserve it. Use PublishFile after writing the complete contents.
std::filesystem::path MakeTemporarySiblingPath(const std::filesystem::path& target);

/// True when `fileName` has the whole form of a MakeTemporarySiblingPath name:
/// `<target>.ge-<process>-<thread>-<counter>.tmp`, with three decimal numbers.
bool IsTemporarySiblingName(std::string_view fileName);

/// The file name of the target of the temporary sibling `fileName` (MakeTemporarySiblingPath), a view
/// into `fileName`; empty when `fileName` is not a temporary sibling's name.
std::string_view TemporarySiblingTarget(std::string_view fileName);

/// Make the bytes already written to `temp` the contents of `target`. `temp` is gone after the call, unless both
/// paths already name the same file (a no-op) or it has the only whole file (Web, below). A caller never removes
/// `temp` after the call. Every caller that builds a file beside its destination and then puts it in place goes
/// through here; stage `temp` on the destination volume.
///
/// A rename, so `target` keeps its previous contents until it has the complete new ones, also after a failure (Web,
/// below, has one exception).
/// What a reader gets that has the old file open: SharedFileReader (SharedFileRead.h).
///
/// Native: brief permission/busy failures are retried for up to five attempts, with 200 ms between attempts.
/// Persistent permission/busy failures block the calling thread for about 0.8 s. On Windows the question which programs
/// have the file open follows, for at most 1 s.
/// Windows: a program that has `target` open and shares delete (SharedFileReader) keeps the old bytes and does not stop
/// the rename; a drive or share without POSIX renames refuses it while any program has `target` open. A program that
/// opened `temp` without sharing delete stops it too and keeps `temp` on the disk, so write through ReplaceFileContents
/// where it fits. A program that has `target` open for writing and shares delete goes on in the old file, as on every
/// other system, so what it writes after the rename is lost.
/// The name of a file or a link at `target` keeps its letters when `target` has them in another case; a new file takes
/// those of `target`. To change the letters of a name, rename the file.
/// An existing `target` the user cannot write (read-only; on Windows, the read-only attribute) is kept: the call
/// removes `temp`, logs how to fix it and returns false at once, with no retry.
///
/// Web: one attempt, and one more when the browser removed the old file and then failed (Firefox). When that fails
/// too, `temp` stays, because it is the only whole file, and `reason` names it; also beside an empty `target`, which
/// no read can tell from a removed one. In this page, the next open of `target` with SharedFileReader, the next copy of
/// it and the next ReplaceFileContents of it move `temp` back to its name, and a good publication of `target` removes
/// `temp`.
/// An executable on WASMFS, the file system that has the browser's storage, links the target WebFileSystem: WASMFS's
/// own rename can stop two threads for good (WasmfsRename_Web.cpp).
///
/// On a failure, `reason` (when not null) gets the cause and what `target` holds now, for a text that names `target` and
/// that the caller shows to the user. The cause names `temp` when another program holds that file, and on Windows the
/// programs that have the refused file open.
bool PublishFile(const std::filesystem::path& temp, const std::filesystem::path& target,
                 std::string* reason = nullptr);

/// Make `bytes` the whole contents of `target` through a MakeTemporarySiblingPath file and PublishFile, so `target`
/// holds its old bytes or all the new ones. On Windows the temporary file stays open until it is `target`, so no other
/// program can hold it back. False on any failure, with a warning that names the path and the reason; the folder of the
/// written file must exist. A symbolic link stays: the file at the end of its chain gets the bytes, through a temporary
/// file beside it. A loop or a link that cannot be read fails. A hard link is replaced: the file's other names keep the
/// old bytes.
/// On a failure, `reason` (when not null) gets the cause and what `target` holds now, as for PublishFile.
[[nodiscard]] bool ReplaceFileContents(const std::filesystem::path& target, std::string_view bytes,
                                       std::string* reason = nullptr);

/// ReplaceFileContents for contents that `write` puts into the stream of the temporary file, so a large file is not
/// held in memory twice. A write that fails sets the stream's state; the call then fails as for `bytes`.
/// `stillCurrent`, when set, is asked once, after the last byte and before `target` changes: false keeps `target` and
/// fails the call with no warning and no `reason`.
[[nodiscard]] bool ReplaceFileContents(const std::filesystem::path& target, FunctionRef<void(std::ostream&)> write,
                                       std::string* reason = nullptr,
                                       const std::function<bool()>& stillCurrent = {});

/// Gives the file `path` the text `text` and keeps the one that it had in `kept`, so that an undo and its redo lose no
/// edit that was made between them. `kept` stays as it is when there is no file. False, with the cause in `reason`, when
/// the system refuses it; `kept` is then as before, and so is the file (for the Web see ReplaceFileContents).
bool ExchangeFileText(const std::filesystem::path& path, std::string_view text, std::optional<std::string>& kept,
                      std::string& reason);

/// Create the empty file `path`. The system checks the name and creates the file in one step, so two programs never both
/// get a name. False when the name is taken (`error` is std::errc::file_exists), also by a folder or a link, and on any
/// other failure, with its cause in `error`. The folder of `path` must exist.
[[nodiscard]] bool CreateNewFile(const std::filesystem::path& path, std::error_code& error);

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
/// Returns the number removed. Call it after a good write of `target`: without memory it returns 0 and throws nothing.
std::size_t RemoveOrphanedTemporarySiblingsOf(const std::filesystem::path& target);

/// True when a file, a folder or a link has the name `path`, and also when the system cannot tell. Ask this before a
/// write that is for a new file only: std::filesystem::exists says no for a file that a save of a web page lost
/// (PublishFile), so the write would replace it. A name that is too long for the system is free, and the write gives the
/// reason. A search for a free name needs a last number: a folder that the user may not search refuses each name.
bool IsNameTaken(const std::filesystem::path& path);

/// A path that the system does not remove, and its reason for that path.
struct StoppedRemoval
{
    std::filesystem::path At;
    std::error_code Reason;
};

/// Remove `root`, a file or a folder with all that is in it, before the call returns (TreeRemoval does not wait).
/// Nothing is given when nothing is left, also when nothing was there. Else gives a path that stopped the removal:
/// std::filesystem::remove_all names no path, and on macOS and the web its reason for a folder is only that the folder
/// is not empty. What the system does remove is gone then.
[[nodiscard]] std::optional<StoppedRemoval> RemoveTree(const std::filesystem::path& root);

/// Rename `from`, a file, a folder or a link, to `to`, and replace nothing: std::errc::file_exists when another item
/// has the name, also one that came a moment ago (in the browser, and on a volume with neither such a rename nor hard
/// links, one that came before the call). A new letter case of the item's own name is free. One attempt. Another drive
/// is an error, but Windows copies a file there and deletes `from`.
[[nodiscard]] std::error_code RenameToFreeName(const std::filesystem::path& from, const std::filesystem::path& to);

/// RenameToFreeName that copies nothing: another drive gives std::errc::cross_device_link for a file too. The browser
/// gives that each time, because its storage renames no folder. Windows refuses a folder in which a program has a file
/// open.
[[nodiscard]] std::error_code RenameOnSameDrive(const std::filesystem::path& from, const std::filesystem::path& to);

/// Direct subdirectories of `root`, one level only: the single read the UI thread may make on every platform. A listing
/// that fails gives the folders that it found, and the Log names the failure. Recursing from the UI thread stops the
/// frame on web; gate a recursive walk on Platform::SupportsSynchronousDirectoryWalk.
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
/// unchanged when the file system cannot resolve it. For a link this is the path of its target: to delete, move or
/// rename the item at `path`, take EntryAsOnDisk.
std::filesystem::path PathAsOnDisk(const std::filesystem::path& path);

/// The name of the entry at `path` with the letters that it has on disk; a link gives its own name, not that of its
/// target. Only the last part of `path` is asked for. The last part as given when no entry is there, and where names
/// that differ in letter case are different entries (Linux, the web).
std::filesystem::path EntryNameOnDisk(const std::filesystem::path& path);

/// True when a symbolic link or a junction is at `path`, also one whose target is missing.
bool IsLink(const std::filesystem::path& path);

/// True when an entry is at `path`: a file, a folder, or a link, also one whose target is missing.
bool IsEntryOnDisk(const std::filesystem::path& path);

/// The item that `path` names, as an operation on the item itself takes it: PathAsOnDisk, but a link at the end of
/// `path` stays a link, with the letters of its name as given. Only the folders above it are resolved.
std::filesystem::path EntryAsOnDisk(const std::filesystem::path& path);

/// `path` in the extended-length form (`\\?\C:\...`, `\\?\UNC\...`), resolved as the system resolves a plain path.
/// A tree call (remove_all, a recursive walk) takes its root in this form; a call on one file takes SystemPathOf.
/// An empty, `\\?\` or `\\.\` path stays as given; a device name comes back as `\\.\`. Other platforms: `path`.
std::filesystem::path ExtendedLengthPath(const std::filesystem::path& path);

/// `entry`, which a walk of `extendedRoot` (ExtendedLengthPath(root)) gives, spelled as a walk of `root` gives it:
/// `root` joined with the part of `entry` below `extendedRoot`. So a walk reaches the entries past the 260 characters
/// of a plain Windows path and its caller keeps the spelling of `root`. `entry` when it is not below `extendedRoot`.
std::filesystem::path SpelledUnderRoot(const std::filesystem::path& root, const std::filesystem::path& extendedRoot,
                                       const std::filesystem::path& entry);

/// `text` (a PathToUtf8 form) without the extended-length prefix that Windows paths can carry ("//?/C:/a" is "C:/a",
/// "//?/UNC/host/share" is "//host/share"), so both spellings of one folder compare equal. Other platforms: `text`.
std::string WithoutExtendedPrefix(std::string text);

/// The path to give a system call on one file (an open, a rename, a removal): `path` itself when it is absolute and
/// shorter than any length the system refuses, with no copy, else ExtendedLengthPath(path), kept in `extended`.
/// Every other platform: `path`.
const std::filesystem::path& SystemPathOf(const std::filesystem::path& path, std::filesystem::path& extended);
/// Deleted: the result can be `path` itself, so a temporary `path` would leave it dangling.
const std::filesystem::path& SystemPathOf(const std::filesystem::path&& path, std::filesystem::path& extended) = delete;

/// The system's message for `failure`, for a text that goes on after it: without the period that ends the message on
/// Windows. On the web, a full storage and a file that another tab holds have a message of their own.
std::string SystemReason(const std::error_code& failure);

/// When `path`, in the form that the file calls give the system (ExtendedLengthPath), is longer than the system
/// opens, its length and the limit, in characters of the native path: "33004 characters, more than the 32766
/// characters that the file system opens". The limit is 32766 on Windows, PATH_MAX - 1 elsewhere (4095 on Linux,
/// 1023 on macOS). Empty when the system opens `path`. The system's error for such a path changes with the layout of
/// the path, so a failure text asks this, not the code.
std::string LengthPastTheSystemLimit(const std::filesystem::path& path);

/// The system's reason for a failed open or write of a file stream: SystemReason of `errno`, which the C runtime sets
/// then, or `fallback` when `errno` is 0. Set `errno` to 0 before the open, because the stream gives no error code.
std::string StreamFailureReason(std::string_view fallback);

} // namespace GameEngine::FileSystem
