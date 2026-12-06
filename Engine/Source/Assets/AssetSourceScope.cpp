#include "AssetSourceScope.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"

#include <mutex>
#include <shared_mutex>
#include <system_error>

namespace GameEngine {

AssetSourceScope::AssetSourceScope()
{
    AssetManager* assetManager = AssetManager::GetThreadCurrent();
    if (!assetManager)
        assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (assetManager)
        m_Registry = &assetManager->GetRegistry();
}

bool AssetSourceScope::Contains(const std::filesystem::path& file) const
{
    if (!m_Registry)
        return true;
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(file, ec);
    if (ec)
        return false;
    return m_Registry->IsInsideAssetSource(absolute.lexically_normal());
}

std::optional<bool> AssetSourceScope::ContainsWithoutDisk(const std::filesystem::path& file) const
{
    if (!m_Registry)
        return true;
    if (!file.is_absolute())
        return std::nullopt;
    const std::filesystem::path normal = file.lexically_normal();
    {
        std::shared_lock<std::shared_mutex> readLock(m_Registry->m_RegistryMutex);
        if (m_Registry->FindSourceForPath(normal))
            return true;
    }
    if (!m_Registry->IsOnAssetSourceDrive(normal))
        return false;
    return std::nullopt;
}

bool AssetSourceScope::IsOnSourceDrive(const std::filesystem::path& file) const
{
    if (!m_Registry)
        return true;
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(file, ec);
    return !ec && m_Registry->IsOnAssetSourceDrive(absolute);
}

void AssetSourceScope::WarnFileOutside(const std::filesystem::path& model, const std::filesystem::path& file) const
{
    if (m_Registry)
        m_Registry->WarnFileOutsideProject(model, file);
}

} // namespace GameEngine
