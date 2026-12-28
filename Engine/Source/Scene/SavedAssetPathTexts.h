#pragma once

#include "AssetCore/GUID.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <filesystem>
#include <string>
#include <system_error>

namespace GameEngine::Scene
{
/// The text that one scene save writes for each asset path and for each reference to a known asset. The save resolves
/// the asset root and each different path on disk once, and asks the asset database for each known GUID once. Keep an
/// instance for one save only: a file can move between two saves.
class SavedAssetPathTexts
{
  public:
    explicit SavedAssetPathTexts(std::filesystem::path assetRoot);

    SavedAssetPathTexts(const SavedAssetPathTexts&) = delete;
    SavedAssetPathTexts& operator=(const SavedAssetPathTexts&) = delete;

    /// `path` spelled relative to the asset root when it lies inside the root (the root itself is "."), with both
    /// paths in their canonical form (links resolved, letter case as on disk). Otherwise, when the disk cannot
    /// resolve a path, or when the root is empty, `path` as a generic UTF-8 string. Empty for an empty path.
    std::string RelativeText(const std::filesystem::path& path);

    /// The text that KeepReference got for `guid`, or null. The next KeepReference can move it.
    const std::string* FindReference(const GUID& guid) const;

    /// Keeps the text of a reference to `guid`, an asset that the asset database knows: only then the text follows
    /// from the GUID alone.
    void KeepReference(const GUID& guid, std::string text);

    /// Records an asset path that no line of the save can hold (FitsQuotedValue). With an identity the line names the
    /// asset by that alone. Without one, no line can name the asset.
    void RecordPathLeftOut(const std::string& text, bool hasIdentity);
    /// The recorded paths for a message: the first one, and the number of the others. Empty when there is none.
    std::string DescribePathsLeftOut() const;
    /// The first recorded path of an asset without an identity. Empty when there is none.
    const std::string& GetPathWithoutIdentity() const { return m_PathWithoutIdentity; }

  private:
    std::string Resolve(const std::filesystem::path& path);

    std::filesystem::path m_AssetRoot;
    std::filesystem::path m_CanonicalRoot;
    // Set by the first Resolve, which resolves the root on disk.
    bool m_RootResolved = false;
    std::error_code m_RootError;
    FastHashMap<std::filesystem::path::string_type, std::string> m_TextByPath;
    FastHashMap<GUID, std::string> m_ReferenceByGuid;
    FlatSet<std::string> m_PathsLeftOut;
    std::string m_PathWithoutIdentity;
};

} // namespace GameEngine::Scene
