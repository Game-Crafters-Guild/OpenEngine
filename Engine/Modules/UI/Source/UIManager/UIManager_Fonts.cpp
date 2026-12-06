#include "UI/UIManager.h"
#include "../ShippedFontFace.h"
#include "UIManager_Internal.h"

#include "Logger/Logger.h"
#include "Platform/Environment.h"
#include "Platform/SystemFonts.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Text/FontAtlas.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Mount.h"
#include "UI/UiDispatcher.h"
#include "UI/UIElement.h"

#include "Core/ApplicationPaths.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string_view>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::Text;

void ConfigureUiFontAtlas(FontAtlas& /*atlas*/)
{
    // No configuration needed — Slug works at any size with no precomputation parameters.
}

namespace
{
// The CSS font-weight range.
constexpr int kMinFontWeight = 1;
constexpr int kMaxFontWeight = 1000;

// The key of one face request: normalized family, clamped weight, style and variant.
std::string BuildFontKey(const std::string& normalizedFamily, int weight, FontStyle style, FontVariant variant)
{
    const int clampedWeight = std::clamp(weight, kMinFontWeight, kMaxFontWeight);
    return normalizedFamily + "|" + std::to_string(clampedWeight) + "|" + std::to_string((int)style) + "|" +
           std::to_string((int)variant);
}

// One distinct (font stack, weight, style, variant) combination and whether an installed key changes it.
struct FontStackMatch
{
    const std::vector<std::string>* Stack = nullptr;
    int Weight = 0;
    FontStyle Style = FontStyle::Normal;
    FontVariant Variant = FontVariant::Normal;
    bool UsesInstalledKey = false;
};

// Reads the font file at `path` into `fontBytes`; `debugName` takes the path when the file has bytes.
void ReadFontFile(const std::string& path, std::vector<uint8_t>& fontBytes, std::string& debugName)
{
    fontBytes = Utils::ReadFile(path);
    if (!fontBytes.empty())
        debugName = path;
}

#if !defined(__APPLE__)
Platform::SystemFontStyle ToSystemFontStyle(FontStyle style)
{
    if (style == FontStyle::Italic)
        return Platform::SystemFontStyle::Italic;
    if (style == FontStyle::Oblique)
        return Platform::SystemFontStyle::Oblique;
    return Platform::SystemFontStyle::Normal;
}
#endif
} // namespace

std::chrono::milliseconds ComputeFontRequestBackoff(uint32_t failCount)
{
    const uint32_t capped = std::min<uint32_t>(failCount, 8u);
    uint32_t ms = 250u * (1u << (capped > 0u ? (capped - 1u) : 0u));
    if (ms > 30000u)
        ms = 30000u;
    return std::chrono::milliseconds(ms);
}

// A font-retry restyle re-cascades the WHOLE tree (MarkStyleDirtyAll) so text
// nodes re-request their family. A family that never resolves (not shipped and
// not installed on this OS — e.g. "Menlo" / "DejaVu Sans Mono" on Windows)
// would otherwise reschedule that whole-tree restyle forever on exponential
// backoff, defeating the idle gate with a periodic ~9ms full rebuild. Bound the
// blind retries: after this many consecutive failures, stop scheduling
// restyles. A font that genuinely becomes available later re-resolves via the
// asset-reload path (HandleFontAssetReloaded clears the fail bookkeeping), and
// any organic restyle past the retry-after gate still re-requests it once.
constexpr uint32_t kMaxFontRetryRestyles = 3u;

void UIManager::ScheduleFontRetryRestyle(std::chrono::milliseconds backoff)
{
    // Without a scheduler host, retries ride the next organic restyle.
    if (!m_Scheduler)
        return;
    // The scheduler is owned by this manager, so pending tasks die with it —
    // capturing `this` is safe. MarkStyleDirtyAll re-cascades text nodes,
    // whose font resolution re-requests any family past its backoff.
    m_Scheduler->ScheduleAfter(backoff, [this]()
    {
        if (m_Root)
            MarkStyleDirtyAll();
    });
}

std::string UIManager::NormalizeFontFamilyKey(const std::string& family)
{
    const std::string_view name = UnquotedTextView(family);
    std::string key;
    key.reserve(name.size());
    for (const char character : name)
    {
        const unsigned char byte = static_cast<unsigned char>(character);
        if (std::isspace(byte))
        {
            if (!key.empty() && key.back() != ' ')
                key.push_back(' ');
            continue;
        }
        key.push_back(static_cast<char>(std::tolower(byte)));
    }
    return key;
}

void UIManager::OnFontResolved(const std::string& fontKey, FontResolveResult&& result, uint64_t resolverGeneration)
{
    // A completion from a replaced resolver changes no request state: the current
    // resolver can have a request in flight for the same key.
    if (resolverGeneration != m_FontResolverGeneration)
    {
        return;
    }
    m_FontFamilyInFlight.erase(fontKey);

    const auto now = std::chrono::steady_clock::now();

    if (result.Bytes.empty())
    {
        const uint32_t fails = ++m_FontFamilyFailCount[fontKey];
        const auto backoff = ComputeFontRequestBackoff(fails);
        m_FontFamilyRetryAfter[fontKey] = now + backoff;
        if (fails <= kMaxFontRetryRestyles)
            ScheduleFontRetryRestyle(backoff);
        else if (fails == kMaxFontRetryRestyles + 1u)
            Logger::Log::Warning(
                "[UI Font] family key '{}' unresolved after {} retries; leaving text on fallback. "
                "No further whole-tree restyles will be scheduled for it (check CSS font-family / install the font).",
                fontKey, kMaxFontRetryRestyles);
        return;
    }

    if (m_FontAtlases.find(fontKey) != m_FontAtlases.end())
    {
        m_FontFamilyFailCount.erase(fontKey);
        m_FontFamilyRetryAfter.erase(fontKey);
        return;
    }
    if (m_FontAtlasAliases.find(fontKey) != m_FontAtlasAliases.end())
    {
        m_FontFamilyFailCount.erase(fontKey);
        m_FontFamilyRetryAfter.erase(fontKey);
        return;
    }

    auto atlas = std::make_unique<FontAtlas>();
    ConfigureUiFontAtlas(*atlas);
    if (!atlas->LoadFontBytes(result.Bytes.data(), result.Bytes.size(), kUiFontAtlasPx))
    {
        const uint32_t fails = ++m_FontFamilyFailCount[fontKey];
        const auto backoff = ComputeFontRequestBackoff(fails);
        m_FontFamilyRetryAfter[fontKey] = now + backoff;
        if (fails <= kMaxFontRetryRestyles)
            ScheduleFontRetryRestyle(backoff);
        else if (fails == kMaxFontRetryRestyles + 1u)
            Logger::Log::Warning(
                "[UI Font] family key '{}' loaded but failed to parse after {} retries; leaving text on fallback. "
                "No further whole-tree restyles will be scheduled for it.",
                fontKey, kMaxFontRetryRestyles);
        return;
    }

    m_FontFamilyFailCount.erase(fontKey);
    m_FontFamilyRetryAfter.erase(fontKey);

    FontAtlas* installedAtlas = atlas.get();

    Rendering::Text::FontAtlas* alias = nullptr;
    std::string aliasOwningKey; // Empty if alias is the default m_FontAtlas or no alias.
    bool aliasIsDefaultAtlas = false;
    const uint32_t newAtlasId = atlas->GetAtlasId();
    if (newAtlasId != 0)
    {
        if (m_FontAtlas && m_FontAtlas->GetAtlasId() == newAtlasId)
        {
            alias = m_FontAtlas.get();
            aliasIsDefaultAtlas = true;
        }
        else
        {
            for (auto& entry : m_FontAtlases)
            {
                if (entry.second && entry.second->GetAtlasId() == newAtlasId)
                {
                    alias = entry.second.get();
                    aliasOwningKey = entry.first;
                    break;
                }
            }
        }
    }

    if (alias)
    {
        m_FontAtlasAliases[fontKey] = alias;
        installedAtlas = alias;
    }
    else
    {
        m_FontAtlases[fontKey] = std::move(atlas);
    }

    // A font reload finds the atlases of its GUID through this key list. For an alias, the list
    // also holds the key that owns the shared atlas, so the reload removes that atlas. A result
    // with no GUID (a system font) does not reload; m_DefaultFontAtlasGuid tracks the default atlas.
    if (!result.AssetGuid.IsNull())
    {
        m_AtlasKeyToFontGuid[fontKey] = result.AssetGuid;
        auto& keys = m_FontGuidToAtlasKeys[result.AssetGuid];
        if (std::find(keys.begin(), keys.end(), fontKey) == keys.end())
            keys.push_back(fontKey);
        if (!aliasOwningKey.empty() && aliasOwningKey != fontKey)
        {
            if (std::find(keys.begin(), keys.end(), aliasOwningKey) == keys.end())
                keys.push_back(aliasOwningKey);
        }
        if (aliasIsDefaultAtlas)
            m_DefaultFontAtlasGuid = result.AssetGuid;
    }

    static const bool s_LogFonts = Platform::EnvironmentSwitchEnabled("GE_UI_FONT_DEBUG", false);
    if (s_LogFonts && installedAtlas)
    {
        Logger::Log::Info("[UI Font] Installed key='{}' bytes={} debug='{}'",
                          fontKey,
                          result.Bytes.size(),
                          result.DebugName.empty() ? "<none>" : result.DebugName.c_str());
        if (auto info = installedAtlas->GetFaceDebugInfo())
        {
            Logger::Log::Info("[UI Font] Face family='{}' style='{}' ps='{}' glyphs={} em={} asc={} desc={} height={}",
                              info->family.empty() ? "<none>" : info->family.c_str(),
                              info->style.empty() ? "<none>" : info->style.c_str(),
                              info->postscript.empty() ? "<none>" : info->postscript.c_str(),
                              info->numGlyphs,
                              info->unitsPerEm,
                              info->ascender,
                              info->descender,
                              info->height);
        }
    }

    m_FontKeysInstalled.push_back(fontKey);
}

bool UIManager::FontStackReachesInstalledKey(const VisualStyle& visual) const
{
    // Text resolves to the first loaded key of its stack. An installed key changes that
    // result only when it comes before every other loaded key of the stack.
    for (const std::string& family : *visual.FontFamily)
    {
        const std::string key =
            BuildFontKey(NormalizeFontFamilyKey(family), visual.FontWeight, visual.FontStyle, visual.FontVariant);
        if (std::find(m_FontKeysInstalled.begin(), m_FontKeysInstalled.end(), key) != m_FontKeysInstalled.end())
            return true;
        if (m_FontAtlases.find(key) != m_FontAtlases.end() || m_FontAtlasAliases.find(key) != m_FontAtlasAliases.end())
            return false;
    }
    return false;
}

void UIManager::MarkTextUsingInstalledFonts()
{
    if (m_FontKeysInstalled.empty())
        return;

    std::vector<FontStackMatch> matches;
    bool markedAny = false;
    std::vector<UIElement*> pending;
    if (m_Root)
        pending.push_back(m_Root.get());
    while (!pending.empty())
    {
        UIElement* element = pending.back();
        pending.pop_back();
        for (const auto& child : element->GetChildren())
            pending.push_back(child.get());
        // A Mount target is a portal: it is not in the child list.
        if (element->Kind() == UIElementKind::Mount)
        {
            if (UIElement* target = static_cast<Mount*>(element)->GetTarget())
                pending.push_back(target);
        }

        const VisualStyle& visual = element->GetResolvedStyle().Visual;
        if (!visual.FontFamily || visual.FontFamily->empty())
            continue;
        auto match = std::find_if(matches.begin(), matches.end(), [&visual](const FontStackMatch& candidate)
        {
            return candidate.Stack == visual.FontFamily.get() && candidate.Weight == visual.FontWeight &&
                   candidate.Style == visual.FontStyle && candidate.Variant == visual.FontVariant;
        });
        if (match == matches.end())
        {
            matches.push_back({visual.FontFamily.get(), visual.FontWeight, visual.FontStyle, visual.FontVariant,
                               FontStackReachesInstalledKey(visual)});
            match = matches.end() - 1;
        }
        if (match->UsesInstalledKey)
        {
            element->MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
            markedAny = true;
        }
    }
    m_FontKeysInstalled.clear();
    if (markedAny)
        MarkPrimitivesNeedRegen(PrimitiveRegenCause::FontResolved);
}

bool UIManager::SetDefaultFontBytes(const std::vector<std::uint8_t>& bytes, GUID assetGuid)
{
    if (bytes.empty())
        return false;

    auto fa = std::make_shared<FontAtlas>();
    ConfigureUiFontAtlas(*fa);
    if (!fa->LoadFontBytes(bytes.data(), bytes.size(), kUiFontAtlasPx))
        return false;

    m_FontAtlas = std::move(fa);
    m_DefaultFontAtlasGuid = assetGuid;
    m_FontResolvedDirty = true;
    return true;
}

FontAtlas* UIManager::GetOrRequestFontFamilyInternal(const std::string& family,
                                                     int weight,
                                                     FontStyle style,
                                                     FontVariant variant)
{
    const std::string familyKey = NormalizeFontFamilyKey(family);
    if (familyKey.empty())
        return nullptr;

    const std::string key = BuildFontKey(familyKey, weight, style, variant);

    auto alias = m_FontAtlasAliases.find(key);
    if (alias != m_FontAtlasAliases.end())
        return alias->second;

    auto loaded = m_FontAtlases.find(key);
    if (loaded != m_FontAtlases.end())
        return loaded->second.get();

    const auto now = std::chrono::steady_clock::now();
    auto retryAfter = m_FontFamilyRetryAfter.find(key);
    if (retryAfter != m_FontFamilyRetryAfter.end() && now < retryAfter->second)
        return nullptr;
    if (m_FontFamilyInFlight.find(key) != m_FontFamilyInFlight.end())
        return nullptr;
    // With no resolver, the face loads at once from the staged fonts and, except on Apple
    // platforms, from the system fonts. Tests, tools and windows with no resolver use this path.
    if (!m_FontResolver)
    {
        std::vector<uint8_t> fontBytes;
        std::string debugName;
        static const bool s_LogFonts = Platform::EnvironmentSwitchEnabled("GE_UI_FONT_DEBUG", false);

        // A shipped Roboto face, picked by the same CSS weight matching the editor's font
        // resolver uses.
        const bool wantItalic = (style == FontStyle::Italic || style == FontStyle::Oblique);
        const char* shippedFace = GameEngine::UI::PickShippedFontFile(familyKey, weight, wantItalic);
        if (shippedFace)
        {
            const std::string stagedFace = (ApplicationPaths::GetInstallAssetsRoot() / "Fonts" / shippedFace).string();
            ReadFontFile(stagedFace, fontBytes, debugName);
        }
        if (fontBytes.empty())
        {
            const std::string stagedFamily =
                (ApplicationPaths::GetInstallAssetsRoot() / "Fonts" / (family + ".ttf")).string();
            ReadFontFile(stagedFamily, fontBytes, debugName);
        }
#if !defined(__APPLE__)
        if (fontBytes.empty())
        {
            Platform::SystemFontFile systemFont;
            if (Platform::TryResolveSystemFontFile(family, weight, ToSystemFontStyle(style), systemFont))
                ReadFontFile(systemFont.path.string(), fontBytes, debugName);
        }
#endif

        if (fontBytes.empty())
        {
            const uint32_t fails = ++m_FontFamilyFailCount[key];
            m_FontFamilyRetryAfter[key] = now + ComputeFontRequestBackoff(fails);
            return nullptr;
        }

        auto atlas = std::make_unique<FontAtlas>();
        ConfigureUiFontAtlas(*atlas);
        if (!atlas->LoadFontBytes(fontBytes.data(), fontBytes.size(), kUiFontAtlasPx))
        {
            const uint32_t fails = ++m_FontFamilyFailCount[key];
            m_FontFamilyRetryAfter[key] = now + ComputeFontRequestBackoff(fails);
            return nullptr;
        }

        m_FontFamilyFailCount.erase(key);
        m_FontFamilyRetryAfter.erase(key);

        if (s_LogFonts)
        {
            Logger::Log::Info("[UI Font] Installed key='{}' bytes={} debug='{}'",
                              key,
                              fontBytes.size(),
                              debugName.empty() ? "<none>" : debugName.c_str());
            if (auto info = atlas->GetFaceDebugInfo())
            {
                Logger::Log::Info("[UI Font] Face family='{}' style='{}' ps='{}' glyphs={} em={} asc={} desc={} height={}",
                                  info->family.empty() ? "<none>" : info->family.c_str(),
                                  info->style.empty() ? "<none>" : info->style.c_str(),
                                  info->postscript.empty() ? "<none>" : info->postscript.c_str(),
                                  info->numGlyphs,
                                  info->unitsPerEm,
                                  info->ascender,
                                  info->descender,
                                  info->height);
            }
        }

        auto* installedAtlas = atlas.get();
        m_FontAtlases[key] = std::move(atlas);
        return installedAtlas;
    }

    // Host resolver path (async-capable).
    m_FontFamilyInFlight.insert(key);

    // Shared, so a resolver that completes on another thread after this manager is gone posts
    // into a closed dispatcher, which refuses it. Posted work runs only from this manager's drains.
    std::shared_ptr<UI::UiDispatcher> dispatcher = m_Dispatcher;
    FontResolverFn resolver = m_FontResolver;
    const uint64_t generation = m_FontResolverGeneration;
    const std::string familyCopy = family;
    const int weightCopy = std::clamp(weight, kMinFontWeight, kMaxFontWeight);
    const FontStyle styleCopy = style;
    const FontVariant variantCopy = variant;

    auto complete = [this, key, generation, dispatcher](FontResolveResult result) mutable
    {
        dispatcher->Post([this, key, generation, result = std::move(result)]() mutable
                         {
                             if (!m_AppliesAsyncResults)
                                 return;
                             OnFontResolved(key, std::move(result), generation); });
    };

    try
    {
        resolver(familyCopy, weightCopy, styleCopy, variantCopy, std::move(complete));
    }
    catch (...)
    {
        complete(FontResolveResult{});
    }

    return nullptr;
}
