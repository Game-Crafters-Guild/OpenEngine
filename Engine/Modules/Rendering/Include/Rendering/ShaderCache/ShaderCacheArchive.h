#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::FileSystem
{
class ContentArchiveWriter;
}

namespace GameEngine::Rendering
{

/// Adds every file under `cacheRoot` to `writer` at `<entryPrefix>/<path under cacheRoot>`; a .shaderpkg is cut at
/// its stages, so a shared stage is stored once. The writer reads the files when it writes. Returns false, with
/// `error` naming the file, when a file cannot be read or a package cannot be cut.
bool AddShaderCacheToArchive(const std::filesystem::path& cacheRoot,
                             std::string_view entryPrefix,
                             FileSystem::ContentArchiveWriter& writer,
                             std::string& error);

/// The entry prefix of the shader cache in a content archive: the cache folder under the content root.
inline constexpr std::string_view kShaderCacheEntryPrefix = ".Cache/Shaders";

/// True when the mounted content (FileSystem::MountedContent) answers for `file` and its loose file is not what
/// the run reads: the file lies under a content source, and the run is shipped or no loose file is there.
bool ShaderCacheArchiveServes(const std::filesystem::path& file);

} // namespace GameEngine::Rendering
