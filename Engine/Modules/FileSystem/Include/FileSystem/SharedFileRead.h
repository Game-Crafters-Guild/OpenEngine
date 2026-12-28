#pragma once

#include "FileSystem/FileFacts.h"
#include "Types/ByteBuffer.h"
#include "Types/Types.h"

#include <filesystem>
#include <optional>

namespace GameEngine
{

/// How long an open waits while another program holds the file without sharing it, as a virus scanner does for a moment
/// after a write. Only Windows has such a file.
enum class HeldFileWait : uint8
{
    Moment,   ///< About 10 ms.
    AsARename ///< As long as a rename over the file (FileSystem::RenameWithRetry), about 0.8 s. For the read that
              ///< decides about a write of the same file, and not for one that comes back on each frame or each step of
              ///< a drag.
};

/// Read-side file access for watched/project asset files.
///
/// On Windows every open here grants FILE_SHARE_READ | FILE_SHARE_WRITE |
/// FILE_SHARE_DELETE, so an external safe-save through ReplaceFileW
/// (Photoshop, Office) or a delete then a rename never fails against a
/// handle the engine holds: an in-flight read keeps consuming the displaced
/// old bytes as a consistent snapshot, and the file watcher then delivers the
/// new content as its own event. The engine's own saves replace the file under
/// such a handle too (FileSystem::PublishFile). A MoveFileEx(REPLACE_EXISTING)
/// rename of another program over the target still fails while any handle is
/// open, whatever its sharing. CRT-backed streams cannot
/// express this (fopen/std::ifstream cap at read+write sharing, never
/// delete), so any engine-side READ of a file an external application may
/// replace must use this instead of std::ifstream/fopen. Write paths are unaffected — they
/// keep their existing locking semantics on purpose.
///
/// On Windows, Open retries a sharing violation or an access-denied error,
/// which a replace in progress causes for a moment: at most five attempts,
/// 2 ms apart (Platform::SleepPrecise). A file that stays locked or unreadable
/// blocks the caller for about 10 ms before Open fails, and for longer with
/// HeldFileWait::AsARename. A directory or a
/// missing file fails at once. A ReplaceFileW save (some external editors)
/// leaves the target missing for a moment and can hold it for longer than
/// 10 ms; a read that meets either fails. The file watcher reports the save
/// once it completes.
///
/// On the web, Read and ReadAt return -1 for a file that another one replaced after the open: Chromium and Firefox
/// refuse such a read, and Safari can give bytes of the new file, so each read looks at the name after its last byte.
/// The look sees the saves of this page: Safari can still mix two files when another tab saves during the read.
/// The whole-file reads below and FileReadQueue open such a file once more and get the new one.
/// Open first puts back a file that a save of this page lost (FileSystem::PublishFile, Web).
/// A std::ifstream takes the refusal for the end of the file: do not read a file with it that a thread can publish.
class SharedFileReader
{
public:
    SharedFileReader() = default;
    explicit SharedFileReader(const std::filesystem::path& path);
    ~SharedFileReader();

    SharedFileReader(SharedFileReader&& other) noexcept;
    SharedFileReader& operator=(SharedFileReader&& other) noexcept;
    DISALLOW_COPY_AND_ASSIGN(SharedFileReader);

    bool Open(const std::filesystem::path& path, HeldFileWait wait = HeldFileWait::Moment);
    void Close();
    bool IsOpen() const;

    /// Current file size; -1 when unavailable.
    int64 Size() const;

    /// The current facts of the file this reader holds, by one call on its handle: after the last byte of a
    /// read, the facts of the bytes the read got. Equal to ReadFileFacts of the same unchanged file. nullopt
    /// when closed or when the call fails.
    std::optional<FileSystem::FileFacts> Facts() const;

    /// Absolute seek from the start of the file.
    bool SeekTo(uint64 offset);

    /// Returns bytes actually read (0 at EOF); -1 on error.
    int64 Read(void* dst, uint64 bytes);

    /// Reads at most `bytes` at `offset` from the start of the file and does not start from a shared offset, so many
    /// threads can call it on one reader. On Windows the handle is synchronous: the system runs the reads one at a
    /// time, and each read moves the position that SeekTo and Read use, so do not mix them on one reader. Returns the
    /// bytes read (fewer at the end of the file); -1 on error.
    int64 ReadAt(uint64 offset, void* dst, uint64 bytes) const;

private:
#ifdef _WIN32
    void* m_Handle = nullptr; // HANDLE; nullptr when closed.
#else
    int m_Fd = -1;
#endif
#ifdef __EMSCRIPTEN__
    // True when another file has the name of the one that this reader opened.
    bool IsReplaced() const;

    std::filesystem::path m_Path;
    uint64 m_Inode = 0; // of the open file
#endif
    // The file-open record's id for this file; 0 when the open was not recorded (FileOpenRecorder).
    uint64 m_RecordId = 0;
};

/// Whole-file wrappers over SharedFileReader: a file of the game's mounted content (FileSystem::MountedContent) comes
/// from it, any other path from the disk. False and empty output when the open or read fails; a file that neither has
/// logs nothing (the caller decides what a miss means), a mounted read that fails logs one error. Else true and the
/// bytes read, fewer for a disk file that shrinks (a mounted fails).
bool ReadFileBytesShared(const std::filesystem::path& path, ByteBuffer& outBytes);
bool ReadFileTextShared(const std::filesystem::path& path, String& outText);

/// The answer of ReadOptionalFileText.
enum class OptionalFileRead : uint8
{
    Whole,
    Absent,    ///< Nothing has the name (FileSystem::IsNameTaken).
    Unreadable ///< The file is there, or the system cannot tell. Do not write over it as if it were empty.
};

/// ReadFileTextShared for a file that can be missing, such as the settings before their first save. Use it in place of
/// std::filesystem::exists and a read: for a file that a save of a web page lost, exists says no, and this read gets
/// its contents back (SharedFileReader::Open).
OptionalFileRead ReadOptionalFileText(const std::filesystem::path& path, String& outText,
                                      HeldFileWait wait = HeldFileWait::Moment);

} // namespace GameEngine
