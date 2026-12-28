#pragma once

#include "Types/Types.h"

#include <string>
#include <vector>

namespace GameEngine
{

/// One file that SharedFileReader opened while a record was on.
struct RecordedFileOpen
{
    /// The absolute path that SharedFileReader opened, as UTF-8 in generic form (PathToUtf8). A relative path
    /// is taken from the working folder at the open.
    std::string Path;
    /// The number of successful opens of the path.
    uint64 Opens = 0;
    /// The bytes that SharedFileReader::Read and SharedFileReader::ReadAt returned for the path.
    uint64 BytesRead = 0;
};

/// Records each distinct file that SharedFileReader opens (also through ReadFileBytesShared, ReadFileTextShared
/// and FileReadQueue). While the record is off, an open does one relaxed atomic load more and a read one integer
/// test more. Safe on any thread.
class FileOpenRecorder
{
public:
    /// Starts a new record. The files of an earlier record are dropped.
    static void Start();
    /// Ends the record and returns its files, sorted by path. Empty when no record is on.
    static std::vector<RecordedFileOpen> Stop();
};

} // namespace GameEngine
