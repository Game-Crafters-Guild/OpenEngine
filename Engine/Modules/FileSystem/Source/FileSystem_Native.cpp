#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"

namespace GameEngine::FileSystem
{

std::filesystem::path ProjectLibraryRoot()
{
    return {};
}

bool IsCaseSensitive()
{
    return kDefaultVolumeLetterCase == PathLetterCase::Kept;
}

} // namespace GameEngine::FileSystem
