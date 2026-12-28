#include "ReplacementFile.h"

#include "FileSystem/FileSystem.h"

#include <cerrno>
#include <memory>

#ifdef _WIN32
#include "PublishFileInternal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

namespace GameEngine::FileSystem
{

#ifdef _WIN32
namespace
{
// Opens `path` with `access`, shared for all. No child program inherits the handle: it has no security attributes.
HANDLE OpenShared(const std::filesystem::path& path, DWORD access, DWORD disposition)
{
    return ::CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

struct CloseStream
{
    void operator()(std::FILE* file) const { std::fclose(file); }
};

// Makes `stream` write to `handle` and own it. When there is no free stream or no memory, `handle` is closed.
std::error_code OpenStreamOver(HANDLE handle, std::ofstream& stream)
{
    const int descriptor = ::_open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_BINARY);
    std::unique_ptr<std::FILE, CloseStream> file(descriptor == -1 ? nullptr : ::_fdopen(descriptor, "wb"));
    if (!file)
    {
        const std::error_code error(errno, std::generic_category());
        if (descriptor == -1)
            ::CloseHandle(handle);
        else
            ::_close(descriptor);
        return error;
    }
    std::ofstream opened(file.get());
    stream.swap(opened);
    (void)file.release(); // `stream` closes it.
    return {};
}
} // namespace
#endif

ReplacementFile::ReplacementFile(const std::filesystem::path& path)
    : m_Path(path)
{
    std::filesystem::path extended;
    m_SystemPath = SystemPathOf(m_Path, extended);
}

std::error_code ReplacementFile::Create()
{
#ifdef _WIN32
    // The writer has a handle of its own, closed before the rename: a watcher of the folder then sees the last write
    // under the temporary name, and no write to the target after the rename. The writer opens first and has DELETE
    // access too: a program that opens the file before the second call must then share both, so that call goes through.
    const HANDLE writer = OpenShared(m_SystemPath, GENERIC_WRITE | DELETE, CREATE_ALWAYS);
    const HANDLE kept =
        writer == INVALID_HANDLE_VALUE ? writer : OpenShared(m_SystemPath, DELETE | SYNCHRONIZE, OPEN_EXISTING);
    if (kept == INVALID_HANDLE_VALUE)
    {
        const std::error_code error(static_cast<int>(::GetLastError()), std::system_category());
        if (writer != INVALID_HANDLE_VALUE)
            ::CloseHandle(writer);
        return error;
    }
    m_Handle = kept;
    return OpenStreamOver(writer, m_Stream);
#else
    errno = 0;
    m_Stream.open(m_SystemPath, std::ios::binary | std::ios::trunc);
    if (m_Stream.is_open())
        return {};
    return {errno != 0 ? errno : EIO, std::generic_category()};
#endif
}

ReplacementFile::~ReplacementFile()
{
    if (m_Stream.is_open())
        m_Stream.close();
    if (!m_BelongsToPublish)
    {
        std::error_code ignored;
        std::filesystem::remove(m_SystemPath, ignored);
    }
#ifdef _WIN32
    if (m_Handle)
        ::CloseHandle(m_Handle);
#endif
}

bool ReplacementFile::EndWrite()
{
    // The close gives the system the last bytes, so only the state after it tells that the system took every byte.
    m_Stream.close();
    return !m_Stream.fail();
}

bool ReplacementFile::Publish(const std::filesystem::path& target, std::string* reason)
{
#ifdef _WIN32
    const bool published = PublishOpenFile(m_Path, m_Handle, target, reason);
#else
    const bool published = PublishFile(m_Path, target, reason);
#endif
    // With each result, PublishFile decided what stays on the disk. An exception, such as no memory, decides nothing:
    // the destructor then removes the file.
    m_BelongsToPublish = true;
    return published;
}

} // namespace GameEngine::FileSystem
