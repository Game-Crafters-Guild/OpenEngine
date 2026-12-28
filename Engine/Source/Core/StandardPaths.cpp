#include "Core/StandardPaths.h"

#include "Core/ApplicationPaths.h"
#include "Types/PathUtils.h"

#include <optional>

namespace GameEngine
{
// The folder name of `appName`, read as UTF-8 on every platform.
static std::filesystem::path FolderName(std::string_view appName)
{
    if (const std::optional<std::filesystem::path> name =
            PathFromUtf8IfValid(ApplicationPaths::SanitizeForFolderName(appName)))
        return *name;
    return PathFromUtf8(ApplicationPaths::SanitizeForFolderName({}));
}

std::filesystem::path StandardPaths::UserDataRoot(std::string_view appName)
{
    return (ApplicationPaths::GetUserDataDirectory() / FolderName(appName)).lexically_normal();
}

std::filesystem::path StandardPaths::UserCacheRoot(std::string_view appName)
{
    return (ApplicationPaths::GetUserCacheDirectory() / FolderName(appName)).lexically_normal();
}

std::filesystem::path StandardPaths::UserLogsRoot(std::string_view appName)
{
    return (UserDataRoot(appName) / "Logs").lexically_normal();
}

std::filesystem::path StandardPaths::GameSavesRoot(std::string_view appName)
{
#if defined(_WIN32)
    // Conventional Windows location for games.
    return (ApplicationPaths::GetUserDocumentsDirectory() / "My Games" / FolderName(appName)).lexically_normal();
#elif defined(__APPLE__)
    return (UserDataRoot(appName) / "Saves").lexically_normal();
#else
    return (UserDataRoot(appName) / "saves").lexically_normal();
#endif
}

} // namespace GameEngine
