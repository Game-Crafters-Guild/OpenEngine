#pragma once

// A clip whose load the test holds: the AssetManager loads on a one-worker job system whose worker
// first runs a gate job, so a load of the clip stays in flight until OpenGate. The clip is a test
// tone in a temporary folder, registered by path.

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include "AudioTestTone.h"

#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <system_error>

namespace AudioTestSupport
{

class HeldClipLoad
{
public:
    /// Starts the held job system and the AssetManager and registers the tone clip. False when the
    /// AssetManager does not initialize.
    bool Start(const std::string& folderName)
    {
        m_Gate = m_GateOpen.get_future().share();
        m_JobSystem = std::make_unique<::JobSystem::WorkStealingThreadPool>(1);
        m_JobSystem->Submit([gate = m_Gate] { gate.wait(); });

        m_ReadQueue = std::make_unique<GameEngine::FileSystem::FileReadQueue>(*m_JobSystem);
        m_Assets = std::make_unique<GameEngine::AssetManager>();
        if (!m_Assets->Initialize(m_ReadQueue.get()))
            return false;

        m_Folder = GameEngine::TestUtils::MakeUniqueTempDirectory(folderName);
        std::filesystem::create_directories(m_Folder);
        const std::filesystem::path path = m_Folder / "pending-tone.wav";
        const auto wav = MakeTestToneWav();
        {
            std::ofstream file(path, std::ios::binary);
            file.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
        }

        GameEngine::AssetMetadata metadata;
        metadata.Guid = m_Assets->GetRegistry().GetOrCreateAssetGUID(path);
        metadata.Path = path;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.Type = GameEngine::AssetType::Audio;
        metadata.FileSize = wav.size();
        metadata.LastModified = std::filesystem::last_write_time(path);
        m_Assets->GetRegistry().RegisterAssetMetadata(metadata);
        m_ClipGuid = metadata.Guid;
        return true;
    }

    /// Lets the held load run.
    void OpenGate()
    {
        if (m_GateOpened)
            return;
        m_GateOpened = true;
        m_GateOpen.set_value();
    }

    /// Opens the gate, shuts down the AssetManager and the job system, and deletes the folder. An
    /// AudioSystem on Assets() must be gone first.
    void Stop()
    {
        OpenGate();
        if (m_Assets)
            m_Assets->Shutdown();
        m_Assets.reset();
        m_ReadQueue.reset();
        if (m_JobSystem)
            m_JobSystem->Shutdown();
        m_JobSystem.reset();
        if (!m_Folder.empty())
        {
            std::error_code error;
            std::filesystem::remove_all(m_Folder, error);
        }
    }

    GameEngine::AssetManager& Assets() { return *m_Assets; }
    const GameEngine::GUID& ClipGuid() const { return m_ClipGuid; }

private:
    std::promise<void> m_GateOpen;
    std::shared_future<void> m_Gate;
    bool m_GateOpened = false;
    std::unique_ptr<::JobSystem::WorkStealingThreadPool> m_JobSystem;
    std::unique_ptr<GameEngine::FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<GameEngine::AssetManager> m_Assets;
    std::filesystem::path m_Folder;
    GameEngine::GUID m_ClipGuid{};
};

} // namespace AudioTestSupport
