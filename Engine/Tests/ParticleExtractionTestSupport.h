#pragma once

// A world with a particle simulation and an extraction of its own, for the tests of the particle extraction.

#include "ExtractionHarness.h"

#include "Assets/AssetManager.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/SettleThreadScratch.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/Rendering/ParticleExtraction.h"
#include "Particles/Systems/ParticleSimulationSystem.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Testing::ExtractionFastPath
{

// A stack of `count` particles that are born at once, live 100 s and stay where they are born, `size` across.
inline std::string StillStack(uint32 count, float size, const std::string& processors = {})
{
    return R"({"version":1,"entryPhase":1,"lifetime":100,"phases":[{"id":1,"label":"Spawn","processors":[)"
           R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":)" +
           std::to_string(count) +
           R"(}},{"type":"property","id":3,"stage":"birth","parameters":{"target":"size","operation":"set","value":[)"
           R"({"mode":"constant","value":)" +
           std::to_string(size) + "}]}}" + processors + "]}]}";
}

// A point light on each particle.
inline constexpr const char* kLight = R"(,{"type":"light","id":4,"stage":"update"})";

// Registers a triangle `2 * halfSize` m across with its bounds set, as an imported mesh has them. Its apex is at
// (0, halfSize), its base at y = -halfSize.
inline GUID RegisterBoundedTriangle(ExtractionHarness& h, float halfSize)
{
    const GUID guid = FixedGuid(0x33);
    Mesh mesh{};
    mesh.Name = "BoundedTriangle";
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = halfSize;
    v1.Position[0] = -halfSize;
    v1.Position[1] = -halfSize;
    v2.Position[0] = halfSize;
    v2.Position[1] = -halfSize;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    mesh.MinBounds[0] = -halfSize;
    mesh.MinBounds[1] = -halfSize;
    mesh.MaxBounds[0] = halfSize;
    mesh.MaxBounds[1] = halfSize;
    h.rs.GetMeshGPURegistry().RegisterSubmesh({guid, 0}, mesh);
    return guid;
}

// The harness's world with a particle simulation and an extraction of its own, stepped in schedule order.
// The harness's one view sees the unit clip volume: x and y in [-1, 1], z in [0, 1].
struct ParticleScene
{
    ExtractionHarness h;
    AssetManager assets;
    std::shared_ptr<Particles::ParticleWorldState> state = std::make_shared<Particles::ParticleWorldState>();
    Particles::ParticleSimulationSystem simulation{state};
    Particles::ParticleExtraction extraction;

    // `pool` becomes the world's job system; null keeps every frame on the calling thread.
    bool Initialize(Rendering::IDevice* device, JobSystem::WorkStealingThreadPool* pool = nullptr)
    {
        state->Assets = &assets;
        extraction.SetSimulationState(state);
        return h.Initialize(device, true, pool);
    }

    GUID Stack(const std::string& json)
    {
        const GUID guid = GUID::Generate();
        auto asset = std::make_shared<Particles::ParticleStackAsset>(guid, "test.particlestack");
        EXPECT_TRUE(asset->LoadFromData(std::vector<uint8>(json.begin(), json.end()))) << json;
        assets.RegisterLoadedAsset(guid, asset);
        return guid;
    }

    ECS::Entity Spawn(const GUID& stack, const Mathematics::Vector3& position, float scale = 1.0f,
                      bool localSpace = false, const ParticleRenderer& renderer = ParticleRenderer{},
                      uint32 amount = ParticleEmitter3D{}.Amount)
    {
        ECS::Entity entity = h.world->Create();
        entity.Set(Transform::FromTRS(Mathematics::WorldPosition{position.x, position.y, position.z},
                                      Mathematics::Quaternion{}, Mathematics::Vector3{scale, scale, scale}));
        ParticleEmitter3D emitter{};
        emitter.Stack.Set(stack);
        emitter.LocalSpace = localSpace;
        emitter.Amount = amount;
        entity.Set(emitter);
        entity.Set(renderer);
        return entity;
    }

    // Sets the Simulation Speed of `emitter`; 0 holds its particles where they are.
    void SetSimulationSpeed(ECS::Entity emitter, float speed)
    {
        ParticleEmitter3D settings = *h.world->GetComponent<ParticleEmitter3D>(emitter.GetHandle());
        settings.SimulationSpeed = speed;
        emitter.Set(settings);
    }

    // The part of a frame before the extraction.
    void Simulate()
    {
        h.rs.BeginWorldDrawFrame();
        h.world->ProcessCommands();
        h.hierarchy.Update(*h.world, kDt);
        simulation.Update(*h.world, kDt);
    }

    // The extraction and the end of the frame.
    void Extract()
    {
        extraction.Extract(*h.world, h.worldId, &h.rs, kDt);
        h.world->SwapComponentDirtyFeed();
    }

    void Step()
    {
        Simulate();
        Extract();
    }

    // What frames of the simulation and the extraction cost: their heap requests on this thread, and the resolve
    // lookups of the extraction.
    struct FramesCost
    {
        uint64_t Requests = 0;
        uint32 Lookups = 0;
    };

    FramesCost Run(int frames)
    {
        FramesCost cost;
        for (int frame = 0; frame < frames; ++frame)
        {
            h.rs.BeginWorldDrawFrame();
            h.world->ProcessCommands();
            h.hierarchy.Update(*h.world, kDt);
            {
                const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
                simulation.Update(*h.world, kDt);
                extraction.Extract(*h.world, h.worldId, &h.rs, kDt);
                cost.Requests += scope.Count();
            }
            h.world->SwapComponentDirtyFeed();
            cost.Lookups += extraction.Stats().ResolveLookups;
        }
        return cost;
    }

    // Runs `frames` frames, gives the particle materials a stand-in pipeline, and runs one more frame that draws. The
    // frames after it count no release of a scratch block that an earlier test left.
    void Warm(int frames = 4)
    {
        Memory::Testing::SettleThreadScratch();
        for (int frame = 0; frame < frames; ++frame)
            Step();
        StandInParticlePipelines(h);
        Step();
    }
};

} // namespace GameEngine::Testing::ExtractionFastPath
