#include "Assets/SourceFileChange.h"

#include "AssetCore/AssetSave.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"

#include <utility>

namespace GameEngine::Editor
{

bool SourceFileChange::Record(const std::filesystem::path& file, const std::function<bool()>& write)
{
    String before;
    const bool isRead = ReadFileTextShared(file, before);
    if (!write())
        return false;
    const AssetFileContent left = ReadAssetFileContent(file);
    const bool isRecorded = isRead && left != kUnreadableAssetFile && left != kMissingAssetFile;
    m_Before = isRecorded ? std::move(before) : String();
    m_Left = isRecorded ? std::optional(left) : std::nullopt;
    return true;
}

bool SourceFileChange::Undo(const std::filesystem::path& file) const
{
    if (!m_Left)
        return false;
    if (ReadAssetFileContent(file) == AssetFileContentOf(m_Before))
        return true;
    std::optional<AssetFileContent> opened = m_Left;
    const SaveResult saved = SaveOver(file, opened, m_Before);
    if (saved.Answer != SaveAnswer::Saved && saved.Answer != SaveAnswer::FileChanged)
        Logger::Log::Error("{}", DescribeFailedSave(file, saved, "try again"));
    return saved == SaveAnswer::Saved;
}

} // namespace GameEngine::Editor
