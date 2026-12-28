#pragma once

#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>
#include <system_error>

namespace GameEngine::FileSystem
{

/// The temporary file of a replacement: created, written, then put in place of its target. On Windows a handle with
/// DELETE access stays open from the create to the rename. Another program can then open the file only when it shares
/// delete, which does not stop the rename, and no child program inherits a handle on the file.
class ReplacementFile
{
public:
    /// The file at `path`, beside the target. Create makes it.
    explicit ReplacementFile(const std::filesystem::path& path);
    /// Removes the file, unless Publish returned: PublishFile then decided what stays on the disk.
    ~ReplacementFile();

    ReplacementFile(const ReplacementFile&) = delete;
    ReplacementFile& operator=(const ReplacementFile&) = delete;

    /// Creates the file and opens its stream; an existing file becomes empty. Call it once. Gives the system's error when
    /// the file cannot be created.
    std::error_code Create();

    std::ostream& Stream() { return m_Stream; }

    /// Closes the stream. False when the system did not take every byte; errno then holds the cause.
    bool EndWrite();

    /// Makes the written file `target`, as PublishFile does. Call it once, after an EndWrite that gave true.
    bool Publish(const std::filesystem::path& target, std::string* reason);

private:
    std::filesystem::path m_Path;
    std::filesystem::path m_SystemPath; // SystemPathOf(m_Path)
    std::ofstream m_Stream;
#ifdef _WIN32
    void* m_Handle = nullptr; // HANDLE with DELETE access; null when the create failed.
#endif
    bool m_BelongsToPublish = false; // Publish returned, so the destructor removes no file.
};

} // namespace GameEngine::FileSystem
