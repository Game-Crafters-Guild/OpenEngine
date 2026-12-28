#include "Engine/Rendering/PrepassTestedHeadSet.h"

#include "Engine/Rendering/DepthDrawRecorder.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{
namespace
{
bool SameKey(const WorldDrawBuilder::BatchKey& a, const WorldDrawBuilder::BatchKey& b)
{
    return a.material == b.material && a.mesh == b.mesh && a.materialIndex == b.materialIndex &&
           a.meshIndex == b.meshIndex;
}
} // namespace

bool PrepassTestedHeadSet::MatchesLastDecision(std::span<const WorldDrawBuilder::BatchKey> keys,
                                               const PrepassTestedHeadInputs& inputs) const
{
    return m_HasDecision && inputs == m_Inputs &&
           std::equal(keys.begin(), keys.end(), m_Keys.begin(), m_Keys.end(), SameKey);
}

std::span<const uint64_t> PrepassTestedHeadSet::Resolve(std::span<const WorldDrawBuilder::BatchKey> keys,
                                                        const PrepassTestedHeadInputs& inputs,
                                                        const Rendering::MeshGPURegistry& meshes,
                                                        PipelineVariantCache& variants)
{
    if (MatchesLastDecision(keys, inputs))
        return m_Heads;
    // Grows only when the view has more keys than at any decision before.
    m_Heads.resize(keys.size());
    const size_t written = MaskHeadsTestingPrepassCoverage(keys, inputs.Source, meshes, variants, inputs.PrepassFormats,
                                                           inputs.Winding, m_Heads)
                               .size();
    m_Heads.resize(written);
    m_Keys.assign(keys.begin(), keys.end());
    m_Inputs = inputs;
    m_HasDecision = true;
    return m_Heads;
}

} // namespace GameEngine::Engine::Renderer
