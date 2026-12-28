#pragma once

#include <filesystem>
#include <span>
#include <string>

namespace GameEngine {

/// The engine files a Player opens by file name under its install assets root, outside the asset
/// database (the sky's moon picture), each as a path relative to that root.
std::span<const char* const> EngineFilesPlayerReadsByName();

/// Copies each engine file a Player opens by file name (the sky's moon picture) from
/// `installAssetsRoot` (the Editor's own install assets) to `contentRoot / "Assets"` at the same
/// relative path, so an exported game finds it on every platform. Only the files are copied,
/// never their folders.
///
/// Returns false on the first file that is missing or does not copy, with `error` naming it.
bool StageEngineFilesPlayerReadsByName(const std::filesystem::path& installAssetsRoot,
                                       const std::filesystem::path& contentRoot,
                                       std::string& error);

} // namespace GameEngine
