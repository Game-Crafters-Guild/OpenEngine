#pragma once

#include "Core/ApplicationPaths.h"
#include "Engine/Build/BuildPipeline.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"

#include <cstdint>
#include <filesystem>
#include <system_error>
#include <utility>

namespace GameEngine::TestUtils
{
/// An export that runs its material cook and then leaves the cooked programs out of the game. For a test that checks
/// the cook but reads no shader of the exported game: the programs are most of the bytes that an export packs. A test
/// that checks nothing of the cook uses ExportWithoutMaterialCook.
class ExportWithoutCookedPrograms : public BuildPipeline
{
public:
    ExportWithoutCookedPrograms() : BuildPipeline(nullptr)
    {
        BuildStep step;
        step.name = "leave the cooked programs out";
        step.phase = BuildStep::Phase::PostAssetCopy;
        step.execute = RemoveCookedPrograms;
        RegisterStep(std::move(step));
    }

private:
    // Fails the export when there is no program to remove.
    static bool RemoveCookedPrograms(BuildContext& context)
    {
        // The content of a Mac export is in its bundle, `<game>.app`.
        std::filesystem::path contentRoot = context.stagingDir;
        for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(context.stagingDir))
            if (entry.path().extension() == ".app")
                contentRoot = ApplicationPaths::InstallContentRootFor(entry.path() / "Contents" / "MacOS");
        std::error_code ec;
        const std::uintmax_t removed =
            std::filesystem::remove_all(contentRoot / Rendering::kShaderCacheEntryPrefix, ec);
        return !ec && removed > 0;
    }
};
} // namespace GameEngine::TestUtils
