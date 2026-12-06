#pragma once

#include "AssetCore/Asset.h"

#include <concepts>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine
{

/// The format of the data file that parses into `TData`: `kType` (the asset type), `kNoun` (the log's
/// name for the file) and `Parse` (the parser of the file's bytes). The header of each asset type specializes it.
template <typename TData>
struct DataAssetFormat;

/// A data type whose DataAssetFormat gives the asset type, the noun and a parser of the file's bytes.
template <typename TData>
concept DataAssetFile = requires(std::span<const uint8> bytes, TData& data, std::string& error) {
    { DataAssetFormat<TData>::kType } -> std::convertible_to<AssetType>;
    { DataAssetFormat<TData>::kNoun } -> std::convertible_to<const char*>;
    { DataAssetFormat<TData>::Parse(bytes, data, error) } -> std::same_as<bool>;
};

/// The bytes of a text file as text, for the Parse of a text format.
inline std::string_view DataAssetText(std::span<const uint8> bytes)
{
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

/// A data file as an asset, created by the asset type registry's factory (CoreAssetRegistrations).
/// `TData` is the parsed data of the file. The loaded data is immutable and held through a shared pointer:
/// a reload parses new data and publishes it, and a file that does not parse keeps the last good data
/// published. GetData is safe from any thread. The other members are in DataAsset.inl, as Engine.dll
/// exports no template instance.
template <DataAssetFile TData>
class DataAsset : public Asset
{
  public:
    DataAsset(const GUID& guid, const std::filesystem::path& path) : Asset(guid, DataAssetFormat<TData>::kType, path)
    {
    }

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    /// The published data; null until loaded.
    std::shared_ptr<const TData> GetData() const;

  protected:
    bool ReloadFromData(std::span<const uint8> data) override;

  private:
    // The parsed data, or null with the reason logged.
    std::shared_ptr<const TData> ParseBytes(std::span<const uint8> data) const;
    void Publish(std::shared_ptr<const TData> data);

    // Guards m_Data: each critical section is one shared_ptr copy or swap.
    mutable std::mutex m_DataMutex;
    std::shared_ptr<const TData> m_Data;
};

} // namespace GameEngine

#include "AssetCore/DataAsset.inl"
