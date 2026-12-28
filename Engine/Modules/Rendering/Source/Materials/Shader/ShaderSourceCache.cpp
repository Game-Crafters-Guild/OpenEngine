#include "ShaderSourceCache.h"

#include "FileSystem/Content/ContentSources.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "ShaderIncludeClosure.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <optional>
#include <type_traits>
#include <utility>

namespace GameEngine { namespace Rendering {

namespace {

// Files this thread has read from disk through the cache, a failed read included.
thread_local uint64_t t_FileReadsOnThisThread = 0;

// `dir / operand` when the mounted content or the disk has a file there.
ShaderSourceCache::ResolutionPtr TryResolveIn(const std::filesystem::path& dir, const std::filesystem::path& operand)
{
    std::filesystem::path candidate = dir / operand;
    if (!FileSystem::ContentOrDiskHasFile(candidate))
        return nullptr;
    auto resolution = std::make_shared<ShaderSourceCache::Resolution>();
    resolution->Key = ShaderSourceCache::NormalizedKey(candidate);
    resolution->CandidateDir = candidate.parent_path();
    resolution->Candidate = std::move(candidate);
    return resolution;
}

// Appends a search root or a material's folder as exact UTF-8 text in its native form, for a cache key. A name
// that is not valid UTF-16 throws, so two such names never share one key. It is a template, so only the branch
// for the path width of this platform compiles. Where the native text is narrow (macOS, Linux), it appends
// native(), which holds the same bytes.
template <typename Path>
void AppendRootText(std::string& key, const Path& root)
{
    if constexpr (std::is_same_v<typename Path::value_type, char>)
    {
        key += root.native();
    }
    else
    {
        const std::u8string text = root.u8string();
        key.append(reinterpret_cast<const char*>(text.data()), text.size());
    }
}

} // namespace

ShaderSourceCache& ShaderSourceCache::Get()
{
    static ShaderSourceCache instance;
    return instance;
}

std::string ShaderSourceCache::NormalizedKey(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::path absolutePath = std::filesystem::absolute(path, ec);
    if (ec)
        absolutePath = path;
    return PathToNativeUtf8(absolutePath.lexically_normal());
}

std::string ShaderSourceCache::MakeRootsSignature(const std::vector<std::filesystem::path>& roots)
{
    // Each root's text with a newline between each pair, in one block. A wide native unit (Windows UTF-16) becomes
    // at most three UTF-8 bytes, so the block holds a root with letters outside ASCII too.
    constexpr size_t kMaxUtf8BytesPerNativeUnit = std::is_same_v<std::filesystem::path::value_type, char> ? 1 : 3;
    size_t length = roots.empty() ? 0 : roots.size() - 1;
    for (const std::filesystem::path& root : roots)
        length += root.native().size() * kMaxUtf8BytesPerNativeUnit;
    std::string signature;
    signature.reserve(length);
    for (size_t index = 0; index < roots.size(); ++index)
    {
        if (index > 0)
            signature += '\n';
        AppendRootText(signature, roots[index]);
    }
    return signature;
}

ShaderSourceCache::EntryPtr ShaderSourceCache::Read(const std::filesystem::path& path,
                                                    const std::string& normalizedKey)
{
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        const auto it = m_Entries.find(normalizedKey);
        if (it != m_Entries.end())
            return it->second;
        generation = m_Generation;
    }

    // Read, hash and scan outside the lock: on a cold cache a parallel prewarm
    // must not serialize every worker behind one file read.
    std::string bytes;
    ++t_FileReadsOnThisThread;
    if (!ReadShaderFileText(path, bytes, nullptr))
        return nullptr;
    auto entry = std::make_shared<Entry>();
    entry->Hash = HashShaderBytes(bytes.data(), bytes.size());
    entry->IncludeOperands = ScanShaderIncludeDirectives(bytes);
    entry->Bytes = std::move(bytes);

    std::lock_guard<std::mutex> lock(m_Mutex);
    // Read before an announcement: the bytes may predate the edit it announced,
    // so they serve this caller only.
    if (generation != m_Generation)
        return entry;
    // Two workers racing a cold file read the same bytes; the first stored wins
    // so every later reader shares one snapshot.
    return m_Entries.try_emplace(normalizedKey, std::move(entry)).first->second;
}

bool ShaderSourceCache::ReadText(const std::filesystem::path& path, std::string& out)
{
    const EntryPtr entry = Read(path, NormalizedKey(path));
    if (!entry)
        return false;
    out = entry->Bytes;
    return true;
}

ShaderSourceCache::TextureSlotsPtr ShaderSourceCache::TextureSlots(const std::filesystem::path& path,
                                                                   const std::string& normalizedKey)
{
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        const auto it = m_TextureSlots.find(normalizedKey);
        if (it != m_TextureSlots.end())
            return it->second;
        generation = m_Generation;
    }

    // Parse outside the lock, as Read reads: an owner-thread lookup never waits for a worker's parse.
    const EntryPtr entry = Read(path, normalizedKey);
    if (!entry)
        return nullptr;
    TextureSlotsPtr slots = std::make_shared<const TextureSlotResolution>(ShaderComposer::ResolveTextureSlots(entry->Bytes));

    std::lock_guard<std::mutex> lock(m_Mutex);
    // Parsed from bytes read before an announcement: they serve this caller only.
    if (generation != m_Generation)
        return slots;
    return m_TextureSlots.try_emplace(normalizedKey, std::move(slots)).first->second;
}

bool ShaderSourceCache::HoldsTextureSlots(const std::string& normalizedKey)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_TextureSlots.contains(normalizedKey);
}

uint64_t ShaderSourceCache::FileReadsOnThisThreadForTest()
{
    return t_FileReadsOnThisThread;
}

ShaderSourceCache::ResolutionPtr ShaderSourceCache::Resolve(const std::filesystem::path& requestingDir,
                                                            const std::vector<std::filesystem::path>& roots,
                                                            const std::string& rootsSignature,
                                                            const std::string& operand)
{
    // Reused per thread: the walk resolves every directive of every program, so the
    // memo key's buffer is kept rather than rebuilt from nothing per directive.
    thread_local std::string memoKey;
    memoKey.clear();
    AppendRootText(memoKey, requestingDir);
    memoKey += '\n';
    memoKey += operand;

    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        const auto rootsIt = m_Resolutions.find(rootsSignature);
        if (rootsIt != m_Resolutions.end())
        {
            const auto it = rootsIt->second.find(memoKey);
            if (it != rootsIt->second.end())
                return it->second;
        }
        generation = m_Generation;
    }

    // The operand is UTF-8 text from a shader file. An operand that is not valid UTF-8 names no file.
    const std::optional<std::filesystem::path> operandPath = PathFromUtf8IfValid(operand);
    ResolutionPtr resolution;
    if (operandPath && !requestingDir.empty())
        resolution = TryResolveIn(requestingDir, *operandPath);
    for (size_t i = 0; operandPath && !resolution && i < roots.size(); ++i)
        resolution = TryResolveIn(roots[i], *operandPath);

    std::lock_guard<std::mutex> lock(m_Mutex);
    if (generation != m_Generation)
        return resolution;
    return m_Resolutions[rootsSignature].try_emplace(memoKey, std::move(resolution)).first->second;
}

ShaderSourceCache::ResolutionPtr ShaderSourceCache::ResolveInclude(const std::filesystem::path& requestingDir,
                                                                   const std::vector<std::filesystem::path>& roots,
                                                                   const std::string& rootsSignature,
                                                                   const std::string& operand, std::string* outRefusal)
{
    ResolutionPtr resolution = Resolve(requestingDir, roots, rootsSignature, operand);
    if (!resolution)
        return nullptr;
    // Only an operand with '..' or a root can name a file outside the folder that it is joined to.
    const std::filesystem::path spelled = PathFromUtf8(operand);
    const bool canLeave = spelled.has_root_path() ||
                          std::any_of(spelled.begin(), spelled.end(), [](const auto& part) { return part == ".."; });
    if (!canLeave)
        return resolution;

    const auto whole = [](const std::filesystem::path& path) {
        std::error_code error;
        const std::filesystem::path absolute = std::filesystem::absolute(path, error);
        return NormalizeDirectory(error ? path : absolute);
    };
    const std::filesystem::path file = whole(resolution->Candidate);
    const auto holds = [&](const std::filesystem::path& root) {
        return !root.empty() && !RelativePathUnderRoot(file, whole(root)).empty();
    };
    if (holds(requestingDir) || std::any_of(roots.begin(), roots.end(), holds))
        return resolution;
    // A root spelled through a link or in another letter case holds its files too, so the real paths are compared
    // once before a refusal. A path that cannot be made real leaves the lexical answer.
    const auto real = [](const std::filesystem::path& path) {
        std::error_code error;
        std::filesystem::path canonical = std::filesystem::weakly_canonical(path, error);
        return error ? std::filesystem::path{} : canonical;
    };
    const std::filesystem::path realFile = real(resolution->Candidate);
    const auto realHolds = [&](const std::filesystem::path& root) {
        return !realFile.empty() && !root.empty() && !RelativePathUnderRoot(realFile, real(root)).empty();
    };
    if (realHolds(requestingDir) || std::any_of(roots.begin(), roots.end(), realHolds))
        return resolution;

    if (outRefusal)
    {
        std::vector<std::string> rootTexts;
        for (const std::filesystem::path& root : roots)
            rootTexts.push_back("'" + PathToUtf8(root) + "'");
        *outRefusal = "#include \"" + operand + "\", which reaches '" + PathToUtf8(resolution->Candidate) +
                      "' outside every include root, so it is not read. Write a path from the folder of the file "
                      "or from one of the roots that stays inside it: " +
                      Join(rootTexts, ", ") + ".";
    }
    return nullptr;
}

void ShaderSourceCache::InvalidateAll()
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    ++m_Generation;
    m_Entries.clear();
    m_Resolutions.clear();
    m_TextureSlots.clear();
}

uint64_t ShaderSourceCache::Generation()
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Generation;
}

}} // namespace GameEngine::Rendering
