#pragma once

// What the tests of the particle simulation system share: stack documents in their JSON form and a fixture that
// adds emitters running them to a world, over an asset manager of the test's own.

#include "Assets/AssetManager.h"
#include "Components/Rendering/Particles.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/Systems/ParticleSimulationSystem.h"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace GameEngine::Testing
{
using Components::ParticleEmitter3D;
using Components::ParticlePlayback;
using Components::WorldTransform;

// A stack document around the processors of its first phase, in the JSON authoring form.
inline std::string StackJson(float lifetime, const std::string& processors)
{
    return R"({"version":1,"entryPhase":1,"lifetime":)" + std::to_string(lifetime) +
           R"(,"phases":[{"id":1,"label":"Spawn","processors":[)" + processors + "]}]}";
}

inline std::string Burst(uint32 count)
{
    return R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":)" + std::to_string(count) + "}}";
}

inline std::vector<uint8> Bytes(const std::string& text)
{
    return {text.begin(), text.end()};
}

// An event processor that spawns `count` particles in the emitter of sub-emitter slot 1 at each birth.
inline std::string SpawnInChild(uint32 count)
{
    return R"(,{"type":"event","id":3,"stage":"event","parameters":{"trigger":"birth","action":"emit","subEmitter":"subEmitter1","count":)" +
           std::to_string(count) + "}}";
}

// What `system` keeps for the emitter `entity`.
inline const Particles::ParticleEmitterState& Emitter(const Particles::ParticleSimulationSystem& system,
                                                      ECS::EntityHandle entity)
{
    const auto* state = system.State()->Emitters.Find(entity);
    if (!state)
        throw std::out_of_range("no emitter state for entity " + entity.ToString());
    return **state;
}

// Resolves the stacks of a test's emitters from the documents that the test adds.
class ParticleSimulationSystemTest : public testing::Test
{
  protected:
    AssetManager Assets;

    // Particle state that resolves stacks through the test's asset manager.
    std::shared_ptr<Particles::ParticleWorldState> NewState()
    {
        auto state = std::make_shared<Particles::ParticleWorldState>();
        state->Assets = &Assets;
        return state;
    }

    // A loaded stack asset read from `json`.
    std::shared_ptr<Particles::ParticleStackAsset> AddStackAsset(const std::string& json)
    {
        const GUID guid = GUID::Generate();
        auto asset = std::make_shared<Particles::ParticleStackAsset>(guid, "test.particlestack");
        EXPECT_TRUE(asset->LoadFromData(Bytes(json)))
            << (asset->Diagnostics().empty() ? json : asset->Diagnostics().front().Message);
        Assets.RegisterLoadedAsset(guid, asset);
        return asset;
    }

    GUID AddStack(const std::string& json) { return AddStackAsset(json)->GetGUID(); }

    // Particle state that resolves stacks through `assets` rather than the test's asset manager.
    static std::shared_ptr<Particles::ParticleWorldState> StateOver(AssetManager& assets)
    {
        auto state = std::make_shared<Particles::ParticleWorldState>();
        state->Assets = &assets;
        return state;
    }

    // An emitter running the stack asset `stack`.
    static ECS::EntityHandle AddEmitterOf(ECS::World& world, const GUID& stack)
    {
        const auto entity = world.CreateEntity();
        ParticleEmitter3D emitter;
        emitter.Stack.Set(stack);
        emitter.Amount = 64;
        world.AddComponentImmediate(entity, emitter);
        world.AddComponentImmediate(entity, WorldTransform{});
        return entity;
    }

    // An emitter bursting `count` particles once, with a fixed seed.
    ECS::EntityHandle AddEmitter(ECS::World& world, uint32 count = 12, float lifetime = 1.0f,
                                 const std::string& extraProcessors = {})
    {
        const auto entity = world.CreateEntity();
        ParticleEmitter3D emitter;
        emitter.Stack.Set(AddStack(StackJson(lifetime, Burst(count) + extraProcessors)));
        emitter.Amount = count;
        emitter.Seed = 17;
        world.AddComponentImmediate(entity, emitter);
        world.AddComponentImmediate(entity, WorldTransform{});
        world.AddComponentImmediate(entity, ParticlePlayback{});
        return entity;
    }

    // An emitter that emits only what spawn rules send it, in sub-emitter slot 1 of `parent`.
    ECS::EntityHandle AddChild(ECS::World& world, ECS::EntityHandle parent)
    {
        const auto child = world.CreateEntity();
        ParticleEmitter3D emitter;
        emitter.Stack.Set(AddStack(StackJson(1.0f, "")));
        emitter.Amount = 8;
        emitter.Seed = 5;
        world.AddComponentImmediate(child, emitter);
        world.AddComponentImmediate(child, WorldTransform{});
        world.AddComponentImmediate(child, ParticlePlayback{});
        world.GetComponentForWrite<ParticleEmitter3D>(parent)->SubEmitters[0].Emitter = child;
        return child;
    }
};

} // namespace GameEngine::Testing
