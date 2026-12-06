#pragma once
#include <string>
#include <filesystem>
#include "Jobs/WorkspaceId.h"

namespace GameEngine {

// Returns the per-workspace compile server pipe name, e.g., "GE_CompileServer_<id>".
// Uses a stable WorkspaceId derived from the absolute project root path.
inline std::string ComputeCompileServerPipeName(const std::filesystem::path& projectRoot)
{
    return std::string("GE_CompileServer_") + WorkspaceId::Compute(projectRoot);
}

} // namespace GameEngine

