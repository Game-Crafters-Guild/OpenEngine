#pragma once

#include "AssetCore/GUID.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace GameEngine::FileSystem
{
class FileReadQueue;
}

namespace GameEngine
{
class AssetRegistry;
}

namespace GameEngine::Engine::UI
{

enum class FontStyle : uint8_t
{
    Normal = 0,
    Italic = 1,
    Oblique = 2
};

enum class FontVariant : uint8_t
{
    Normal = 0,
    SmallCaps = 1
};

// Resolved font bytes returned to callers (TTF/OTF/etc.).
struct FontBytes
{
    std::vector<std::uint8_t> bytes;
    int faceIndex = 0;     // reserved for collections (.ttc); currently unused by FontAtlas
    std::string debugName; // optional diagnostics (path, OS family, etc.)
    // GUID of the originating asset when the font was located via AssetRegistry.
    // Null for OS-system-font fallbacks. Hot-reload listeners (UIManager) use
    // this to evict the matching FontAtlas on AssetModified/AssetReloaded.
    GUID assetGuid = GUID::Null();

    bool IsValid() const { return !bytes.empty(); }
};

using FontResolveCallback = std::function<void(FontBytes)>;

// Runtime index that maps a CSS `font-family` name to a font asset path.
// This is designed for fast lookups (O(1) average) after a one-time build.
class FontFamilyIndex
{
  public:
    explicit FontFamilyIndex(AssetRegistry& registry);

    // Normalize a CSS font-family name into a stable lookup key (case-insensitive, trimmed).
    static std::string NormalizeKey(const std::string& family);

    // Rebuild the index from the AssetRegistry (fonts must be registered).
    // Safe to call multiple times; not thread-safe with concurrent queries.
    void Rebuild();

    // The index is a snapshot: a font registered after the last Rebuild
    // (async asset scan still running at first resolve, project load) would
    // otherwise be unresolvable forever. Rebuilds when the registry's font
    // population differs from the snapshot's source count and returns whether
    // a rebuild ran. Intended for the resolve-miss path — a stale index that
    // still hits is fine.
    bool RebuildIfSourceChanged();

    // Resolve an input family name to an absolute on-disk font file path.
    // Returns false if no candidate exists in the registry.
    bool TryResolveFontAssetPath(const std::string& family,
                                 int weight,
                                 FontStyle style,
                                 std::filesystem::path& outAbsPath,
                                 std::string* outDebugName = nullptr,
                                 GUID* outAssetGuid = nullptr) const;

    // Every face TryResolveFontAssetPath can pick for `family`, as asset ids in index order.
    // Empty for a family with no registered face, and before the first Rebuild.
    std::vector<GUID> FindFamilyFaces(const std::string& family) const;

  private:
    struct Candidate
    {
        GUID Guid = GUID::Null();
        std::filesystem::path Path; // absolute
        int Weight = 400;
        FontStyle Style = FontStyle::Normal;
        std::string DebugName;
    };

    AssetRegistry& m_Registry;
    bool m_Built = false;
    size_t m_SourceFontCount = 0; // registry font count at last Rebuild
    std::unordered_map<std::string, std::vector<Candidate>> m_CandidatesByKey; // normalized family key -> candidates

    static void DeriveCandidateTraitsFromStem(const std::string& stem, int& outWeight, FontStyle& outStyle);
};

// Returns font bytes for a requested family name: first a registered Font asset, matched by the
// aliases and traits derived from its asset name, then an installed system font.
// With a file read queue it reads the whole font file there, so the read never holds a compute
// worker; without one it reads on the caller's thread.
class FontResolver
{
  public:
    explicit FontResolver(AssetRegistry& registry, GameEngine::FileSystem::FileReadQueue* fileReads = nullptr);
    ~FontResolver();
    FontResolver(const FontResolver&) = delete;
    FontResolver& operator=(const FontResolver&) = delete;

    void RebuildIndex();

    // Resolve `family` to font bytes. The callback runs on a compute worker after a queued read (after the job
    // system's shutdown, on the thread that ends the read), or on the calling thread without a queue or when cached.
    // The destructor gives each waiting callback no bytes; one that a read already took can run after it returns.
    void ResolveAsync(const std::string& family,
                      int weight,
                      FontStyle style,
                      FontVariant variant,
                      FontResolveCallback onReady);

    // Synchronous probe: true if an on-disk font would be found (registry asset or OS install).
    // Does not read font bytes, load faces, or update the async negative cache.
    bool TryIsFamilyResolvable(const std::string& family,
                               int weight = 400,
                               FontStyle style = FontStyle::Normal);

    void SetNegativeCacheTtl(std::chrono::milliseconds ttl) { m_NegativeTtl = ttl; }
    void SetAllowSystemFonts(bool allow) { m_AllowSystemFonts = allow; }

  private:
    struct ReadLink;

    FontFamilyIndex m_Index;
    bool m_AllowSystemFonts = true;

    // Shared state for dedupe and negative caching across multiple UIManagers/windows.
    std::mutex m_Mutex;
    std::unordered_map<std::string, std::vector<FontResolveCallback>> m_InFlight; // key -> callbacks
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> m_NegativeUntil;
    std::chrono::milliseconds m_NegativeTtl{std::chrono::milliseconds(2000)};
    std::once_flag m_BuildOnce;

    // The engine's file read queue; null reads on the caller's thread.
    GameEngine::FileSystem::FileReadQueue* m_FileReads = nullptr;
    // Shared with each queued read. The destructor cuts it, so a read that ends later leaves this resolver alone.
    std::shared_ptr<ReadLink> m_ReadLink;
};

} // namespace GameEngine::Engine::UI

