#include "Assets/AssetFileLook.h"

namespace GameEngine::Editor
{
namespace
{
// For this time a file that does not read gets another try before the user hears of it. After it, this is the time
// between two tries, because on Windows a try of a locked file blocks for about 10 ms.
constexpr std::chrono::seconds kUnreadableTime{1};
} // namespace

std::optional<AssetFileContent> FindChangedAssetFile(const std::filesystem::path& file,
                                                     const std::optional<AssetFileContent>& last)
{
    const AssetFileContent onDisk = ReadAssetFileContent(file);
    // A document that never had a file loses none.
    const bool isSame = onDisk == last || (onDisk == kMissingAssetFile && !last);
    return isSame ? std::nullopt : std::optional(onDisk);
}

void AssetFileLook::Begin()
{
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    m_Look = Look{.Began = now, .Next = now + kInterval};
}

bool AssetFileLook::Update(const std::filesystem::path& file, const std::optional<AssetFileContent>& last,
                           std::optional<AssetFileContent>& outChanged)
{
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (!m_Look || now < m_Look->Next)
        return false;

    const std::optional<AssetFileContent> changed = FindChangedAssetFile(file, last);
    if (!changed || (changed != kUnreadableAssetFile && changed == m_Look->Last))
    {
        outChanged = changed;
        m_Look.reset();
        return true;
    }
    m_Look->Last = changed;
    m_Look->Next = now + kInterval;
    if (changed != kUnreadableAssetFile || now - m_Look->Began < kUnreadableTime)
        return false;
    outChanged = changed;
    m_Look->Next = now + kUnreadableTime;
    return true;
}

} // namespace GameEngine::Editor
