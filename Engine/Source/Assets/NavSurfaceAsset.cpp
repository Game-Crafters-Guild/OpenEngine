#include "Assets/NavSurfaceAsset.h"

#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Pathfinding/NavSurfaceFile.h"
#include "Types/PathUtils.h"

namespace GameEngine
{

NavSurfaceAsset::NavSurfaceAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::NavigationSurfaceData, path)
{
}

NavSurfaceAsset::~NavSurfaceAsset()
{
    Unload();
}

bool NavSurfaceAsset::Load()
{
    if (GetState() == AssetState::Loaded)
        return true;
    ByteBuffer bytes;
    if (!Exists() || !ReadFileBytesShared(GetPath(), bytes))
    {
        Logger::Log::Error("Navigation surface data '{}' could not be read", PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }
    return LoadFromData(bytes);
}

bool NavSurfaceAsset::LoadFromData(std::span<const uint8> data)
{
    if (GetState() == AssetState::Loaded)
        return true;
    SetState(AssetState::Loading);
    auto parsed = std::make_shared<Pathfinding::NavSurfaceData>();
    std::string error;
    if (!Pathfinding::ReadNavSurface(data, *parsed, error))
    {
        Logger::Log::Error("Navigation surface data '{}' was not loaded: {}", PathToNativeUtf8(GetPath()), error);
        SetState(AssetState::Failed);
        return false;
    }
    m_Data = std::move(parsed);
    m_Bytes = data.size();
    SetState(AssetState::Loaded);
    return true;
}

void NavSurfaceAsset::Unload()
{
    m_Data.reset();
    m_Bytes = 0;
    SetState(AssetState::Unloaded);
}

size_t NavSurfaceAsset::GetMemoryUsage() const
{
    return m_Bytes;
}

} // namespace GameEngine
