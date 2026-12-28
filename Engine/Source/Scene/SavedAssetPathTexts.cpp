#include "Scene/SavedAssetPathTexts.h"

#include "Scene/SavedAssetPathTextsTesting.h"
#include "Types/PathUtils.h"

#include <utility>

namespace GameEngine::Scene
{
namespace
{
// The count of the ScopedAssetPathResolutionCountForTesting of this thread, or null.
thread_local std::size_t* t_ResolutionCount = nullptr;

// `path` resolved on disk: links resolved, letter case as on disk; a tail that does not exist stays as spelled.
std::filesystem::path ResolveOnDisk(const std::filesystem::path& path, std::error_code& error)
{
    if (t_ResolutionCount)
        ++*t_ResolutionCount;
    return std::filesystem::weakly_canonical(path, error);
}
} // namespace

SavedAssetPathTexts::SavedAssetPathTexts(std::filesystem::path assetRoot)
    : m_AssetRoot(std::move(assetRoot))
{
}

std::string SavedAssetPathTexts::RelativeText(const std::filesystem::path& path)
{
    if (path.empty())
        return {};
    if (m_AssetRoot.empty())
        return PathToUtf8(path);
    const auto [entry, inserted] = m_TextByPath.try_emplace(path.native());
    if (inserted)
        entry->second = Resolve(path);
    return entry->second;
}

const std::string* SavedAssetPathTexts::FindReference(const GUID& guid) const
{
    const auto reference = m_ReferenceByGuid.find(guid);
    return reference == m_ReferenceByGuid.end() ? nullptr : &reference->second;
}

void SavedAssetPathTexts::KeepReference(const GUID& guid, std::string text)
{
    m_ReferenceByGuid.insert_or_assign(guid, std::move(text));
}

std::string SavedAssetPathTexts::Resolve(const std::filesystem::path& path)
{
    std::error_code error;
    const std::filesystem::path canonicalPath = ResolveOnDisk(path, error);
    if (error)
        return PathToUtf8(path);
    if (!m_RootResolved)
    {
        m_CanonicalRoot = ResolveOnDisk(m_AssetRoot, m_RootError);
        m_RootResolved = true;
    }
    if (m_RootError)
        return PathToUtf8(path);
    if (canonicalPath.lexically_relative(m_CanonicalRoot) == ".")
        return ".";
    const std::filesystem::path relative = RelativePathUnderRoot(canonicalPath, m_CanonicalRoot);
    return relative.empty() ? PathToUtf8(path) : PathToUtf8(relative);
}

void SavedAssetPathTexts::RecordPathLeftOut(const std::string& text, bool hasIdentity)
{
    m_PathsLeftOut.Insert(text);
    if (!hasIdentity && m_PathWithoutIdentity.empty())
        m_PathWithoutIdentity = text;
}

std::string SavedAssetPathTexts::DescribePathsLeftOut() const
{
    if (m_PathsLeftOut.Empty())
        return {};
    std::string text = "'" + *m_PathsLeftOut.begin() + "'";
    if (const std::size_t more = m_PathsLeftOut.Size() - 1; more > 0)
        text += " and " + FormatCount(more, "other", "others");
    return text;
}

ScopedAssetPathResolutionCountForTesting::ScopedAssetPathResolutionCountForTesting()
    : m_Previous(t_ResolutionCount)
{
    t_ResolutionCount = &m_Count;
}

ScopedAssetPathResolutionCountForTesting::~ScopedAssetPathResolutionCountForTesting()
{
    t_ResolutionCount = m_Previous;
}

} // namespace GameEngine::Scene
