#pragma once

#include "AssetCore/AssetTypes.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine
{
class Asset;
class AssetManager;
class GUID;
} // namespace GameEngine

namespace GameEngine::AIECS
{

class AiRegistry;

/// Loads the asset of each pending program of the registry (a scene names it by its GUID) and binds it into the
/// program's id, and loads each program file that a state of a program runs and the registry does not have. The engine
/// calls Update once per frame on the main thread, before the systems run. While it lives, the registry checks the
/// Asset arguments of a program against the project's assets.
class AiProgramLoader
{
public:
    /// `registry` and `assets` must outlive the loader. Sets the registry's asset lookup and GUID resolve; the destructor
    /// clears them.
    AiProgramLoader(AiRegistry& registry, AssetManager& assets);
    ~AiProgramLoader();
    AiProgramLoader(const AiProgramLoader&) = delete;
    AiProgramLoader& operator=(const AiProgramLoader&) = delete;

    /// Asks for the asset of each new pending program, and binds each load that is ready. It never waits. Call it on
    /// the main thread while no AI system runs.
    void Update();

private:
    // One asset load of a pending program.
    struct ProgramLoad;
    // One asset load of a program file that a state runs.
    struct FileLoad;

    // Asks once for the asset of each pending program that has no load and did not fail.
    void RequestLoads();
    // Binds each program whose load is ready, and forgets the load.
    void BindFinishedLoads();
    // Asks once for each program file that the registry misses, that has no load and did not fail.
    void RequestFileLoads();
    // Gives the registry each program file whose load is ready, and forgets the load.
    void AddFinishedFileLoads();
    // False, with an error for an asset of the wrong kind, when the asset does not bind.
    bool Bind(uint16 program, const SharedPtr<Asset>& asset);
    bool IsLoading(uint16 program) const;
    // True, with the asset's type, when the project's asset registry has an asset with the GUID.
    bool FindAssetType(const GUID& guid, AssetType& outType) const;

    AiRegistry& m_Registry;
    AssetManager& m_Assets;
    std::vector<ProgramLoad> m_Loads;
    // The programs whose asset did not load or bind. A change to the registrations (a game module build) can fix
    // a refused name, so the loader asks for them again when the registry version changes.
    std::vector<uint16> m_Failed;
    std::vector<FileLoad> m_FileLoads;
    // The program files that did not load or are not .scribe assets; asked for again like m_Failed.
    std::vector<GUID> m_FailedFiles;
    uint64 m_FailedVersion = 0;
};

} // namespace GameEngine::AIECS
