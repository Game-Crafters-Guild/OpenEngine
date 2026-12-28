// PrepassTestedHeadSet: the Mask heads of one view whose colour draw tests Equal against the camera prepass's
// depth, kept across frames so that a declare whose inputs did not change decides nothing.

#pragma once

#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class PipelineVariantCache;

// What the decision (MaskHeadsTestingPrepassCoverage) reads beside the view's batch keys, and the epochs that move
// when its answer for an unchanged key can change.
struct PrepassTestedHeadInputs
{
    ReliefDepthSource Source = ReliefDepthSource::NoPrepass;
    Rendering::PipelineFormatKey PrepassFormats{};
    Rendering::FrontFace Winding = Rendering::FrontFace::CounterClockwise;
    // MaterialSystem::PipelineReadinessEpoch: a variant published, or a pipeline build that a draw waited for landed.
    uint64_t PipelineReadinessEpoch = 0;
    // PipelineCache::GetCacheEpoch: a built pipeline left the device's cache.
    uint64_t PipelineCacheEpoch = 0;
    // MaterialSystem::MaterialDefinitionEpoch: a material registered, changed its render state or recompiled.
    uint64_t MaterialDefinitionEpoch = 0;
    // MaterialSystem::DrawnStateGeneration: a material index was freed, so a head can name another material.
    uint64_t DrawnStateGeneration = 0;
    // MeshGPURegistry::GetContentRevision: a mesh was registered, removed or rebuilt, or got its first material from its
    // model. Residency changes only inside a registration, so a mesh that becomes drawable moves it too.
    uint64_t MeshContentRevision = 0;

    bool operator==(const PrepassTestedHeadInputs&) const = default;
};

// One view's set (ViewRegistry::PerViewResources). A warm frame compares the keys and the inputs with those of the
// last decision and makes no registry or variant-cache lookup and no heap request. Declaration thread.
class PrepassTestedHeadSet
{
  public:
    // The sorted ids (MaskHeadId) of the heads in `keys` that test Equal. Decides them again only when `keys` or
    // `inputs` differ from the last decision. The span is valid until the next call.
    std::span<const uint64_t> Resolve(std::span<const WorldDrawBuilder::BatchKey> keys,
                                      const PrepassTestedHeadInputs& inputs, const Rendering::MeshGPURegistry& meshes,
                                      PipelineVariantCache& variants);

  private:
    friend struct PrepassTestedHeadSetTestAccess;

    bool MatchesLastDecision(std::span<const WorldDrawBuilder::BatchKey> keys,
                             const PrepassTestedHeadInputs& inputs) const;

    std::vector<WorldDrawBuilder::BatchKey> m_Keys;
    std::vector<uint64_t> m_Heads;
    PrepassTestedHeadInputs m_Inputs{};
    bool m_HasDecision = false;
};

} // namespace GameEngine::Engine::Renderer
