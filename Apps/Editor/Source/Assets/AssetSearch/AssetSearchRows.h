#pragma once

#include "AssetSearchCounts.h"
#include "Assets/AssetSearchProvider.h"

#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{

class IThumbnailProvider;
struct AssetIndexRecord;

// The rows of one batch of an asset search: each asset the query matches and its listing shows, the
// listed ones first, then by rank and by name.
class AssetSearchRows
{
public:
    // What a row needs besides its record and its listing.
    struct Context
    {
        std::string Query;
        std::filesystem::path AssetRoot;
        bool ShowFullPath = true;
        bool ShowsAll = false;
        AssetSearchProvider::ListNames Names;
        // Null on a job: a thumbnail is asked for on the UI thread only.
        IThumbnailProvider* Thumbnails = nullptr;
    };

    explicit AssetSearchRows(Context context);

    // Counts `record` in `counts`, and adds its row when the query matches it and `listing` shows it.
    void Add(const AssetIndexRecord& record, const AssetSearchProvider::Listing& listing,
             AssetSearchCounts::Counts& counts);
    bool IsEmpty() const;
    // The listed rows first, then by rank and by name. The batch is empty after the call.
    std::vector<SearchResultItem> TakeSorted();
    // Ends a search's last batch with its action row: "Show <All> (N)" when the list preference held
    // matches back, or "Show <Listed> only" while every match shows.
    void AppendActionRow(std::vector<SearchResultItem>& items, size_t hiddenMatches) const;

private:
    struct ScoredRow
    {
        SearchResultItem Item;
        int Score = 0;
        bool Listed = true;
    };

    Context m_Context;
    std::vector<ScoredRow> m_Rows;
};

} // namespace GameEngine
