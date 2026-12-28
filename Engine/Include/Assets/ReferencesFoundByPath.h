#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{

/// A reference whose GUID names no asset, so a load used the asset at the reference's path. That asset can be another
/// one than the reference was made for.
struct ReferenceFoundByPath
{
    GUID User;                      ///< the asset that has the reference: a scene, a prefab, a material or a clip
    std::filesystem::path UserFile; ///< its file, empty when only the GUID is known. Neither: the open scene
    GUID Guid;                      ///< the GUID that the reference names
    std::string Path;               ///< the path that the reference names
    GUID Found;                     ///< the asset at that path
    uint32 Places = 0;              ///< how often a scene has the reference. 0 for a user whose places nobody counts.
};

/// The references that the loads of this session found by their path. One entry stands for all references of one user
/// with one GUID. Any thread can call it.
class ReferencesFoundByPath
{
  public:
    bool IsEmpty() const;

    /// Makes no allocation, so a reader that resolves a reference in each frame asks this before it calls Add.
    bool Contains(const GUID& user, const GUID& guid) const;

    /// Adds `reference`, or adds its places to the entry with the same user and the same GUID.
    void Add(ReferenceFoundByPath reference);

    /// Drops the entries of `user`: its file is read again, or it is written or changed.
    void Forget(const GUID& user);

    std::vector<ReferenceFoundByPath> GetAll() const;

    /// True when the entries changed since the last call.
    bool TakeChange();

  private:
    mutable std::mutex m_Mutex;
    FlatMap<std::pair<GUID, GUID>, ReferenceFoundByPath> m_References; // by User and Guid
    std::atomic<bool> m_HasChanged{false};
};

/// What to do about a reference that a load found by its path, when `user` has that type. For a person who does not
/// know what a GUID is.
std::string_view AdviceForReferenceFoundByPath(AssetType user);

/// The line for a reference of `user` that a load found by its path at `shownFile`, which ends with `advice`. It says
/// `places` when it is more than 1. The editor's Console and the export write it.
std::string DescribeReferenceFoundByPath(std::string_view user, std::string_view shownFile, uint32 places,
                                         std::string_view advice);

} // namespace GameEngine
