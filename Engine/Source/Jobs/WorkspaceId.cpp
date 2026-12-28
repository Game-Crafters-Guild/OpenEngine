#include "Jobs/WorkspaceId.h"

#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "Types/Sha1.h"

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

namespace GameEngine
{

// The id keeps the first 8 bytes of the digest: 16 hex digits.
constexpr std::size_t kIdDigestBytes = 8u;

std::string WorkspaceId::Compute(const std::filesystem::path& projectRoot)
{
    // Hash the lexically normal form when the root query fails (link loop or missing search permission).
    std::error_code errorCode;
    std::filesystem::path hashedRoot = std::filesystem::weakly_canonical(projectRoot, errorCode);
    if (errorCode)
        hashedRoot = projectRoot.lexically_normal();
    // Keep the native form; the generic form would change the id of every Windows project.
    const std::string nativeRoot = PathToNativeUtf8(hashedRoot);
    const Hashing::Sha1Digest digest = Hashing::ComputeSha1(nativeRoot);
    std::string workspaceId;
    AppendHexBytes(workspaceId, std::span(digest).first<kIdDigestBytes>());
    return workspaceId;
}

} // namespace GameEngine

