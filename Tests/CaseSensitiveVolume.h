#pragma once

// A volume that keeps letter case: on macOS a case-sensitive disk image, attached here and detached and deleted at
// the end, after a failed test too; on Linux a temporary folder. It changes the mounted volumes, so a test uses it
// only where GE_TEST_CASE_SENSITIVE_VOLUME is set to a value other than 0.

#include "TestTempDir.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace GameEngine::TestUtils
{

inline constexpr const char* kCaseSensitiveVolumeSwitch = "GE_TEST_CASE_SENSITIVE_VOLUME";

class CaseSensitiveVolume
{
  public:
    CaseSensitiveVolume()
    {
        const char* on = std::getenv(kCaseSensitiveVolumeSwitch);
        if (on == nullptr || on[0] == '\0' || on[0] == '0')
        {
            m_SkipReason = std::string("Set ") + kCaseSensitiveVolumeSwitch +
                           "=1 to run the tests on a volume that keeps letter case (on macOS a disk image).";
            return;
        }
#if defined(_WIN32)
        m_SkipReason = "Windows has no volume that keeps letter case that a test can make.";
#else
        m_Folder = MakeUniqueTempDirectory("CaseSensitiveVolume");
#if defined(__APPLE__)
        const std::filesystem::path image = m_Folder / "Volume.dmg";
        const std::filesystem::path mount = m_Folder / "Volume";
        std::error_code mountError;
        std::filesystem::create_directory(mount, mountError);
        if (mountError)
        {
            m_SkipReason = "The mount folder of the disk image could not be made: " + mountError.message();
            return;
        }
        if (Run("hdiutil create -quiet -size 32m -fs 'Case-sensitive APFS' -volname CaseKept " + Quoted(image)) != 0 ||
            Run("hdiutil attach -quiet -nobrowse -mountpoint " + Quoted(mount) + " " + Quoted(image)) != 0)
        {
            m_SkipReason = "hdiutil could not make and attach a case-sensitive disk image.";
            return;
        }
        m_Attached = mount;
        m_Root = mount;
#else
        m_Root = m_Folder;
#endif
        // The volume keeps letter case when a file's name in another case names no file.
        std::ofstream(m_Root / "Probe") << "";
        std::error_code ec;
        if (std::filesystem::exists(m_Root / "probe", ec))
            m_SkipReason = "The volume of the temporary folder ignores letter case.";
        std::filesystem::remove(m_Root / "Probe", ec);
#endif
    }

    ~CaseSensitiveVolume()
    {
        if (!m_Attached.empty() && Run("hdiutil detach -quiet " + Quoted(m_Attached)) != 0)
            Run("hdiutil detach -quiet -force " + Quoted(m_Attached));
        std::error_code ec;
        if (!m_Folder.empty())
            std::filesystem::remove_all(m_Folder, ec);
    }

    CaseSensitiveVolume(const CaseSensitiveVolume&) = delete;
    CaseSensitiveVolume& operator=(const CaseSensitiveVolume&) = delete;

    // Why the volume cannot be used: empty when it can.
    const std::string& SkipReason() const { return m_SkipReason; }

    // The volume's root folder, empty while SkipReason() is not.
    const std::filesystem::path& Root() const { return m_Root; }

  private:
    static int Run(const std::string& command) { return std::system(command.c_str()); }

    // The path as one shell word in single quotes. A single quote in the path ends the quotes, so it is written as
    // '\'' (close, an escaped quote, open again).
    static std::string Quoted(const std::filesystem::path& path)
    {
        std::string quoted = "'";
        for (const char c : path.string())
        {
            if (c == '\'')
                quoted += "'\\''";
            else
                quoted += c;
        }
        return quoted + "'";
    }

    std::string m_SkipReason;
    std::filesystem::path m_Folder;   // the temporary folder that holds the image and its mount point
    std::filesystem::path m_Attached; // the mount point of an attached image, detached when the object goes
    std::filesystem::path m_Root;
};

} // namespace GameEngine::TestUtils
