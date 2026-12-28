#include "AssetCore/AssetSave.h"

#include "AssetCore/Asset.h"
#include "AssetCore/PathNormalization.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <format>
#include <ostream>

namespace GameEngine
{

// What stops a save over `file` that a copy in memory was made from when it held `opened`.
static SaveResult CompareWithFile(const std::filesystem::path& file, const std::optional<AssetFileContent>& opened)
{
    const AssetFileContent onDisk = ReadAssetFileContentToReplace(file);
    if (onDisk == kUnreadableAssetFile && onDisk != opened)
        return {SaveAnswer::FileUnreadable,
                "it does not read now, so the editor cannot tell if it changed; the file is as it was"};
    if (onDisk != kMissingAssetFile && onDisk != opened)
        return {SaveAnswer::FileChanged,
                "it changed after the editor read it, and a save would delete what it holds now; the file is as it was"};
    return {};
}

SaveResult SaveOver(const std::filesystem::path& file, std::optional<AssetFileContent>& opened, std::string_view bytes)
{
    SaveResult compared;
    std::string reason;
    const bool isWritten = FileSystem::ReplaceFileContents(
        file, [bytes](std::ostream& out) { out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); },
        &reason,
        [&]
        {
            compared = CompareWithFile(file, opened);
            return compared == SaveAnswer::Saved;
        });
    if (compared != SaveAnswer::Saved)
        return compared;
    if (!isWritten)
        return {SaveAnswer::WriteFailed, std::move(reason)};
    opened = AssetFileContentOf(bytes);
    return {};
}

SaveResult CheckAssetSave(const Asset& asset)
{
    SaveResult compared = CompareWithFile(asset.GetPath(), asset.m_SourceContent);
    const bool isNotLoaded = asset.HasFailed() || asset.KeptAfterRefusal();
    return compared == SaveAnswer::FileChanged && isNotLoaded ? NotLoadedSaveResult() : compared;
}

SaveResult ReplaceAssetFile(const Asset& asset, const std::filesystem::path& file, std::string_view bytes)
{
    // The path of the asset and `file` can differ in letter case and still name one file.
    if (AssetPath(file) == asset.GetPath())
    {
        const SaveResult checked = CheckAssetSave(asset);
        return checked == SaveAnswer::Saved ? SaveOver(file, asset.m_SourceContent, bytes) : checked;
    }
    if (asset.HasFailed())
        return NotLoadedSaveResult();
    if (std::string reason; !FileSystem::ReplaceFileContents(file, bytes, &reason))
        return {SaveAnswer::WriteFailed, std::move(reason)};
    return {};
}

SaveResult NotLoadedSaveResult()
{
    return {SaveAnswer::NotLoaded,
            "the file on disk does not load, and a save would delete what it holds; the file is as it was"};
}

std::string DescribeFailedSave(const std::filesystem::path& file, const SaveResult& result, std::string_view retry)
{
    const std::string name = PathToNativeUtf8(file);
    switch (result.Answer)
    {
    case SaveAnswer::FileChanged:
        return std::format("'{}' is not saved, because the file changed after the editor read it, and a save would delete "
                           "what it holds now. If the file does not load, repair it, then {}.",
                           name, retry);
    case SaveAnswer::NotLoaded:
        return std::format("'{}' is not saved, because the file on disk does not load, and a save would delete what it "
                           "holds. Repair the file, then {}.",
                           name, retry);
    case SaveAnswer::FileUnreadable:
        return std::format("'{}' is not saved, because the file does not read now, so the editor cannot tell if it "
                           "changed. Make it readable, close any program that has it open, then {}.",
                           name, retry);
    case SaveAnswer::WriteFailed:
        return std::format("cannot write '{}': {}. Make the file writable, close any program that has it open, and free "
                           "space on its drive, then {} before you close the editor.",
                           name, result.Reason, retry);
    case SaveAnswer::Saved:
        break;
    }
    return {};
}

bool LogFailedSave(std::string_view kind, const std::filesystem::path& file, const SaveResult& result)
{
    if (result == SaveAnswer::Saved)
        return true;
    Logger::Log::Error("{}: {}", kind, DescribeFailedSave(file, result, "try again"));
    return false;
}

} // namespace GameEngine
