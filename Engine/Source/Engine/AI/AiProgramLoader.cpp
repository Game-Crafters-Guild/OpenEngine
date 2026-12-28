#include "Engine/AI/AiProgramLoader.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/Assets/AiOptionSetAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Components/AiAgent.h"
#include "Assets/AssetManager.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::AIECS
{

// A load completes on a worker or inline. The loader reads only futures that are ready, so it never waits and
// takes no callback.
struct AiProgramLoader::ProgramLoad
{
    uint16 Program;
    AssetFuture Future;
};

struct AiProgramLoader::FileLoad
{
    GUID File;
    AssetFuture Future;
};

namespace
{

// True when the load has a result to take: it is done, or it never started.
bool IsFinished(AssetFuture& future)
{
    return !future.Valid() || future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
}

} // namespace

AiProgramLoader::AiProgramLoader(AiRegistry& registry, AssetManager& assets) : m_Registry(registry), m_Assets(assets)
{
    m_Registry.SetAssetLookup([this](const GUID& guid, AssetType& outType) { return FindAssetType(guid, outType); },
                              [this](const GUID& guid) { return m_Assets.GetRegistry().ResolveGuid(guid); });
}

AiProgramLoader::~AiProgramLoader()
{
    m_Registry.SetAssetLookup({}, {});
}

void AiProgramLoader::Update()
{
    if (m_Loads.empty() && m_FileLoads.empty() && m_Registry.GetPendingPrograms().empty() &&
        m_Registry.GetMissingProgramFiles().empty())
        return;
    if (m_Registry.GetVersion() != m_FailedVersion)
    {
        m_Failed.clear();
        m_FailedFiles.clear();
        m_FailedVersion = m_Registry.GetVersion();
    }
    RequestLoads();
    RequestFileLoads();
    BindFinishedLoads();
    AddFinishedFileLoads();
}

void AiProgramLoader::RequestFileLoads()
{
    for (const GUID& file : m_Registry.GetMissingProgramFiles())
    {
        const auto sameFile = [&file](const FileLoad& load) { return load.File == file; };
        if (std::any_of(m_FileLoads.begin(), m_FileLoads.end(), sameFile) ||
            std::find(m_FailedFiles.begin(), m_FailedFiles.end(), file) != m_FailedFiles.end())
            continue;
        m_FileLoads.push_back({file, m_Assets.LoadAssetAsync(file)});
    }
}

void AiProgramLoader::AddFinishedFileLoads()
{
    for (size_t index = 0; index < m_FileLoads.size();)
    {
        if (!IsFinished(m_FileLoads[index].Future))
        {
            ++index;
            continue;
        }
        FileLoad load = std::move(m_FileLoads[index]);
        m_FileLoads.erase(m_FileLoads.begin() + static_cast<std::ptrdiff_t>(index));
        const SharedPtr<Asset> asset = load.Future.Valid() ? load.Future.get() : nullptr;
        if (SharedPtr<const AiStateTreeAsset> file = std::dynamic_pointer_cast<const AiStateTreeAsset>(asset);
            file != nullptr && file->GetData() != nullptr)
        {
            m_Registry.AddProgramFile(std::move(file));
            continue;
        }
        m_FailedFiles.push_back(load.File);
        // The file by its name when the project's asset registry has its path.
        AssetMetadata metadata;
        const std::string file = m_Assets.GetRegistry().TryGetAssetMetadata(load.File, metadata)
                                     ? PathToUtf8(metadata.Path.OnDisk().filename()) + " (" + load.File.ToString() + ")"
                                     : load.File.ToString();
        Logger::Log::Error("AiProgramLoader: the program file {} that a state of a program runs did not load or is not "
                           "a .scribe asset, so each program that runs it waits and does not change. Fix the errors "
                           "logged before this line, or name a .scribe asset in the state's 'program'; the loader "
                           "asks again after the next change to the AI registrations, or at the next start.",
                           file);
    }
}

void AiProgramLoader::RequestLoads()
{
    for (const uint16 program : m_Registry.GetPendingPrograms())
    {
        if (IsLoading(program) || std::find(m_Failed.begin(), m_Failed.end(), program) != m_Failed.end())
            continue;
        m_Loads.push_back({program, m_Assets.LoadAssetAsync(m_Registry.GetStableId(program))});
    }
}

void AiProgramLoader::BindFinishedLoads()
{
    for (size_t index = 0; index < m_Loads.size();)
    {
        ProgramLoad& load = m_Loads[index];
        if (!IsFinished(load.Future))
        {
            ++index;
            continue;
        }
        const uint16 program = load.Program;
        const SharedPtr<Asset> asset = load.Future.Valid() ? load.Future.get() : nullptr;
        m_Loads.erase(m_Loads.begin() + static_cast<std::ptrdiff_t>(index));
        // Another caller can bind the program while its asset loads.
        if (!m_Registry.IsProgramPending(program) || Bind(program, asset))
            continue;
        m_Failed.push_back(program);
        Logger::Log::Error("AiProgramLoader: the AI program asset {} did not load or did not compile, so program {} "
                           "stays pending and its agents do not decide. Fix the errors logged before this line; the "
                           "loader asks again after the next change to the AI registrations, or at the next start.",
                           m_Registry.GetStableId(program).ToString(), program);
    }
}

bool AiProgramLoader::Bind(uint16 program, const SharedPtr<Asset>& asset)
{
    if (asset == nullptr)
        return false;
    const bool stateTree = (program & Components::AiAgent::kStateTreeProgramBit) != 0;
    if (stateTree)
    {
        if (SharedPtr<const AiStateTreeAsset> tree = std::dynamic_pointer_cast<const AiStateTreeAsset>(asset))
            return m_Registry.BindStateTree(program, std::move(tree));
    }
    else if (SharedPtr<const AiOptionSetAsset> options = std::dynamic_pointer_cast<const AiOptionSetAsset>(asset))
    {
        return m_Registry.BindProgram(program, std::move(options));
    }
    const char* expected = stateTree ? ".scribe" : ".aioptions";
    Logger::Log::Error("AiProgramLoader: the asset {} is not a {} asset, so program {} cannot use it. Name the GUID of "
                       "a {} asset in the scene.",
                       asset->GetGUID().ToString(), expected, program, expected);
    return false;
}

bool AiProgramLoader::FindAssetType(const GUID& guid, AssetType& outType) const
{
    AssetMetadata metadata;
    if (!m_Assets.GetRegistry().TryGetAssetMetadata(guid, metadata))
        return false;
    outType = metadata.Type;
    return true;
}

bool AiProgramLoader::IsLoading(uint16 program) const
{
    return std::any_of(m_Loads.begin(), m_Loads.end(),
                       [program](const ProgramLoad& load) { return load.Program == program; });
}

} // namespace GameEngine::AIECS
