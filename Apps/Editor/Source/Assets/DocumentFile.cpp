#include "Assets/DocumentFile.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <utility>

namespace GameEngine::Editor
{

DocumentFile::DocumentFile(const std::filesystem::path& path, AssetManager* assets) : m_Path(path, assets)
{
}

void DocumentFile::NoteRead(std::optional<AssetFileContent> content)
{
    m_Path.TakeFileAtPath();
    m_Content = std::move(content);
    m_Found.reset();
}

void DocumentFile::NoteWritten(const AssetFileContent& content)
{
    m_Path.TakeFileAtPath();
    m_Content = content;
    if (std::exchange(m_Found, std::nullopt) == kMissingAssetFile)
        Logger::Log::Warning("'{}' was deleted or moved away by another program, so the save made it again.",
                             PathToUtf8(GetPath()));
}

std::optional<DocumentSave> DocumentFile::FindWhatStopsASave(std::string& outError)
{
    if (!m_Path.MayWrite(outError))
        return DocumentSave::Failed;
    m_Found = FindChangedAssetFile(GetPath(), m_Content);
    if (!m_Found || m_Found == kMissingAssetFile)
        return std::nullopt;
    if (m_Found != kUnreadableAssetFile)
        return DocumentSave::ChangedOnDisk;
    outError = std::format("'{}' cannot be read now, and a save could replace a change in it. Close the program that has it "
                           "open, then save again.",
                           PathToUtf8(GetPath()));
    return DocumentSave::Failed;
}

void DocumentFile::NoteFilesChanged(const AssetManager& assets, std::span<const GUID> changed)
{
    const std::filesystem::path path = GetPath();
    if (!path.empty() && std::ranges::find(changed, assets.GetRegistry().GetAssetGUID(path)) != changed.end())
        m_Look.Begin();
}

bool DocumentFile::FindsNewText()
{
    std::optional<AssetFileContent> found;
    return m_Look.IsActive() && m_Look.Update(GetPath(), m_Content, found) && found && found != kMissingAssetFile &&
           found != kUnreadableAssetFile && !IsTakenByAnotherFile();
}

} // namespace GameEngine::Editor
