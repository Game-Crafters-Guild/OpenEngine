#pragma once

#include "ECS/Systems.h"

#include <memory>

namespace GameEngine
{

/// Who starts and stops the C# GameSystemRunner.
enum class ManagedRunnerOwner : uint8
{
    /// The link starts the runner on its first tick and stops it when destroyed (the Player).
    Bridge,
    /// The caller starts and stops the runner in the CoreCLR host; the link only ticks it (the editor's PlayModeDriver).
    Caller,
};

class ManagedRunnerLink;

/// Ticks the C# GameSystem and IEntitySystem instances once a frame, in the frame's system pass.
/// The Player and the editor's Play add it with AddManagedSystemBridge.
class ManagedSystemBridge : public ECS::ISystem
{
public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    explicit ManagedSystemBridge(std::unique_ptr<ManagedRunnerLink> link);
    ~ManagedSystemBridge() override;

    void Update(ECS::World& world, float32 deltaTime) override;
    const char* GetName() const override { return "ManagedSystemBridge"; }
    /// A C# system can call the clock's setters, which throw inside a job, so the bridge runs on the calling thread.
    bool RequiresExclusiveUpdate() const override { return true; }
    /// Turning the bridge on lets it try a failed resolve or start again, so the editor's next Play can find the scripts.
    void SetEnabled(bool enable) override;

private:
    std::unique_ptr<ManagedRunnerLink> m_Link;
};

/// Adds the system that ticks the C# systems to `systems`. `owner` names who starts and stops the runner.
void AddManagedSystemBridge(ECS::SystemManager& systems, ManagedRunnerOwner owner);

} // namespace GameEngine
