#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Editor
{

/// The path of an asset file, followed through each move that the AssetManager reports: a drag or a rename in the
/// editor, and a rename in another program or by version control. What saves into a file later holds this to find it. A
/// GUID does not tell, because the registry makes it from the path: a new file at the old path gets it. A folder stays at
/// its first path. While a delete holds the path (DeletedPaths), it follows no move, because another file has the path
/// then. Main thread only.
class FollowedAssetPath
{
    struct Follower;
    class Followers;

  public:
    /// The followed paths of the files that one delete took away.
    class DeletedPaths
    {
      public:
        /// Holds each path that is `deleted`, a file or a folder, or that is in it.
        void Hold(AssetManager* assets, const std::filesystem::path& deleted);
        /// The files are back, so their paths follow moves again.
        void Release();

      private:
        std::vector<std::weak_ptr<Follower>> m_Held;
    };

    /// Without `assets`, no move is seen. The path takes the name that the file has on the disk now, and a step that
    /// makes a deleted file again gives it this name. Reads the disk.
    FollowedAssetPath(const std::filesystem::path& path, AssetManager* assets);

    std::filesystem::path Get() const;
    /// True when `file` is this path as the asset registry compares paths, also in another letter case or with other
    /// separators.
    bool IsFor(const std::filesystem::path& file) const;
    /// A delete took the file, and another file has the path now.
    bool IsTakenByAnotherFile() const;
    /// What saves into the file asks this first. False when the save would write over another file (IsTakenByAnotherFile):
    /// `outError` then says what to do.
    bool MayWrite(std::string& outError) const;
    /// The file at the path is the owner's, also when a delete took the one before: the owner opened it or wrote it.
    void TakeFileAtPath();
    /// The owner wrote the deleted file again. It is the file of each path that the same delete held there. Not before
    /// the write: when that fails, the next file at the path is another one.
    void MarkFileRestored();

  private:
    std::shared_ptr<Follower> m_Follower;
};

} // namespace GameEngine::Editor
