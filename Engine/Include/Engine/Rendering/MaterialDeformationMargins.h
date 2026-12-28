/**
 * @file MaterialDeformationMargins.h
 * @brief The culling margin per material: how far its vertex modifier can move a vertex.
 *
 * The GPU culling kernels (frustum_culling.comp, hzb_culling.comp) read one
 * float per materialIndex and test a deforming instance's sphere with radius
 * R + margin x largest axis scale before the per-view cull margin. The margin is
 * in local meters: the modifier's @deformationEnvelope (ShaderDeformationEnvelope.h)
 * times the magnitude of its scaledBy property. It is zero when the material does
 * not deform, when the modifier declares nothing, when the declaration was
 * refused and when the scaled value is not finite; zero culls on the mesh
 * bounds alone. The scatter's level selection never reads it.
 */
#pragma once

#include "AssetCore/GUID.h"
#include "Engine/Rendering/MaterialRegistryStamp.h"
#include "Types/FlatMap.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Rendering
{
struct GPUInstance;
}

namespace GameEngine::Engine::Renderer
{

class Material;

/// The bounding radius plus the material's deformation margin and the row's pose reach
/// (Rendering::PoseReach), times the largest axis scale, as the culling kernels widen it
/// (cull_deformation_margin.glsl). With neither, the bounding radius. An empty span reads no margin.
float DeformedCullRadius(const Rendering::GPUInstance& instance, std::span<const float> deformationMargins);

struct DeformationMargin
{
    float Meters = 0.0f;
    // Why the margin is zero for a material that deforms, as the message that
    // states the fix. Empty when the margin is the declared one.
    std::string Problem;
};

/// The margin `mat` culls with right now, from its installed declaration and its
/// current property values.
DeformationMargin ResolveDeformationMargin(const Material& mat);

/// True when `mat` has a position-only vertex modifier whose usable declared
/// envelope resolves to exactly 0 m right now. Such a modifier promises not to
/// move a vertex, so the material can draw like a rigid one.
bool DeformationEnvelopeResolvesToZero(const Material& mat);

/// True when that verdict can change without a re-registration: a usable
/// declared envelope of more than 0 m scaled by a material property.
bool DeformationEnvelopeDependsOnProperty(const Material& mat);

/// The per-materialIndex margin array the culling kernels bind. Rebuilt when the
/// registry stamp moves (an index assignment, or any material's content
/// revision, which a declaration change and a scaledBy property edit both move),
/// so an idle frame reuses the last array. A material's problem is logged once,
/// and again only when it changes.
class MaterialDeformationMargins
{
  public:
    std::span<const float> Refresh(std::span<const Material* const> materialsByIndex,
                                   MaterialRegistryStamp stamp);
    // The array the last Refresh built, empty before the first. It never rebuilds.
    std::span<const float> LastRefreshed() const { return m_Margins; }
    // Moves when a Refresh changes a value of the array; a rebuild with equal values keeps it.
    uint64_t ValueRevision() const { return m_ValueRevision; }

  private:
    std::vector<float> m_Margins;
    MaterialRegistryStamp m_Stamp{};
    bool m_Built = false;
    uint64_t m_ValueRevision = 0;
    FlatMap<GUID, std::string> m_ReportedProblems;
};

} // namespace GameEngine::Engine::Renderer
