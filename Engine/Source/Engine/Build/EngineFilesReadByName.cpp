#include "Engine/Build/EngineFilesReadByName.h"

#include "FileSystem/FileSystem.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Types/PathUtils.h"

#include <array>
#include <system_error>

namespace fs = std::filesystem;

namespace GameEngine {

namespace {

constexpr std::array<const char*, 1> kEngineFilesPlayerReadsByName = {Rendering::kSkyMoonFullTextureRelativePath};

} // namespace

std::span<const char* const> EngineFilesPlayerReadsByName()
{
    return kEngineFilesPlayerReadsByName;
}

bool StageEngineFilesPlayerReadsByName(const fs::path& installAssetsRoot, const fs::path& contentRoot,
                                       std::string& error)
{
    for (const char* relativePath : kEngineFilesPlayerReadsByName)
    {
        const fs::path source = (installAssetsRoot / relativePath).make_preferred();
        const fs::path destination = (contentRoot / "Assets" / relativePath).make_preferred();
        std::error_code ec;
        if (!fs::is_regular_file(source, ec))
        {
            error = "Build: the engine file '" + PathToUtf8(source) +
                    "' is missing from the Editor's install assets, and the exported game opens it by name. "
                    "Build or reinstall the Editor so the file is staged beside it, then export again.";
            return false;
        }
        if (!FileSystem::CopyFileContents(source, destination))
        {
            error = "Build: cannot copy the engine file '" + PathToUtf8(source) + "' to '" +
                    PathToUtf8(destination) + "'. The engine log gives the reason.";
            return false;
        }
    }
    return true;
}

} // namespace GameEngine
