#pragma once

#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <string>
#include <string_view>
#include <utility>

namespace GameEngine
{

template <DataAssetFile TData>
bool DataAsset<TData>::Load()
{
    ByteBuffer bytes;
    if (!ReadFileBytesShared(GetPath(), bytes))
    {
        Logger::Log::Error("{} '{}' could not be read", DataAssetFormat<TData>::kNoun, PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }
    return LoadFromData(bytes);
}

template <DataAssetFile TData>
bool DataAsset<TData>::LoadFromData(std::span<const uint8> data)
{
    std::shared_ptr<const TData> parsed = ParseBytes(data);
    if (!parsed)
    {
        SetState(AssetState::Failed);
        return false;
    }
    Publish(std::move(parsed));
    SetState(AssetState::Loaded);
    return true;
}

template <DataAssetFile TData>
void DataAsset<TData>::Unload()
{
    Publish(nullptr);
    SetState(AssetState::Unloaded);
}

template <DataAssetFile TData>
std::shared_ptr<const TData> DataAsset<TData>::GetData() const
{
    std::lock_guard lock(m_DataMutex);
    return m_Data;
}

template <DataAssetFile TData>
bool DataAsset<TData>::ReloadFromData(std::span<const uint8> data)
{
    std::shared_ptr<const TData> parsed = ParseBytes(data);
    if (!parsed)
        return false;
    Publish(std::move(parsed));
    return true;
}

template <DataAssetFile TData>
std::shared_ptr<const TData> DataAsset<TData>::ParseBytes(std::span<const uint8> data) const
{
    auto parsed = std::make_shared<TData>();
    std::string error;
    if (!DataAssetFormat<TData>::Parse(data, *parsed, error))
    {
        Logger::Log::Error("{} '{}' was not loaded: {}", DataAssetFormat<TData>::kNoun, PathToNativeUtf8(GetPath()), error);
        return nullptr;
    }
    // A data type with a StableId takes the GUID of the asset that loaded it.
    if constexpr (requires { parsed->StableId = GUID(); })
        parsed->StableId = GetGUID();
    return parsed;
}

template <DataAssetFile TData>
void DataAsset<TData>::Publish(std::shared_ptr<const TData> data)
{
    {
        std::lock_guard lock(m_DataMutex);
        m_Data.swap(data);
    }
    // `data` holds the previous data now and is released here, outside the lock.
}

} // namespace GameEngine
