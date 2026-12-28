#include "Assets/AssetSearchProvider.h"

#include "AssetListingJob.h"
#include "AssetSearchCounts.h"
#include "AssetSearchRows.h"

#include "Assets/AssetRegistry.h"
#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <vector>

namespace GameEngine
{

namespace
{
// The absolute interface folders of every registered source (AssetSourceDesc::InterfaceFolders).
std::vector<std::filesystem::path> InterfaceFolderRoots(const AssetRegistry& registry)
{
    std::vector<std::filesystem::path> roots;
    for (const AssetSourceDesc& source : registry.GetRegisteredSources())
    {
        for (const std::filesystem::path& folder : source.InterfaceFolders)
            roots.push_back(source.Root / folder);
    }
    return roots;
}

bool IsUnderAnyFolder(const std::vector<std::filesystem::path>& folders, const std::filesystem::path& assetPath)
{
    std::string relative;
    return std::ranges::any_of(folders, [&assetPath, &relative](const std::filesystem::path& folder) {
        return AssetRegistry::TryComputeCanonicalRelativePath(folder, assetPath, relative);
    });
}
} // namespace

AssetSearchProvider::AssetSearchProvider(AssetRegistry* registry)
    : m_Registry(registry)
    , m_Counts(std::make_shared<AssetSearchCounts>())
{
}

void AssetSearchProvider::SetTypeFilter(const std::vector<AssetType>& types)
{
    m_TypeFilter.clear();
    m_TypeFilter.insert(types.begin(), types.end());
}

void AssetSearchProvider::SetMetadataFilter(std::function<bool(const AssetIndexRecord&)> filter)
{
    m_MetadataFilter = std::move(filter);
}

void AssetSearchProvider::SetShowFullPath(bool show)
{
    m_ShowFullPath = show;
}

void AssetSearchProvider::SetThumbnailProvider(IThumbnailProvider* provider)
{
    m_Thumbnails = provider;
}

void AssetSearchProvider::SetNoCandidatesText(std::string text)
{
    m_NoCandidatesText = std::move(text);
}

void AssetSearchProvider::SetPlaceholderText(std::string text)
{
    m_PlaceholderText = std::move(text);
}

void AssetSearchProvider::SetListPreference(ListPreference preference, ListNames names,
                                            JobSystem::WorkStealingThreadPool& jobs)
{
    m_ListPreference = std::move(preference);
    m_ListNames = std::move(names);
    m_Jobs = &jobs;
}

void AssetSearchProvider::BeginSearch(const std::string& query, ResultSink sink)
{
    m_Cancelled.store(false, std::memory_order_relaxed);
    const uint64_t generation = m_Counts->Restart();

    if (!m_Registry)
    {
        sink({}, /*isComplete=*/true);
        return;
    }

    // One snapshot of every asset under the registry's lock, filtered by type here.
    // With no type filter, untyped files drop out: the registry could not classify them.
    const bool skipUntyped = m_TypeFilter.empty();
    const Vector<AssetIndexRecord> candidates = m_Registry->GetAssetIndexSnapshot();
    const std::vector<std::filesystem::path> interfaceFolders = InterfaceFolderRoots(*m_Registry);
    const AssetSearchRows::Context context{
        query, m_Registry->GetAssetRoot(), m_ShowFullPath, m_ShowsAll, m_ListNames, m_Thumbnails};

    // The rows from files make the last batch, at every opening: a header cache never moves a row.
    AssetSearchRows knownRows(context);
    AssetSearchRows::Context fileContext = context;
    fileContext.Thumbnails = nullptr;
    AssetSearchRows fileRows(std::move(fileContext));
    AssetSearchCounts::Counts counts;
    std::vector<AssetIndexRecord> pending;
    for (const auto& meta : candidates)
    {
        if (m_Cancelled.load(std::memory_order_relaxed))
            break;

        if (skipUntyped ? meta.Type == AssetType::Unknown : !m_TypeFilter.contains(meta.Type))
            continue;
        if (m_MetadataFilter && !m_MetadataFilter(meta))
            continue;
        if (IsUnderAnyFolder(interfaceFolders, meta.Path))
            continue;
        const Listing listing = m_ListPreference ? m_ListPreference(meta, ListingRead::CachedOnly) : Listing{};
        if (listing.Pending)
            pending.push_back(meta);
        else
            (listing.FromFile ? fileRows : knownRows).Add(meta, listing, counts);
    }

    m_Counts->Add(generation, counts);
    std::vector<SearchResultItem> items = knownRows.TakeSorted();
    if (fileRows.IsEmpty() && pending.empty())
    {
        knownRows.AppendActionRow(items, counts.HiddenMatches);
        sink(std::move(items), /*isComplete=*/true);
        return;
    }
    sink(std::move(items), /*isComplete=*/false);
    AssetListingJob::Start(std::make_shared<AssetListingJob>(std::move(pending), m_ListPreference, std::move(fileRows),
                                                             m_Counts, generation, std::move(sink)),
                           *m_Jobs);
}

void AssetSearchProvider::CancelSearch()
{
    m_Cancelled.store(true, std::memory_order_relaxed);
    m_Counts->Restart();
}

std::string AssetSearchProvider::GetPlaceholderText() const
{
    if (m_ShowsAll && !m_ListNames.All.empty())
        return "Search " + m_ListNames.All;
    if (!m_PlaceholderText.empty())
        return m_PlaceholderText;
    // The one type's name qualifies the default: "Search Day Cycle Profile assets...". A picker for
    // several types, or for Unknown, which has no name, keeps the default.
    if (m_TypeFilter.size() == 1)
    {
        if (const String typeName = AssetTypeDisplayName(*m_TypeFilter.begin()); !typeName.empty())
            return "Search " + typeName + " assets...";
    }
    return "Search assets...";
}

std::string AssetSearchProvider::FormatResultSummary(std::span<const SearchResultItem> results) const
{
    const AssetSearchCounts::Counts counts = m_Counts->Read();
    if (counts.Listed == 0 && !m_ShowsAll && !m_NoCandidatesText.empty())
        return m_NoCandidatesText;
    // The action row, when there is one, is the last row and no result.
    const bool endsWithAction = !results.empty() && results.back().IsAction;
    std::string summary = ISearchProvider::FormatResultSummary(results.first(results.size() - (endsWithAction ? 1 : 0)));
    if (counts.HiddenMatches > 0 && !m_ShowsAll)
        summary += ". " + std::to_string(counts.HiddenMatches) + " more in " + m_ListNames.All;
    return summary;
}

void AssetSearchProvider::RunAction(const SearchResultItem& /*action*/)
{
    m_ShowsAll = !m_ShowsAll;
}

SearchItemId AssetSearchProvider::ResultIdFor(const GUID& guid)
{
    return guid.IsNull() ? SearchItemId{0} : static_cast<SearchItemId>(std::hash<GUID>{}(guid));
}

std::string AssetSearchProvider::GetIconClassForType(AssetType type)
{
    switch (type)
    {
    case AssetType::Texture:        return "icon-texture";
    case AssetType::Material:       return "icon-material";
    case AssetType::Shader:         return "icon-shader";
    case AssetType::RenderPipeline: return "icon-shader";
    case AssetType::Model:          return "icon-model";
    case AssetType::Script:         return "icon-script";
    case AssetType::NativeSource:   return "icon-script";
    case AssetType::Audio:          return "icon-audio";
    case AssetType::Scene:          return "icon-scene";
    case AssetType::Animation:      return "icon-animation";
    case AssetType::Font:           return "icon-font";
    case AssetType::Prefab:         return "icon-prefab";
    case AssetType::OceanDepthCache:
    case AssetType::OceanWaveSpectrum:
    case AssetType::OceanFFTCollision:
    case AssetType::OceanSettings:
    case AssetType::OceanPreset:
        return "icon-unknown";
    case AssetType::UILayout:       return "icon-unknown";
    case AssetType::UIStyle:        return "icon-unknown";
    case AssetType::Graph:          return "icon-unknown";
    case AssetType::XML:            return "icon-unknown";
    default:                        return "icon-unknown";
    }
}

} // namespace GameEngine
