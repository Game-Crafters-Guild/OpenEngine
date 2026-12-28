#include "AssetSearchRows.h"

#include "Assets/AssetRegistry.h"
#include "AssetCore/Asset.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace GameEngine
{

namespace
{
// Search dialog path line clips with overflow:hidden (no start-ellipsis); keep the
// string biased toward the asset name and parent folder when the full path is long.
constexpr size_t kMaxPathDetailChars = 52;
// U+2026 (horizontal ellipsis) as UTF-8 bytes.
constexpr std::string_view kEllipsis = "\xE2\x80\xA6";

// The id of the action row; no asset GUID hashes to it in practice.
constexpr SearchItemId kActionRowId = std::numeric_limits<SearchItemId>::max();

std::string ParentFolderAndFileName(const std::filesystem::path& path)
{
    std::string file = PathToUtf8(path.filename());
    std::filesystem::path parent = path.parent_path();
    if (parent.empty() || parent == path.root_path())
        return file;
    std::string parentName = PathToUtf8(parent.filename());
    if (parentName.empty() || parentName == ".")
        return file;
    return parentName + "/" + file;
}

std::string ClampDetailToSuffix(const std::string& detail)
{
    if (detail.size() <= kMaxPathDetailChars)
        return detail;
    const size_t ellipsisBytes = kEllipsis.size();
    if (kMaxPathDetailChars <= ellipsisBytes)
        return std::string(kEllipsis.substr(0, kMaxPathDetailChars));
    size_t start = detail.size() - (kMaxPathDetailChars - ellipsisBytes);
    // The cut never starts inside a character: a byte 10xxxxxx continues the one before it.
    while (start < detail.size() && (static_cast<unsigned char>(detail[start]) & 0xC0) == 0x80)
        ++start;
    return std::string(kEllipsis) + detail.substr(start);
}

std::string FormatFullPathDetail(const std::filesystem::path& relativePath)
{
    std::string full = PathToUtf8(relativePath);
    if (full.size() <= kMaxPathDetailChars)
        return full;

    std::string tail = ParentFolderAndFileName(relativePath);
    std::string withLead = std::string(kEllipsis) + "/" + tail;
    if (withLead.size() <= kMaxPathDetailChars)
        return withLead;

    // Filename / tail still too long: keep the rightmost part of the full path.
    return ClampDetailToSuffix(full);
}

// The rank of an asset for `query`: a name prefix over a name substring over a path match, and a
// shorter name first. Empty when the query matches neither name nor path.
std::optional<int> MatchScore(const std::string& name, const std::filesystem::path& path, const std::string& query)
{
    int score = 0;
    if (query.empty())
        score = 50;
    else if (StartsWithIgnoreCase(name, query))
        score = 100;
    else if (ContainsIgnoreCase(name, query))
        score = 75;
    else if (ContainsIgnoreCase(PathToUtf8(path), query))
        score = 25;
    else
        return std::nullopt;
    if (name.size() < 32)
        score += static_cast<int>(32 - name.size());
    return score;
}

std::string BuildDetail(const AssetIndexRecord& meta, const AssetSearchRows::Context& context)
{
    if (!context.ShowFullPath)
        return ClampDetailToSuffix(ParentFolderAndFileName(meta.Path));
    // The root can have other letters than meta.Path, so the project-relative path is the
    // registry's key-domain answer, not a lexical subtraction. An asset outside the project root (the
    // editor's content, a package mount) shows its whole path.
    std::string relativePath;
    if (!AssetRegistry::TryComputeCanonicalRelativePath(context.AssetRoot, meta.Path, relativePath))
        return FormatFullPathDetail(meta.Path);
    return FormatFullPathDetail(PathFromUtf8(relativePath));
}
} // namespace

AssetSearchRows::AssetSearchRows(Context context)
    : m_Context(std::move(context))
{
}

void AssetSearchRows::Add(const AssetIndexRecord& record, const AssetSearchProvider::Listing& listing,
                          AssetSearchCounts::Counts& counts)
{
    if (listing.Listed)
        ++counts.Listed;
    const std::optional<int> score = MatchScore(record.Name, record.Path, m_Context.Query);
    if (!score)
        return;
    if (!listing.Listed && !m_Context.ShowsAll)
    {
        ++counts.HiddenMatches;
        return;
    }

    SearchResultItem item;
    item.Id = AssetSearchProvider::ResultIdFor(record.Guid);
    item.Label = record.Name;
    item.Detail = BuildDetail(record, m_Context);
    if (!listing.DetailPrefix.empty())
        item.Detail = listing.DetailPrefix + " - " + item.Detail;
    item.TypeKey = AssetTypeToString(record.Type);
    item.Icon = SearchIcon::FromClass(AssetSearchProvider::GetIconClassForType(record.Type));
    item.UserData = record.Guid;
    if (record.Type == AssetType::Texture)
    {
        item.Icon.ImagePath = PathToUtf8(record.Path);
    }
    else if (m_Context.Thumbnails)
    {
        const bool staticModelListThumb = record.Type == AssetType::Model;
        std::string thumb = m_Context.Thumbnails->GetOrRequest(record.Path, 64, nullptr, staticModelListThumb);
        if (!thumb.empty())
            item.Icon.ImagePath = std::move(thumb);
    }
    m_Rows.push_back({std::move(item), *score, listing.Listed});
}

bool AssetSearchRows::IsEmpty() const
{
    return m_Rows.empty();
}

std::vector<SearchResultItem> AssetSearchRows::TakeSorted()
{
    std::sort(m_Rows.begin(), m_Rows.end(), [](const ScoredRow& a, const ScoredRow& b) {
        if (a.Listed != b.Listed)
            return a.Listed;
        if (a.Score != b.Score)
            return a.Score > b.Score;
        return a.Item.Label < b.Item.Label;
    });
    std::vector<SearchResultItem> items;
    items.reserve(m_Rows.size());
    for (ScoredRow& row : m_Rows)
        items.push_back(std::move(row.Item));
    m_Rows.clear();
    return items;
}

void AssetSearchRows::AppendActionRow(std::vector<SearchResultItem>& items, size_t hiddenMatches) const
{
    if (hiddenMatches == 0 && !m_Context.ShowsAll)
        return;
    SearchResultItem action;
    action.Id = kActionRowId;
    action.Label = m_Context.ShowsAll
                       ? "Show " + m_Context.Names.Listed + " only"
                       : "Show " + m_Context.Names.All + " (" + std::to_string(hiddenMatches) + ")";
    action.IsAction = true;
    items.push_back(std::move(action));
}

} // namespace GameEngine
