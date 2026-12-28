#pragma once

#include "FileSystem/FileFacts.h"
#include "Types/Types.h"

#include <filesystem>
#include <optional>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace GameEngine
{

// ReadFileFacts and SharedFileReader::Facts convert the file information with one function of
// FileIdentity.cpp, so the facts of a path and of a reader that holds the same unchanged file compare equal.
#ifdef _WIN32
/// The facts of the file that `handle` (a HANDLE) holds, from one GetFileInformationByHandle call; nullopt
/// for a folder or when the call fails.
std::optional<FileSystem::FileFacts> FileFactsOfHandle(void* handle);
#else
/// The facts in `status`, from one stat or fstat call; nullopt when it is not a regular file's.
std::optional<FileSystem::FileFacts> FileFactsOf(const struct stat& status);
#endif

#ifdef _WIN32
/// True when a failed shared open of `path` with the system error `error` (GetLastError) can
/// succeed at a later attempt: a sharing violation or access denied, on a path that is not a
/// directory. SharedFileReader::Open retries only when this is true.
bool IsSharedOpenFailureTransient(const std::filesystem::path& path, uint32 error);
#endif

/// The opens that a read of a whole file or of one range can take. On the web a reader refuses to read on in a file
/// that another one replaced after the open; a second open then finds the new file.
inline constexpr int kOpensOfARead = 2;

/// Counts an open of `path` in the file-open record. Returns the record id that RecordFileBytes takes,
/// or 0 when no record is on.
uint64 RecordFileOpen(const std::filesystem::path& path);
/// Adds `bytes` to the file with `recordId`. An id from an ended record adds nothing.
void RecordFileBytes(uint64 recordId, uint64 bytes);

} // namespace GameEngine
