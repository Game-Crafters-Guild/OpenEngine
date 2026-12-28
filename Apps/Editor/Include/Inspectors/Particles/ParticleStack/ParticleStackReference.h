#pragma once

#include <memory>

namespace GameEngine
{
class AssetManager;
class GUID;
namespace Particles
{
struct CompiledParticleStack;
}
} // namespace GameEngine

namespace GameEngine::ParticleInspectors
{

/// What an emitter's stack reference resolves to, for the inspector to say.
enum class ParticleStackReference
{
    /// No reference: the emitter runs the default stack.
    Default,
    /// The stack asset is loaded.
    Loaded,
    /// No asset carries the GUID; the emitter emits nothing.
    Missing,
    /// The asset exists and is not loaded yet.
    Loading,
    /// The GUID names a loaded asset of another type; the emitter emits nothing.
    NotAStack,
};

/// Resolves `stack` against `assets`.
ParticleStackReference ResolveParticleStackReference(const AssetManager& assets, const GUID& stack);

/// The compiled stack that an emitter naming `stack` runs; null when it names none or its stack is not loaded.
std::shared_ptr<const Particles::CompiledParticleStack> FindRunningStack(const AssetManager& assets, const GUID& stack);

} // namespace GameEngine::ParticleInspectors
