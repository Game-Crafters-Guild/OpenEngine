// The shader cache that all material cooks of a test process share. A cook takes a program from the cache that it is
// told to reuse when the cache holds the program's key, and the key covers its sources. A program that does not compile
// never gets into the cache, so it fails in each cook.
#pragma once

#include "Assets/ShaderProgramAsset.h"
#include "TestTempDir.h"

#include <filesystem>
#include <system_error>
#include <utility>

namespace GameEngine::TestUtils
{
/// The folder of the shared cache: empty at the first call, deleted when the process ends.
inline const std::filesystem::path& SharedShaderCacheFolder()
{
    static const ScopedTempDir folder{MakeUniqueTempDirectory("shared_shader_cache")};
    return folder.Path();
}

/// Makes the shared cache the writable shader cache of the running engine, which the cook of an export reuses. The
/// engine's shutdown undoes it.
inline void UseSharedShaderCache()
{
    ShaderCacheRoots roots = ShaderProgramAsset::GetShaderCacheRoots();
    roots.Writable = SharedShaderCacheFolder();
    ShaderProgramAsset::SetShaderCacheRoots(std::move(roots));
}

/// Moves each program of the cook's cache `cookCache` that the shared cache lacks into the shared cache. The cache holds
/// one `<key>/program.shaderpkg` for each program.
inline void ShareCookedPrograms(const std::filesystem::path& cookCache)
{
    std::error_code ec;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(cookCache, ec))
    {
        const std::filesystem::path shared = SharedShaderCacheFolder() / entry.path().filename();
        if (std::filesystem::exists(entry.path() / "program.shaderpkg", ec) && !std::filesystem::exists(shared, ec))
            std::filesystem::rename(entry.path(), shared, ec);
    }
}
} // namespace GameEngine::TestUtils
