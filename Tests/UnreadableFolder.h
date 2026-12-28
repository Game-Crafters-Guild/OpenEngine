#pragma once

#include "Engine/Build/CancellableShellProcess.h"

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::TestUtils
{

/// Takes the right to list a folder away while it lives. A folder in it then gives neither its time nor its kind: on
/// Windows only when it has an UnreadableFolder of its own too, elsewhere always.
/// Use it only on a folder that the test made.
class UnreadableFolder
{
  public:
    explicit UnreadableFolder(std::filesystem::path folder) : m_Folder(std::move(folder)) { SetReadable(false); }
    ~UnreadableFolder() { SetReadable(true); }
    UnreadableFolder(const UnreadableFolder&) = delete;
    UnreadableFolder& operator=(const UnreadableFolder&) = delete;

    /// False for a user whose rights pass over those of the folder.
    bool IsUnreadable() const
    {
        std::error_code ec;
        const std::filesystem::directory_iterator it(m_Folder, ec);
        return static_cast<bool>(ec);
    }

  private:
    void SetReadable(bool readable) const
    {
#ifdef _WIN32
        // *S-1-1-0 names the group of all users in each language of Windows.
        const std::vector<std::string> change = readable ? std::vector<std::string>{"/remove:d", "*S-1-1-0"}
                                                         : std::vector<std::string>{"/deny", "*S-1-1-0:(RD,RA)"};
        (void)RunProcessCaptured("icacls", {m_Folder.string(), change[0], change[1]});
#else
        std::error_code ec;
        using std::filesystem::perms;
        std::filesystem::permissions(m_Folder, readable ? perms::owner_all : perms::none, ec);
#endif
    }

    const std::filesystem::path m_Folder;
};

} // namespace GameEngine::TestUtils
