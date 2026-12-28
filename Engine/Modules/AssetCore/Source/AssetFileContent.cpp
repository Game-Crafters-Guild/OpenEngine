#include "AssetCore/AssetFileContent.h"

#include "FileSystem/SharedFileRead.h"
#include "Types/Fnv1a.h"

namespace GameEngine
{

AssetFileContent AssetFileContentOf(std::string_view bytes)
{
    AssetFileContent content{.Hash = Hashing::kFnv1a64OffsetBasis, .EndsInTheMiddle = !bytes.ends_with('\n')};
    for (const char& byte : bytes)
    {
        if (byte == '\r')
            continue;
        ++content.Size;
        content.Hash = Hashing::Fnv1a64(std::string_view(&byte, 1), content.Hash);
    }
    return content;
}

static AssetFileContent ReadContent(const std::filesystem::path& file, HeldFileWait wait)
{
    String text;
    const OptionalFileRead read = ReadOptionalFileText(file, text, wait);
    if (read == OptionalFileRead::Whole)
        return AssetFileContentOf(text);
    return read == OptionalFileRead::Unreadable ? kUnreadableAssetFile : kMissingAssetFile;
}

AssetFileContent ReadAssetFileContent(const std::filesystem::path& file)
{
    return ReadContent(file, HeldFileWait::Moment);
}

AssetFileContent ReadAssetFileContentToReplace(const std::filesystem::path& file)
{
    return ReadContent(file, HeldFileWait::AsARename);
}

} // namespace GameEngine
