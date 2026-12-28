#include "FileSystem/FileRestorePoint.h"

#include "FailedSave.h"
#include "FileRestoreInternal.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FileSystem/SharedFileRead.h"

#include <cassert>

namespace GameEngine::FileSystem
{

FileRestorePoint::~FileRestorePoint()
{
    std::error_code ignored;
    if (m_RemovesKept)
        std::filesystem::remove(m_SystemKept, ignored);
}

bool FileRestorePoint::Capture(const std::filesystem::path& path, std::string& reason)
{
    assert(!NoFileIoScope::IsOn() && "FileRestorePoint::Capture reads the disk inside a NoFileIoScope mark");
    const std::filesystem::path file = FileBehindLinks(path, &reason);
    if (file.empty())
        return false;
    std::filesystem::path extended;
    m_SystemFile = SystemPathOf(file, extended);
#ifdef __EMSCRIPTEN__
    PutBackLostFile(m_SystemFile);
#endif
    std::error_code error;
    const bool isFileThere = std::filesystem::exists(m_SystemFile, error);
    if (!error && isFileThere)
    {
        std::filesystem::path oldName = file;
        oldName += ".old";
        m_KeptPath = MakeTemporarySiblingPath(oldName);
        m_SystemKept = SystemPathOf(m_KeptPath, extended);
        m_RemovesKept = true; // also a part of a copy
        m_HadFile = KeepFileAs(m_SystemFile, m_SystemKept, error);
        if (error == std::errc::file_exists)
            m_RemovesKept = false; // another file had the name before
    }
    if (error)
        reason = SystemReason(error);
    return !error;
}

bool FileRestorePoint::Restore(std::error_code& error)
{
    assert(!NoFileIoScope::IsOn() && "FileRestorePoint::Restore writes a file inside a NoFileIoScope mark");
    if (!m_HadFile)
    {
        std::filesystem::remove(m_SystemFile, error);
        return !error;
    }
    m_RemovesKept = false;
    return MoveFileOver(m_SystemKept, m_SystemFile, error);
}

bool ExchangeFileText(const std::filesystem::path& path, std::string_view text, std::optional<std::string>& kept,
                      std::string& reason)
{
    std::string old;
    const OptionalFileRead read = ReadOptionalFileText(path, old);
    if (read == OptionalFileRead::Unreadable)
        reason = "the file cannot be read";
    else if (ReplaceFileContents(path, text, &reason))
    {
        if (read == OptionalFileRead::Whole)
            kept = std::move(old);
        return true;
    }
    return false;
}

} // namespace GameEngine::FileSystem
