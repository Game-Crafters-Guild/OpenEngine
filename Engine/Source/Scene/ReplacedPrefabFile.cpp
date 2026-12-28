#include "Scene/ReplacedPrefabFile.h"

#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"

#include <format>
#include <new>
#include <system_error>
#include <utility>

namespace GameEngine::Scene
{

bool ReplacedPrefabFile::Capture(const std::filesystem::path& file, std::string& reason)
{
    if (!m_File.Capture(file, reason))
        return false;
    const std::string name = PathToNativeUtf8(file.filename());
    m_NotBack = m_File.HadFile()
                    ? std::format(" The old prefab did not come back, so {0} holds the new one. The old one is in {1}. "
                                  "Delete {0}, then give that file the name {0}.",
                                  name, PathToUtf8(m_File.GetKeptPath()))
                    : std::format(" The new file {} could not be deleted. Delete it, then try again.", name);
    return true;
}

bool ReplacedPrefabFile::PutBack(std::string& error)
{
    std::error_code cause;
    if (m_File.Restore(cause))
        return true;
    try
    {
        error += m_NotBack;
    }
    catch (const std::bad_alloc&)
    {
        error = std::move(m_NotBack);
    }
    try
    {
        error += std::format(" The system says: {}.", FileSystem::SystemReason(cause));
    }
    catch (const std::bad_alloc&)
    {
        // The error then has no words of the system.
    }
    return false;
}

} // namespace GameEngine::Scene
