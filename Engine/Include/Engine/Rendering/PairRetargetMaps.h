#pragma once

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "Engine/Rendering/AuthoredRetargetMaps.h"
#include "Events/Event.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
class Asset;
class AssetManager;
class AssetRegistry;

namespace Animation
{
class HumanoidRig;
}

namespace Engine::Renderer
{

/// The retarget map of each pair of models: the model a clip was made on and the model that plays it. The animation
/// system and the humanoid retarget system of one world share a table, because a listing of the map files reads the
/// whole registry. The second runs after the first, so the table takes no lock. It keeps what it found for each pair
/// until Clear. It never waits on a load.
class PairRetargetMaps
{
public:
    /// The two models of a retarget and their files.
    struct Models
    {
        GUID Source;
        std::filesystem::path SourcePath;
        GUID Target;
        std::filesystem::path TargetPath;
    };

    /// A pair's map, and the map file when one was used. A null map means that the project's map files still load.
    struct Found
    {
        GUID Map;
        std::filesystem::path File; // empty for a map that the engine builds
    };

    /// The map file that names the two models (AuthoredRetargetMaps); otherwise a map that the engine builds in memory
    /// from the two rigs and registers under a GUID derived from the two models. The first ask lists the map files and
    /// asks for their loads; no ask waits on a load, and while one runs the answer is a null map: ask again on a later
    /// update. A file that does not load or does not name two models logs an error, and a second file for a pair logs a
    /// warning. Each line gives the fix and comes once in the process. It comes again for another fault, and also when a
    /// new load of the file still names no models.
    Found FindOrBuild(AssetManager& assets, const Models& models, const Animation::HumanoidRig& sourceRig,
                      const Animation::HumanoidRig& targetRig);

    /// True while a map file that FindOrBuild asked for still loads. It asks the asset manager for nothing, so a caller
    /// can wait on a pair with no work but this read.
    bool IsLoading() const;

    /// Forgets the kept answers. Call it when a model or clip changes.
    void Clear();

    /// Forgets the kept answers when the project can hold other map files or other GUIDs than at the first ask: after an
    /// event of a map, a rename, a change of the mounts, or the end of a startup scan that ran then. Call it before the
    /// first ask of an update. Returns a number that is another one after each change, so each system that shares the
    /// table sees a change that another one found first.
    uint64 ForgetChangedFiles(const AssetManager& assets);

    /// The GUID under which FindOrBuild registers the map that it builds for a pair.
    static GUID BuiltMapGuid(const GUID& source, const GUID& target);

private:
    struct Pair
    {
        GUID Source;
        GUID Target;
        bool operator==(const Pair&) const = default;
    };
    struct PairHash
    {
        uint64 operator()(const Pair& pair) const;
    };
    struct FileLoad
    {
        AuthoredRetargetMaps::MapFile File;
        std::shared_future<SharedPtr<Asset>> Loaded;
    };

    // Reads the map files into m_Authored. False while one of them loads.
    bool ReadFiles(AssetManager& assets);
    void ListFiles(AssetManager& assets);
    // Names the map file that has the file name of this pair but names other models.
    void WarnOfFileWithThePairsName(const AssetRegistry& registry, const Models& models) const;

    FastHashMap<Pair, Found, PairHash> m_Choices;
    AuthoredRetargetMaps m_Authored;
    bool m_AreFilesRead = false;
    std::vector<FileLoad> m_Loads; // from the first ask after Clear until every load has ended

    // The map files, kept until ForgetChangedFiles drops them, because a listing reads the whole registry.
    std::vector<AuthoredRetargetMaps::MapFile> m_Files;
    bool m_AreFilesListed = false;
    std::vector<std::string> m_ScansAtListing; // the sources whose startup scan ran
    uint64 m_ListedSourceVersion = 0;
    uint64 m_ChangeCount = 0;
    // Set by both watchers on any thread. A rename gives a model a new GUID, and the table holds the one from before.
    std::shared_ptr<std::atomic<bool>> m_HasChanged = std::make_shared<std::atomic<bool>>(false);
    AssetReloadInvalidator m_MapWatcher;
    EventSubscription m_RenameWatcher;
};

} // namespace Engine::Renderer
} // namespace GameEngine
