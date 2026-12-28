#include "OceanShaderDirectory.h"

#include "Core/ApplicationPaths.h"

namespace GameEngine::Ocean
{

std::filesystem::path OceanShaderDirectory(const char* requiredShaderFile)
{
    return ApplicationPaths::FindInstalledShaderFolder("Ocean", requiredShaderFile);
}

} // namespace GameEngine::Ocean
