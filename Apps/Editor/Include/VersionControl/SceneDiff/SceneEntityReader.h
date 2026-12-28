#pragma once

#include "FileSystem/FileFacts.h"
#include "VersionControl/SceneDiff/SceneDiff.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

// Where the sections of each entity are in one version of a scene file, so that a read of one entity does not
// read the other ones.
class SceneEntityIndex final
{
  public:
    struct Range
    {
        uint64_t Offset = 0;
        uint64_t Size = 0;
    };

    // An index that `abort` cut short is void.
    SceneEntityIndex(std::string_view content, const std::atomic<bool>& abort);

    // The ranges that can hold the entity `sceneId`, in file order. Two ids can share a hash, so the caller checks
    // the id in the text.
    std::vector<Range> Find(std::string_view sceneId) const;

  private:
    struct Entry
    {
        uint64_t IdHash = 0;
        Range Where;
    };
    std::vector<Entry> m_Entries; // by IdHash, then by offset
};

struct SceneEntityReadInputs
{
    std::filesystem::path FilePath;
    // The facts of the file version that the caller knows. A read of another version gives no entity.
    FileSystem::FileFacts Facts;
    // The index of that version, or null to build it.
    std::shared_ptr<const SceneEntityIndex> Index;
    std::vector<std::string> SceneIds;
};

struct SceneEntityReadResult
{
    std::shared_ptr<const SceneEntityIndex> Index;
    struct Entity
    {
        std::string SceneId;
        // The entity as an unchanged object, whose original and current values are those of the file. Empty when the
        // file has no such entity.
        std::optional<SceneObjectDiff> Object;
    };
    std::vector<Entity> Entities;
    // True when the file is not the version that the inputs name.
    bool FileMoved = false;
};

// Reads entities that the scene diff does not name. Such an entity is the same in the file and in its base revision,
// so the file gives its base values. Reads the disk: for a job. `abort` ends the build of the index, and makes the
// result void.
SceneEntityReadResult ReadUnchangedSceneEntities(const SceneEntityReadInputs& inputs, const std::atomic<bool>& abort);

} // namespace GameEngine::Editor
