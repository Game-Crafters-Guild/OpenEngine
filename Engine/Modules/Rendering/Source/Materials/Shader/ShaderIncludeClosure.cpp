#include "ShaderIncludeClosure.h"

#include "ShaderSourceCache.h"

#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Rendering/Materials/MaterialShaderIncludeRoots.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <string_view>

namespace GameEngine { namespace Rendering {

uint64_t HashShaderBytes(const void* data, size_t size, uint64_t seed)
{
    return Hashing::Fnv1a64(data, size, seed);
}

uint64_t HashShaderString(uint64_t seed, const std::string& s)
{
    const uint64_t h = Hashing::Fnv1a64(std::string_view(s), seed);
    const uint8_t delim = 0xFF;
    return Hashing::Fnv1a64(&delim, 1, h);
}

namespace {

// The first position at or after `position` that is not a space, a tab or a carriage return, or `lineEnd`.
size_t SkipBlanks(const std::string& text, size_t position, size_t lineEnd)
{
    while (position < lineEnd && (text[position] == ' ' || text[position] == '\t' || text[position] == '\r'))
        ++position;
    return position;
}

} // namespace

// One pass with no copy of the source: every compile key, cache hits included, runs this scan.
// A directive counts only when `#` is the first non-blank character of its line. A directive in a `/* */`
// block still counts (an extra file in the key, never a missing one); the macro form has no operand and is skipped.
std::vector<std::string> ScanShaderIncludeDirectives(const std::string& src)
{
    std::vector<std::string> operands;
    size_t lineStart = 0;
    while (lineStart < src.size())
    {
        size_t lineEnd = src.find('\n', lineStart);
        if (lineEnd == std::string::npos)
            lineEnd = src.size();

        size_t p = SkipBlanks(src, lineStart, lineEnd);
        if (p < lineEnd && src[p] == '#')
        {
            p = SkipBlanks(src, p + 1, lineEnd);
            static constexpr char kInclude[] = "include";
            const size_t kLen = sizeof(kInclude) - 1;
            if (lineEnd - p >= kLen && src.compare(p, kLen, kInclude) == 0)
            {
                p = SkipBlanks(src, p + kLen, lineEnd);
                if (p < lineEnd && (src[p] == '"' || src[p] == '<'))
                {
                    const char close = src[p] == '"' ? '"' : '>';
                    const size_t open = ++p;
                    while (p < lineEnd && src[p] != close)
                        ++p;
                    if (p < lineEnd && p > open)
                        operands.emplace_back(src.substr(open, p - open));
                }
            }
        }
        lineStart = lineEnd + 1;
    }
    return operands;
}

bool ReadShaderFileText(const std::filesystem::path& p, std::string& out, std::string* outError)
{
    // SharedFileRead, not std::ifstream: an editor saves a header by renaming a
    // new file over it, and on Windows that rename and a read without delete
    // sharing refuse each other.
    if (ReadFileTextShared(p, out))
        return true;
    if (outError)
        *outError = "Failed to open file: " + PathToNativeUtf8(p);
    return false;
}

namespace {

// The closure walk over a file's already-scanned include operands. Splitting
// this from the text scan is what lets a held file contribute its operands
// without its text being re-scanned.
void CollectFromOperands(const std::vector<std::string>& operands,
                         const std::filesystem::path& requestingDir,
                         const std::vector<std::filesystem::path>& roots, const std::string& rootsSignature,
                         IncludeClosure& out)
{
    ShaderSourceCache& cache = ShaderSourceCache::Get();
    for (const std::string& operand : operands)
    {
        const ShaderSourceCache::ResolutionPtr resolved =
            cache.ResolveInclude(requestingDir, roots, rootsSignature, operand);
        if (!resolved)
            continue;

        const ShaderSourceCache::EntryPtr entry = cache.Read(resolved->Candidate, resolved->Key);
        if (!entry)
        {
            // The file exists but cannot be read: a marker moves the key, and the file stays out of `covered`
            // so that the cache-hit check reads it again and the compile reports it.
            out.paths.push_back(resolved->Key + "<unreadable>");
            out.hashes.push_back(0);
            continue;
        }
        // First visit wins (mirrors FileIncluder's record dedupe) and
        // terminates include cycles.
        if (!out.covered.insert(resolved->Key).second)
            continue;
        out.paths.push_back(resolved->Key);
        out.hashes.push_back(entry->Hash);
        CollectFromOperands(entry->IncludeOperands, resolved->CandidateDir, roots, rootsSignature, out);
    }
}

} // namespace

void CollectIncludeClosure(const std::string& sourceText,
                           const std::filesystem::path& requestingSource,
                           const std::vector<std::filesystem::path>& searchDirs,
                           IncludeClosure& out)
{
    // The top-level text is supplied by the caller -- it can be in-memory source
    // that exists on no disk -- so it is scanned here rather than read.
    CollectFromOperands(ScanShaderIncludeDirectives(sourceText), requestingSource.parent_path(), searchDirs,
                        ShaderSourceCache::MakeRootsSignature(searchDirs), out);
}

std::vector<std::filesystem::path> ResolveShaderIncludes(const std::filesystem::path& source,
                                                         const std::vector<std::filesystem::path>& roots)
{
    // Read from disk, not from the held cache: a caller asks after an edit and before its announcement.
    std::string text;
    if (!ReadShaderFileText(source, text, nullptr))
        return {};
    ShaderSourceCache& cache = ShaderSourceCache::Get();
    const std::string rootsSignature = ShaderSourceCache::MakeRootsSignature(roots);
    std::vector<std::filesystem::path> includes;
    for (const std::string& operand : ScanShaderIncludeDirectives(text))
    {
        std::string refusal;
        const ShaderSourceCache::ResolutionPtr resolved =
            cache.ResolveInclude(source.parent_path(), roots, rootsSignature, operand, &refusal);
        if (!refusal.empty())
        {
            Logger::Log::Warning("ResolveShaderIncludes: '{}' names {}", PathToUtf8(source), refusal);
            continue;
        }
        if (!resolved)
        {
            Logger::Log::Debug("ResolveShaderIncludes: the #include '{}' of '{}' resolves to no file", operand,
                               PathToUtf8(source));
            continue;
        }
        includes.push_back(resolved->Candidate.lexically_normal());
    }
    return includes;
}

}} // namespace GameEngine::Rendering
