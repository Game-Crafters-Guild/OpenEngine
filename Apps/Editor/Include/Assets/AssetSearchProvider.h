#pragma once

#include "UI/Controls/SearchDialog.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "AssetCore/AssetTypes.h"
#include "AssetCore/Asset.h"

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{

class AssetRegistry;
class IThumbnailProvider;
struct AssetIndexRecord;
class AssetSearchCounts;

/// ISearchProvider implementation that searches the AssetRegistry.
/// Supports type filtering (e.g., textures only) and path display control.
/// It lists every source's assets except the files under a source's interface folders
/// (AssetSourceDesc::InterfaceFolders: the editor's icons, layouts and style sheets).
class AssetSearchProvider : public ISearchProvider
{
public:
    /// How the picker lists one asset that passes the filters.
    struct Listing
    {
        /// False keeps the row behind the picker's last row, "Show <all> (N)", until a user runs it.
        bool Listed = true;
        /// The text that leads the row's detail line, before its path ("4096 x 4096, 16-bit").
        std::string DetailPrefix;
        /// True when a ListingRead::CachedOnly call cannot answer without reading the file.
        bool Pending = false;
        /// True when the answer comes from the asset's file, read now or before. These rows come
        /// after all other rows at every opening, so a cache of earlier reads never changes the order.
        bool FromFile = false;
    };

    /// Whether a list preference may read the asset's file to answer.
    enum class ListingRead : uint8_t
    {
        /// On the UI thread: answer from what is known, or report Pending.
        CachedOnly,
        /// On a job: read the file. Calls for different assets can run at the same time.
        ReadFiles,
    };
    using ListPreference = std::function<Listing(const AssetIndexRecord&, ListingRead)>;

    /// The names the action rows give the two lists: "Show <All> (N)" and "Show <Listed> only".
    /// While all rows show, the search field reads "Search <All>".
    struct ListNames
    {
        /// The assets a list preference lists first ("heightmaps").
        std::string Listed;
        /// Every asset the filters accept ("all images").
        std::string All;
    };

    explicit AssetSearchProvider(AssetRegistry* registry);

    /// Restrict results to specific asset types. Empty = all types.
    void SetTypeFilter(const std::vector<AssetType>& types);

    /// Optional semantic filter applied after type filtering. Takes the index
    /// row rather than full metadata: bulk enumeration reads a snapshot, and a
    /// filter needing dependency or subasset data would force a per-asset fetch.
    void SetMetadataFilter(std::function<bool(const AssetIndexRecord&)> filter);

    /// Whether Detail shows the full relative path or only parent folder + filename.
    /// Long paths are shortened so the tail (folder + name) stays visible in narrow UI.
    /// Default: true (full path when short; otherwise tail-preferring).
    void SetShowFullPath(bool show);

    /// Optional thumbnail provider for image previews in result icons.
    /// When set, cached thumbnails are used immediately; uncached assets
    /// fall back to the CSS class icon.
    void SetThumbnailProvider(IThumbnailProvider* provider);

    /// The status line when the filters leave no asset at all, whatever the query: what is missing
    /// and how to add it. Empty keeps the default "No results found".
    void SetNoCandidatesText(std::string text);

    /// The search field's placeholder; "Search <All>" replaces it while all rows show. Empty keeps
    /// the default, which names the one accepted type ("Search Day Cycle Profile assets...";
    /// AssetTypeDisplayName).
    void SetPlaceholderText(std::string text);

    /// Lists first the assets `preference` marks listed; the others wait behind an action row,
    /// "Show <All> (N)", at the end. A search delivers the rows that need no file at once, then the
    /// rows from files as its last batch: the Pending ones are read on `jobs`.
    void SetListPreference(ListPreference preference, ListNames names, JobSystem::WorkStealingThreadPool& jobs);

    void BeginSearch(const std::string& query, ResultSink sink) override;
    void CancelSearch() override;
    std::string GetPlaceholderText() const override;
    std::string FormatResultSummary(std::span<const SearchResultItem> results) const override;
    /// Switches between the two lists: every accepted asset, ended by "Show <Listed> only", and the
    /// listed assets, ended by "Show <All> (N)". Each batch puts its listed rows first, and the rows
    /// from files come last: the whole list is listed first while every unlisted row is FromFile.
    void RunAction(const SearchResultItem& action) override;

    /// Returns the CSS icon class name for a given asset type (e.g. "icon-model").
    /// Public so other UI controls (e.g. AssetField) can reuse the same mapping.
    static std::string GetIconClassForType(AssetType type);

    /// The SearchResultItem::Id this provider assigns to an asset, so a field can
    /// name its current value to SearchDialog::SetInitialSelection.
    static SearchItemId ResultIdFor(const GUID& guid);

private:

    AssetRegistry* m_Registry = nullptr;
    IThumbnailProvider* m_Thumbnails = nullptr;
    std::unordered_set<AssetType> m_TypeFilter;
    std::function<bool(const AssetIndexRecord&)> m_MetadataFilter;
    bool m_ShowFullPath = true;
    std::string m_NoCandidatesText;
    std::string m_PlaceholderText;
    ListPreference m_ListPreference;
    ListNames m_ListNames;
    JobSystem::WorkStealingThreadPool* m_Jobs = nullptr;
    bool m_ShowsAll = false;
    // The newest search's counts, shared with the job that reads its pending listings.
    std::shared_ptr<AssetSearchCounts> m_Counts;
    std::atomic<bool> m_Cancelled{false};
};

} // namespace GameEngine
