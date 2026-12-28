#pragma once

#include <compare>
#include <filesystem>
#include <string>
#include <utility>

namespace GameEngine
{

/// The path of an asset's file, with the name that the file has on disk. Two asset paths are equal when the asset
/// registry has one key for both, so letter case does not count where the platform's default volume ignores it
/// (kDefaultVolumeLetterCase).
class AssetPath
{
public:
    AssetPath() = default;
    AssetPath(std::filesystem::path onDisk) : m_OnDisk(std::move(onDisk)) {}

    /// `path` made absolute and lexically normal, with '/' between the names and each name as given. An absolute `path`
    /// asks the file system nothing.
    static AssetPath Absolute(const std::filesystem::path& path);

    /// This path with the names that the disk has. A folder above that is a link stays the link, and a missing file
    /// keeps the name that it has here. It reads the disk.
    AssetPath WithNameOnDisk() const;

    /// The path to open. Its text is no key: compare two AssetPath, or use Key().
    const std::filesystem::path& OnDisk() const { return m_OnDisk; }
    operator const std::filesystem::path&() const { return m_OnDisk; }

    /// The path as UTF-8 text for a person, a log line or a saved file. It is no key.
    std::string Shown() const;

    /// The key of the asset registry's path maps, as UTF-8 text. It opens no file: "Straße" has the key "strasse".
    std::string Key() const;

    bool empty() const { return m_OnDisk.empty(); }
    void clear() { m_OnDisk.clear(); }

    friend bool operator==(const AssetPath& left, const AssetPath& right) { return left.HasKeyOf(right); }
    // A plain path can be a key or have other letters than the disk. Make an AssetPath of it, then compare.
    friend bool operator==(const AssetPath& left, const std::filesystem::path& right) = delete;
    friend std::strong_ordering operator<=>(const AssetPath& left, const std::filesystem::path& right) = delete;

private:
    bool HasKeyOf(const AssetPath& other) const;

    std::filesystem::path m_OnDisk;
};

} // namespace GameEngine
