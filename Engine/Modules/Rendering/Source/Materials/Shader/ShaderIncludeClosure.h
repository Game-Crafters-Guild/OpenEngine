#pragma once

// Textual #include closure of a shader source, and the content hashing the
// compile cache key is built from. Independent of any shader compiler: the key
// a runtime uses to ADDRESS a cached program must be computable on a runtime
// that cannot compile one.

#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine { namespace Rendering {

// The start value of every shader key: the FNV-1a 64 offset basis without its last digit, not the
// standard basis. Cached program keys and cache folder names hold values made from it: keep it.
inline constexpr uint64_t kShaderHashOffsetBasis = 1469598103934665603ull;

// FNV-1a 64 over raw bytes (Hashing::Fnv1a64). Seeded so callers can hash many inputs into one key.
uint64_t HashShaderBytes(const void* data, size_t size, uint64_t seed = kShaderHashOffsetBasis);

// Hash a string and then one delimiter byte, so "ab"+"c" and "a"+"bc" hash differently.
uint64_t HashShaderString(uint64_t seed, const std::string& s);

bool ReadShaderFileText(const std::filesystem::path& p, std::string& out, std::string* outError);

// Operands of each `#include "x"` / `#include <x>` directive, in source order.
std::vector<std::string> ScanShaderIncludeDirectives(const std::string& src);

// The content of a source's textual #include closure, which the cache key hashes.
// Composed shaders reach their surface and the shared includes through #include, so the key hashes the
// content of every included file: an edit that keeps the length and the time stamp still changes the key.
struct IncludeClosure
{
    // Resolved absolute paths in scan order, paired with their content hashes.
    // Order is deterministic (depth-first over the source text), so the folded
    // key is stable for stable content. The paths are DIAGNOSTIC and dependency-
    // tracking data only — they are machine-specific and never enter the key.
    std::vector<std::string> paths;
    std::vector<uint64_t> hashes;
    // Same spelling as ShaderCacheInfo::Include::path, so a cache-hit
    // revalidation can tell which recorded includes the key already covers.
    FastHashSet<std::string> covered;
};

// Walks the #include closure of `sourceText` in the compiler's search order: the requesting source's directory,
// then `searchDirs`; the first path that exists wins. Conditionals are not evaluated, so the closure is a
// superset of what a variant compiles: an extra file can cost a recompile, never stale SPIR-V.
void CollectIncludeClosure(const std::string& sourceText,
                           const std::filesystem::path& requestingSource,
                           const std::vector<std::filesystem::path>& searchDirs,
                           IncludeClosure& out);

}} // namespace GameEngine::Rendering
