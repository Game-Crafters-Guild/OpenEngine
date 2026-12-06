#pragma once

// The Rendering-internal half of ShaderCacheArchive.h: the read path of a run and the stage cut of the export.
// Standard library and the header-only Types module only, so the standalone ShaderReflect tool compiles its includers.
#include "Types/ByteRun.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Rendering
{

/// The roots a program is probed in, in order; the writable root is last. A shipped run probes the mounted
/// archive and no other read-only root; a development run probes it after the read-only roots.
std::vector<std::filesystem::path> ShaderCacheProbeRoots(const std::vector<std::filesystem::path>& readOnlyRoots,
                                                         const std::filesystem::path& writableRoot);

/// Reads the bytes of `file` as the run sees it: from the archive when it serves the file, else the loose file.
/// Returns false when the file is in neither, and logs one error when the archive holds the file but cannot read it.
bool ReadShaderCacheFile(const std::filesystem::path& file, std::vector<std::uint8_t>& out);

/// Cut the container `bytes` into runs in file order that join to `bytes`: each stage chunk is a run of its own,
/// and the bytes between stages are the other runs. False, with the reason, for a container that the reader
/// refuses or whose chunks leave a gap.
bool SplitShaderPackageAtStages(std::span<const std::uint8_t> bytes,
                                std::vector<ByteRun>& out,
                                std::string* outError = nullptr);

} // namespace GameEngine::Rendering
