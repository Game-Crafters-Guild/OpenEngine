#include "Engine/UI/FontResolver.h"

#include "Assets/AssetRegistry.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/SharedFileRead.h"
#include "JobSystem/TaskTypes.h"
#include "Logger/Logger.h"
#include "Platform/SystemFonts.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/FontWeightMatch.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <optional>
#include <string_view>

namespace GameEngine::Engine::UI
{
namespace
{
static bool IsSpace(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static int ClampCssWeight(int w)
{
    if (w < 1)
        w = 1;
    if (w > 1000)
        w = 1000;
    return w;
}

static std::string InsertSpacesBeforeCaps(const std::string& s)
{
    if (s.empty())
        return s;
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back(s[0]);
    for (size_t i = 1; i < s.size(); ++i)
    {
        const unsigned char c = (unsigned char)s[i];
        const unsigned char prev = (unsigned char)s[i - 1];
        const bool isUpper = std::isupper(c) != 0;
        const bool prevLower = std::islower(prev) != 0;
        const bool prevDigit = std::isdigit(prev) != 0;
        if (isUpper && (prevLower || prevDigit))
            out.push_back(' ');
        out.push_back((char)c);
    }
    return out;
}

// The family is the stem up to its first '-' or '_' (Roboto-Regular gives Roboto).
static std::string DeriveFamilyFromStem(std::string stem)
{
    if (stem.empty())
        return {};

    // Normalize common separators to '-'.
    for (auto& ch : stem)
    {
        if (ch == '_')
            ch = '-';
    }

    // Common convention: Family-Style (e.g. Roboto-Regular.ttf)
    const size_t dash = stem.find('-');
    if (dash != std::string::npos && dash > 0)
        stem = stem.substr(0, dash);

    return TrimWhitespace(std::move(stem));
}

static std::filesystem::path ToAbsolutePath(const std::filesystem::path& p, const std::filesystem::path& assetRoot)
{
    if (p.empty())
        return {};
    if (p.is_absolute())
        return p;
    if (assetRoot.empty())
        return p;
    return (assetRoot / p).lexically_normal();
}

} // namespace

FontFamilyIndex::FontFamilyIndex(AssetRegistry& registry)
    : m_Registry(registry)
{
}

std::string FontFamilyIndex::NormalizeKey(const std::string& family)
{
    size_t b = 0;
    size_t e = family.size();
    while (b < e && IsSpace((unsigned char)family[b]))
        ++b;
    while (e > b && IsSpace((unsigned char)family[e - 1]))
        --e;
    if (e <= b)
        return {};

    // Strip surrounding quotes (best-effort).
    if ((e - b) >= 2)
    {
        const char c0 = family[b];
        const char c1 = family[e - 1];
        if ((c0 == '"' && c1 == '"') || (c0 == '\'' && c1 == '\''))
        {
            ++b;
            --e;
            while (b < e && IsSpace((unsigned char)family[b]))
                ++b;
            while (e > b && IsSpace((unsigned char)family[e - 1]))
                --e;
            if (e <= b)
                return {};
        }
    }

    std::string out;
    out.reserve(e - b);
    bool prevSpace = false;
    for (size_t i = b; i < e; ++i)
    {
        const unsigned char c = (unsigned char)family[i];
        if (IsSpace(c))
        {
            if (!out.empty() && !prevSpace)
            {
                out.push_back(' ');
                prevSpace = true;
            }
            continue;
        }
        out.push_back((char)std::tolower(c));
        prevSpace = false;
    }
    if (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

void FontFamilyIndex::DeriveCandidateTraitsFromStem(const std::string& stem, int& outWeight, FontStyle& outStyle)
{
    const std::string stemLower = ToLowerAscii(stem);
    outWeight = 400;
    outStyle = FontStyle::Normal;

    auto has = [&](const char* needle) -> bool
    { return stemLower.find(needle) != std::string::npos; };

    if (has("italic"))
        outStyle = FontStyle::Italic;
    else if (has("oblique"))
        outStyle = FontStyle::Oblique;

    if (has("thin"))
        outWeight = 100;
    else if (has("extralight") || has("ultralight"))
        outWeight = 200;
    else if (has("light"))
        outWeight = 300;
    else if (has("regular") || has("roman") || has("book") || has("normal"))
        outWeight = 400;
    else if (has("medium"))
        outWeight = 500;
    else if (has("semibold") || has("demibold"))
        outWeight = 600;
    else if (has("bold"))
        outWeight = 700;
    else if (has("extrabold") || has("ultrabold"))
        outWeight = 800;
    else if (has("black") || has("heavy"))
        outWeight = 900;
}

void FontFamilyIndex::Rebuild()
{
    m_CandidatesByKey.clear();

    const std::filesystem::path assetRoot = m_Registry.GetAssetRoot();
    const Vector<GUID> fonts = m_Registry.GetAssetsByType(AssetType::Font);
    m_SourceFontCount = fonts.size();
    m_CandidatesByKey.reserve(fonts.size());

    for (const GUID& guid : fonts)
    {
        AssetMetadata metadata{};
        if (!m_Registry.TryGetAssetMetadata(guid, metadata))
            continue;

        const std::filesystem::path absolutePath = ToAbsolutePath(metadata.Path, assetRoot);
        if (absolutePath.empty())
            continue;

        // A registration whose file is gone poisons its family: the matcher picks it and every read fails.
        // The probe asks the mounted content first, then the disk; fonts are few and Rebuild is rare.
        if (!GameEngine::FileSystem::ContentOrDiskHasFile(absolutePath))
            continue;

        // Family names and traits come from the asset's name: the stem of the file as it is on disk.
        const std::string& stem = metadata.Name;
        std::vector<std::string> families;
        int candidateWeight = 400;
        FontStyle candidateStyle = FontStyle::Normal;
        {
            std::string family = DeriveFamilyFromStem(stem);
            if (!family.empty())
            {
                families.push_back(family);
                const std::string spaced = InsertSpacesBeforeCaps(family);
                if (spaced != family)
                    families.push_back(spaced);
            }
        }

        // Always include the raw stem as a last-resort alias (e.g. "Roboto-Regular").
        if (!stem.empty())
            families.push_back(stem);

        // Deduplicate family strings (case-insensitive via normalized key).
        FlatSet<std::string> seenKeys;
        seenKeys.Reserve(families.size());

        DeriveCandidateTraitsFromStem(stem, candidateWeight, candidateStyle);

        for (const std::string& family : families)
        {
            const std::string key = NormalizeKey(family);
            if (key.empty())
                continue;
            if (!seenKeys.Insert(key))
                continue;

            Candidate candidate{};
            candidate.Guid = guid;
            candidate.Path = absolutePath;
            candidate.Weight = candidateWeight;
            candidate.Style = candidateStyle;
            candidate.DebugName = PathToNativeUtf8(absolutePath);

            m_CandidatesByKey[key].push_back(std::move(candidate));
        }
    }

    m_Built = true;
}

bool FontFamilyIndex::RebuildIfSourceChanged()
{
    if (m_Built && m_Registry.GetAssetsByType(AssetType::Font).size() == m_SourceFontCount)
        return false;
    Rebuild();
    return true;
}

bool FontFamilyIndex::TryResolveFontAssetPath(const std::string& family,
                                              int weight,
                                              FontStyle style,
                                              std::filesystem::path& outAbsPath,
                                              std::string* outDebugName,
                                              GUID* outAssetGuid) const
{
    const std::string key = NormalizeKey(family);
    if (key.empty())
        return false;
    if (!m_Built)
        return false;

    auto it = m_CandidatesByKey.find(key);
    if (it == m_CandidatesByKey.end() || it->second.empty())
        return false;

    const int reqW = ClampCssWeight(weight);
    const Candidate* best = nullptr;
    int bestScore = 1 << 30;

    for (const Candidate& c : it->second)
    {
        int score = 0;
        if (c.Style != style)
        {
            // Prefer normal as the general fallback, otherwise penalize heavily.
            score += (c.Style == FontStyle::Normal) ? 2000 : 5000;
        }

        // CSS Fonts Level 4, §5.2: every weight cost stays below the style penalties above.
        score += ::GameEngine::UI::FontWeightMatchCost(reqW, c.Weight);

        if (score < bestScore)
        {
            bestScore = score;
            best = &c;
        }
    }

    if (!best)
        return false;

    outAbsPath = best->Path;
    if (outDebugName)
        *outDebugName = best->DebugName;
    if (outAssetGuid)
        *outAssetGuid = best->Guid;
    return !outAbsPath.empty();
}

std::vector<GUID> FontFamilyIndex::FindFamilyFaces(const std::string& family) const
{
    std::vector<GUID> faces;
    const auto it = m_CandidatesByKey.find(NormalizeKey(family));
    if (it == m_CandidatesByKey.end())
        return faces;
    faces.reserve(it->second.size());
    for (const Candidate& candidate : it->second)
        faces.push_back(candidate.Guid);
    return faces;
}

// Shared by the resolver and each read it queued. A read's continuation uses the resolver only while
// ResolverAlive is true; the destructor sets it false under Mutex.
struct FontResolver::ReadLink
{
    std::mutex Mutex;
    bool ResolverAlive = true; // under Mutex
    std::shared_ptr<std::atomic<bool>> Cancel = std::make_shared<std::atomic<bool>>(false);
};

namespace
{

// One whole-file font read: the queue writes Result, and Font holds every field but the bytes.
struct QueuedFontRead
{
    std::filesystem::path Path;
    GameEngine::FileSystem::FileRead Read;
    GameEngine::FileSystem::FileReadResult Result;
    FontBytes Font;
};

// Copies the read bytes into the font, because FontBytes and the UI keep a std::vector.
FontBytes TakeFontBytes(QueuedFontRead& read)
{
    FontBytes font = std::move(read.Font);
    switch (read.Result.Status)
    {
    case GameEngine::FileSystem::FileReadStatus::Complete:
        font.bytes.assign(read.Result.Bytes.begin(), read.Result.Bytes.end());
        break;
    case GameEngine::FileSystem::FileReadStatus::Unchanged:
        assert(false && "a font read sets no SkipIfFactsEqual, so it never ends Unchanged");
        break;
    case GameEngine::FileSystem::FileReadStatus::Absent:
        Logger::Log::Warning("UI FontResolver: no font file is at '{}'", PathToUtf8(read.Path));
        break;
    case GameEngine::FileSystem::FileReadStatus::Failed:
        Logger::Log::Warning("UI FontResolver: failed to read '{}': {}", PathToUtf8(read.Path), read.Result.Error);
        break;
    case GameEngine::FileSystem::FileReadStatus::Cancelled:
        Logger::Log::Info("UI FontResolver: '{}' was not read: the file read queue or the job system stopped first",
                          PathToUtf8(read.Path));
        break;
    }
    return font;
}

} // namespace

FontResolver::FontResolver(AssetRegistry& registry, GameEngine::FileSystem::FileReadQueue* fileReads)
    : m_Index(registry), m_FileReads(fileReads), m_ReadLink(std::make_shared<ReadLink>())
{
}

FontResolver::~FontResolver()
{
    // Cut the link first, so a read that ends later leaves the resolver alone. Then give each
    // waiting callback no bytes, on this thread.
    m_ReadLink->Cancel->store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_ReadLink->Mutex);
        m_ReadLink->ResolverAlive = false;
    }
    decltype(m_InFlight) waiting;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        waiting.swap(m_InFlight);
    }
    for (auto& entry : waiting)
        for (FontResolveCallback& callback : entry.second)
            if (callback)
                callback(FontBytes{});
}

void FontResolver::RebuildIndex()
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    m_Index.Rebuild();
    m_NegativeUntil.clear();
    // NOTE: std::once_flag cannot be reset; callers that need rebuild semantics should call
    // RebuildIndex() explicitly before any ResolveAsync() calls (or accept eventual consistency).
}

namespace
{
// Shared by ResolveAsync and TryIsFamilyResolvable: locate a font file without reading bytes.
static bool TryLocateFamilyFontFile(FontFamilyIndex& index,
                                    bool allowSystemFonts,
                                    const std::string& family,
                                    int weight,
                                    FontStyle style,
                                    std::filesystem::path& outAbsPath,
                                    uint32_t& outFaceIndex,
                                    std::string* outDebugName,
                                    GUID* outAssetGuid = nullptr)
{
    bool fromAssets = index.TryResolveFontAssetPath(family, weight, style, outAbsPath, outDebugName, outAssetGuid);
    outFaceIndex = 0;
    if (outAssetGuid && !fromAssets)
        *outAssetGuid = GUID::Null();
    if (fromAssets)
        return true;
    if (!allowSystemFonts)
        return false;

    const std::string famKey = FontFamilyIndex::NormalizeKey(family);

    Platform::SystemFontFile sf{};
    Platform::SystemFontStyle sysStyle = Platform::SystemFontStyle::Normal;
    if (style == FontStyle::Italic)
        sysStyle = Platform::SystemFontStyle::Italic;
    else if (style == FontStyle::Oblique)
        sysStyle = Platform::SystemFontStyle::Oblique;

    auto buildCandidates = [](const std::string& s, const std::string& normalized) -> std::vector<std::string>
    {
        std::vector<std::string> out;
        out.reserve(4);
        if (!s.empty())
            out.push_back(s);

        std::string spaced = s;
        for (char& c : spaced)
        {
            if (c == '-' || c == '_')
                c = ' ';
        }
        if (spaced != s)
            out.push_back(std::move(spaced));

#ifdef _WIN32
        if (normalized == "comic sans" || normalized == "comic-sans" || normalized == "comicsans")
            out.push_back("Comic Sans MS");
#else
        (void)normalized;
#endif
        return out;
    };

    // CSS generic families (sans-serif, serif, monospace, system-ui) are
    // mapped to a concrete OS font by Platform::TryResolveSystemFontFile.
    const auto candidates = buildCandidates(family, famKey);
    for (const auto& c : candidates)
    {
        if (Platform::TryResolveSystemFontFile(c, ClampCssWeight(weight), sysStyle, sf))
        {
            outAbsPath = sf.path;
            outFaceIndex = sf.faceIndex;
            if (outDebugName)
                *outDebugName = PathToNativeUtf8(sf.path);
            return true;
        }
    }
    return false;
}
} // namespace

bool FontResolver::TryIsFamilyResolvable(const std::string& family, int weight, FontStyle style)
{
    std::call_once(m_BuildOnce, [this]() { m_Index.Rebuild(); });
    if (FontFamilyIndex::NormalizeKey(family).empty())
        return false;
    std::filesystem::path absPath;
    uint32_t faceIndex = 0;
    std::string dbg;
    return TryLocateFamilyFontFile(m_Index, m_AllowSystemFonts, family, weight, style, absPath, faceIndex, &dbg);
}

void FontResolver::ResolveAsync(const std::string& family,
                                int weight,
                                FontStyle style,
                                FontVariant /*variant*/,
                                FontResolveCallback onReady)
{
    if (!onReady)
        return;

    // Ensure the index is available at first use.
    std::call_once(m_BuildOnce, [this]() { m_Index.Rebuild(); });

    const std::string famKey = FontFamilyIndex::NormalizeKey(family);
    const std::string requestKey = famKey + "|" + std::to_string(ClampCssWeight(weight)) + "|" + std::to_string((int)style);
    if (requestKey.empty())
    {
        onReady(FontBytes{});
        return;
    }

    // Fast negative cache on the requested (family, weight, style). This avoids repeated expensive
    // system font queries when a family genuinely doesn't exist.
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        const auto now = std::chrono::steady_clock::now();
        auto itNeg = m_NegativeUntil.find(requestKey);
        if (itNeg != m_NegativeUntil.end() && now < itNeg->second)
        {
            onReady(FontBytes{});
            return;
        }
    }

    // Resolve font file path (assets first, then OS system fonts).
    std::filesystem::path absPath;
    std::string debugName;
    uint32_t faceIndex = 0;
    GUID resolvedGuid = GUID::Null();
    bool fromAssets = TryLocateFamilyFontFile(m_Index, m_AllowSystemFonts, family, weight, style, absPath, faceIndex, &debugName, &resolvedGuid);

    // On a full miss, the index snapshot may simply predate the font: the
    // first resolve often races the async asset scan (an empty snapshot made
    // every shipped face unresolvable forever), and project fonts register
    // long after startup. Refresh against the registry and retry once.
    if (!fromAssets && m_Index.RebuildIfSourceChanged())
        fromAssets = TryLocateFamilyFontFile(m_Index, m_AllowSystemFonts, family, weight, style, absPath, faceIndex, &debugName, &resolvedGuid);

    if (!fromAssets)
    {
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            m_NegativeUntil[requestKey] = std::chrono::steady_clock::now() + m_NegativeTtl;
        }
        onReady(FontBytes{});
        return;
    }

    // IMPORTANT:
    // Many UIs request "bold" even when only a single face exists (e.g. Roboto-Regular.ttf).
    // If we key in-flight and negative caches by (family, weight, style), we can end up loading
    // the same font bytes under multiple cache keys, which can lead to unstable glyph output in
    // downstream caches. Instead, key by the resolved font file + face index.
    const std::string resolvedKey = PathToNativeUtf8(absPath) + "|" + std::to_string(faceIndex);

    // Dedupe + negative cache by resolved file.
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        const auto now = std::chrono::steady_clock::now();
        auto itNeg = m_NegativeUntil.find(resolvedKey);
        if (itNeg != m_NegativeUntil.end() && now < itNeg->second)
        {
            // Also dampen the original request key so we don't repeatedly resolve.
            m_NegativeUntil[requestKey] = std::chrono::steady_clock::now() + m_NegativeTtl;
            onReady(FontBytes{});
            return;
        }

        auto it = m_InFlight.find(resolvedKey);
        if (it != m_InFlight.end())
        {
            it->second.push_back(std::move(onReady));
            return;
        }
        m_InFlight[resolvedKey].push_back(std::move(onReady));
    }

    // `readLink` holds the read link's lock while this resolver is used; it is released before the callbacks.
    auto finish = [this, resolvedKey, requestKey](FontBytes res, std::unique_lock<std::mutex> readLink = {}) mutable
    {
        std::vector<FontResolveCallback> callbacks;
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            auto it = m_InFlight.find(resolvedKey);
            if (it != m_InFlight.end())
            {
                callbacks = std::move(it->second);
                m_InFlight.erase(it);
            }
            if (res.bytes.empty())
            {
                m_NegativeUntil[resolvedKey] = std::chrono::steady_clock::now() + m_NegativeTtl;
                m_NegativeUntil[requestKey] = std::chrono::steady_clock::now() + m_NegativeTtl;
            }
            else
            {
                m_NegativeUntil.erase(resolvedKey);
                m_NegativeUntil.erase(requestKey);
            }
        }
        // A callback may resolve again, and a read after the job system's shutdown runs on this thread.
        if (readLink.owns_lock())
            readLink.unlock();

        for (size_t i = 0; i < callbacks.size(); ++i)
        {
            if (!callbacks[i])
                continue;
            if (i + 1 == callbacks.size())
            {
                callbacks[i](std::move(res));
            }
            else
            {
                callbacks[i](res);
            }
        }
    };

    // Read the whole file on the engine's file read queue when there is one. At Normal the queue
    // takes it before every Background page read; the continuation runs on a compute worker.
    if (m_FileReads)
    {
        auto read = std::make_shared<QueuedFontRead>();
        read->Path = absPath;
        read->Read = GameEngine::FileSystem::FileRead{&read->Path, 0, GameEngine::FileSystem::FileRead::kToEnd};
        read->Font.debugName = debugName.empty() ? PathToUtf8(absPath) : debugName;
        read->Font.faceIndex = (int)faceIndex;
        read->Font.assetGuid = resolvedGuid;
        m_FileReads->Submit({&read->Read, 1}, {&read->Result, 1}, ::JobSystem::JobPriority::Normal, m_ReadLink->Cancel,
                            [link = m_ReadLink, read, finish]() mutable
                            {
                                std::unique_lock<std::mutex> lock(link->Mutex);
                                if (link->ResolverAlive)
                                    finish(TakeFontBytes(*read), std::move(lock));
                            });
        return;
    }

    // Synchronous fallback: read on the caller thread.
    FontBytes res{};
    res.debugName = debugName.empty() ? PathToUtf8(absPath) : debugName;
    res.faceIndex = (int)faceIndex;
    res.assetGuid = resolvedGuid;
    ByteBuffer bytes;
    if (ReadFileBytesShared(absPath, bytes))
        res.bytes.assign(bytes.begin(), bytes.end());
    finish(std::move(res));
}

} // namespace GameEngine::Engine::UI

