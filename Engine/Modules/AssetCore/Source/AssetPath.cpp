#include "AssetCore/AssetPath.h"

#include "AssetCore/PathNormalization.h"
#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"

#include <array>
#include <string_view>
#include <system_error>

namespace GameEngine
{

namespace
{

// The longest path that is read on the stack. A longer path, or one that is not ASCII, takes memory.
using StackKey = std::array<char, 1024>;
constexpr bool kFoldsCase = kDefaultVolumeLetterCase == PathLetterCase::Ignored;

// The last name of `path` in the form in which two names compare.
std::string NameKey(const std::filesystem::path& path)
{
    return AssetPaths::FoldStorePathKey(PathToUtf8(path.filename()));
}

} // namespace

AssetPath AssetPath::Absolute(const std::filesystem::path& path)
{
    StackKey buffer;
    if (const std::string_view normal = AssetPaths::TryWriteNormalPathKey(path, false, buffer); !normal.empty())
        return AssetPath(PathFromUtf8(normal));
    if (path.empty())
        return {};
    std::error_code error;
    const std::filesystem::path absolute = path.is_absolute() ? path : std::filesystem::absolute(path, error);
    return AssetPath((error ? path : absolute).lexically_normal().generic_string<std::filesystem::path::value_type>());
}

AssetPath AssetPath::WithNameOnDisk() const
{
    if (!kFoldsCase || !m_OnDisk.has_filename())
        return *this;
    AssetPath found = Absolute(FileSystem::EntryAsOnDisk(m_OnDisk));
    if (found == *this)
        return found;
    // A folder above is a link: the names after it come from the disk, and the link keeps its place.
    std::filesystem::path above = Absolute(m_OnDisk);
    std::filesystem::path below;
    while (NameKey(above) == NameKey(found) && above.has_relative_path())
    {
        below = below.empty() ? found.m_OnDisk.filename() : found.m_OnDisk.filename() / below;
        above = above.parent_path();
        found = found.m_OnDisk.parent_path();
    }
    return below.empty() ? *this : Absolute(above / below);
}

std::string AssetPath::Shown() const
{
    return PathToUtf8(m_OnDisk);
}

std::string AssetPath::Key() const
{
    StackKey buffer;
    if (const std::string_view key = AssetPaths::TryWriteNormalPathKey(m_OnDisk, kFoldsCase, buffer); !key.empty())
        return std::string(key);
    return PathToUtf8(AssetPaths::NormalizePathForMap(m_OnDisk));
}

bool AssetPath::HasKeyOf(const AssetPath& other) const
{
    if (m_OnDisk.native() == other.m_OnDisk.native())
        return true;
    StackKey ownBuffer;
    StackKey otherBuffer;
    const std::string_view ownKey = AssetPaths::TryWriteNormalPathKey(m_OnDisk, kFoldsCase, ownBuffer);
    const std::string_view otherKey = AssetPaths::TryWriteNormalPathKey(other.m_OnDisk, kFoldsCase, otherBuffer);
    if (!ownKey.empty() && !otherKey.empty())
        return ownKey == otherKey;
    return Key() == other.Key();
}

} // namespace GameEngine
