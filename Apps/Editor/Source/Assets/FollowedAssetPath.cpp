#include "Assets/FollowedAssetPath.h"

#include "AssetCore/AssetPath.h"
#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Events/Event.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"

#include <format>
#include <mutex>
#include <span>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

// Guards each Follower and each list of them: the file watcher reports a move on its own thread.
std::mutex s_Mutex;

} // namespace

struct FollowedAssetPath::Follower
{
    explicit Follower(std::filesystem::path path) { Set(std::move(path)); }

    void Set(std::filesystem::path path)
    {
        Key = AssetPaths::NormalizePathForMap(path);
        Path = std::move(path);
    }

    // What is at Path now is another file.
    bool IsDeleted() const { return Deleted && *Deleted; }

    // Not by a move to another extension: a program that keeps the old file before a save does that, and the file that
    // it then writes at the path is the asset.
    bool IsMovedBy(const AssetRename& move) const
    {
        return !IsDeleted() && LowerCaseExtension(move.NewPath) == LowerCaseExtension(Path);
    }

    std::filesystem::path Path;
    std::filesystem::path Key;
    std::shared_ptr<bool> Deleted; // of the delete that took the file, one for all paths of that file
};

// The followed paths of one AssetManager, with one subscription for all.
class FollowedAssetPath::Followers
{
  public:
    static std::shared_ptr<Followers> Of(AssetManager& assets)
    {
        // The event of the manager owns the list through the callback. So the list goes with the manager, and a later
        // manager at the same address gets its own.
        static std::vector<std::pair<AssetManager*, std::weak_ptr<Followers>>> s_Lists;
        std::erase_if(s_Lists, [](const auto& entry) { return entry.second.expired(); });
        for (const auto& [manager, list] : s_Lists)
            if (manager == &assets)
                return list.lock();
        auto followers = std::make_shared<Followers>();
        followers->m_Moves = assets.AssetsRenamed.Subscribe([followers](std::span<const AssetRename> moves)
                                                            { followers->Follow(moves); });
        s_Lists.emplace_back(&assets, followers);
        return followers;
    }

    void Add(const std::shared_ptr<Follower>& follower)
    {
        const std::lock_guard<std::mutex> lock(s_Mutex);
        if (m_Followers.size() == m_Followers.capacity()) // before it grows
            std::erase_if(m_Followers, [](const std::weak_ptr<Follower>& entry) { return entry.expired(); });
        m_Followers.push_back(follower);
    }

    // Adds each path at `deleted` or in it to `outHeld`, but not one that another delete holds.
    void Hold(const std::filesystem::path& deleted, std::vector<std::weak_ptr<Follower>>& outHeld)
    {
        const std::filesystem::path key = AssetPaths::NormalizePathForMap(deleted);
        FastHashMap<std::filesystem::path, std::shared_ptr<bool>> files;
        const std::lock_guard<std::mutex> lock(s_Mutex);
        for (const std::weak_ptr<Follower>& entry : m_Followers)
        {
            const std::shared_ptr<Follower> follower = entry.lock();
            if (!follower || follower->IsDeleted() || !IsAtOrIn(follower->Key, key))
                continue;
            std::shared_ptr<bool>& isDeleted = files[follower->Key];
            if (!isDeleted)
                isDeleted = std::make_shared<bool>(true);
            follower->Deleted = isDeleted;
            outHeld.push_back(entry);
        }
    }

  private:
    // Both are keys, so they have the same letter case and the separator '/'.
    static bool IsAtOrIn(const std::filesystem::path& path, const std::filesystem::path& fileOrFolder)
    {
        const std::filesystem::path::string_type& name = path.native();
        const std::filesystem::path::string_type& start = fileOrFolder.native();
        return name.starts_with(start) && (name.size() == start.size() || name[start.size()] == '/');
    }

    void Follow(std::span<const AssetRename> moves)
    {
        // The key of a move is made once, however many paths there are.
        FastHashMap<std::filesystem::path, const AssetRename*> moveOf;
        moveOf.reserve(moves.size());
        for (const AssetRename& move : moves)
            moveOf.emplace(AssetPaths::NormalizePathForMap(move.OldPath), &move);

        const std::lock_guard<std::mutex> lock(s_Mutex);
        for (const std::weak_ptr<Follower>& entry : m_Followers)
        {
            const std::shared_ptr<Follower> follower = entry.lock();
            if (!follower)
                continue;
            const auto found = moveOf.find(follower->Key);
            if (found != moveOf.end() && follower->IsMovedBy(*found->second))
                follower->Set(found->second->NewPath);
        }
    }

    std::vector<std::weak_ptr<Follower>> m_Followers;
    EventSubscription m_Moves;
};

FollowedAssetPath::FollowedAssetPath(const std::filesystem::path& path, AssetManager* assets)
    : m_Follower(std::make_shared<Follower>(AssetPath(path).WithNameOnDisk()))
{
    if (assets)
        Followers::Of(*assets)->Add(m_Follower);
}

std::filesystem::path FollowedAssetPath::Get() const
{
    const std::lock_guard<std::mutex> lock(s_Mutex);
    return m_Follower->Path;
}

bool FollowedAssetPath::IsFor(const std::filesystem::path& file) const
{
    const std::filesystem::path key = AssetPaths::NormalizePathForMap(file);
    const std::lock_guard<std::mutex> lock(s_Mutex);
    return m_Follower->Key == key;
}

bool FollowedAssetPath::IsTakenByAnotherFile() const
{
    std::filesystem::path path;
    {
        const std::lock_guard<std::mutex> lock(s_Mutex);
        if (!m_Follower->IsDeleted())
            return false;
        path = m_Follower->Path;
    }
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

bool FollowedAssetPath::MayWrite(std::string& outError) const
{
    if (!IsTakenByAnotherFile())
        return true;
    outError = std::format("Another file has the name '{}' now. Rename that file, then save again.",
                           PathToUtf8(Get().filename()));
    return false;
}

void FollowedAssetPath::TakeFileAtPath()
{
    const std::lock_guard<std::mutex> lock(s_Mutex);
    m_Follower->Deleted.reset();
}

void FollowedAssetPath::MarkFileRestored()
{
    const std::lock_guard<std::mutex> lock(s_Mutex);
    if (m_Follower->Deleted)
        *m_Follower->Deleted = false;
}

void FollowedAssetPath::DeletedPaths::Hold(AssetManager* assets, const std::filesystem::path& deleted)
{
    if (assets)
        Followers::Of(*assets)->Hold(deleted, m_Held);
}

void FollowedAssetPath::DeletedPaths::Release()
{
    const std::lock_guard<std::mutex> lock(s_Mutex);
    for (const std::weak_ptr<Follower>& entry : m_Held)
        if (const std::shared_ptr<Follower> follower = entry.lock())
            follower->Deleted.reset();
    m_Held.clear();
}

} // namespace GameEngine::Editor
