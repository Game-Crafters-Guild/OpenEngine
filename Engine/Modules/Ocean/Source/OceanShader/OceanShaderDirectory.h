#pragma once

#include <filesystem>

namespace GameEngine::Ocean
{

/**
 * @brief The installed Ocean shader directory, `<install assets root>/Shaders/Ocean`.
 *
 * Every Ocean GPU stage compiles its GLSL from the copy installed with the executable
 * (ApplicationPaths::FindInstalledShaderFolder: the packed file or the disk); the parent of the returned
 * directory is the include root for "Ocean/..." includes.
 *
 * @return The directory when it holds @p requiredShaderFile; empty otherwise, so the
 *         caller disables its stage with a message naming the missing file
 */
std::filesystem::path OceanShaderDirectory(const char* requiredShaderFile);

} // namespace GameEngine::Ocean
