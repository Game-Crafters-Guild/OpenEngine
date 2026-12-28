#pragma once

#include <cstdlib>
#include <string>

namespace GameEngine::TestUtils
{

/// Why a live git test skips: how to give it the repository that it clones.
inline constexpr const char* kLivePackageRepositoryHelp =
    "Set GE_GIT_E2E_REPOSITORY to the https address of a git repository that holds packages/sample-water at "
    "the tags v0.1.0 and v0.2.1, and packages/sample-tools at v0.1.0.";

/// The address in GE_GIT_E2E_REPOSITORY, for the tests that clone packages over the network. Empty when it is not set.
inline std::string LivePackageRepository()
{
    const char* address = std::getenv("GE_GIT_E2E_REPOSITORY");
    return address ? address : "";
}

} // namespace GameEngine::TestUtils
