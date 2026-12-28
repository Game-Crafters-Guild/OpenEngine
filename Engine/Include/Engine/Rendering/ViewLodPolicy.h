#pragma once

#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"

#include <cstdint>

namespace GameEngine
{
namespace Rendering
{
struct CameraData;
struct GPUMesh;
}

namespace Engine::Renderer
{

/// The level budgets of one view: the screen-space-error factors (2 * budgetPx / viewportHeight)
/// of the default and the tight (skinned and character) class, and the density budget in triangles
/// per pixel of the projected bounding disc, scaled by the view's pixel budget.
struct ViewSseScales
{
    float Default = 0.0f;
    float Tight = 0.0f;
    float DensityBudget = 0.0f; // 0 is off
};

/// The level-of-detail rules of the scatter's slices and the knobs they read (GLSL side:
/// Includes/lod_select.glsl). Camera slices take every knob; shadow slices take the shadow bias.
/// Setters clamp to the LodProjectSettings ranges, so the page and the debug port write one value.
class ViewLodPolicy
{
  public:
    /// The log2 bias every mesh selects with. Positive keeps detail longer, negative coarsens
    /// sooner. It also scales the size the size cull compares.
    void SetGlobalBias(float biasLog2);
    float GetGlobalBias() const { return m_GlobalBias; }

    /// The coverage scale shadow casters select with, relative to the camera. 1 keeps the camera's
    /// level, which keeps self-shadowing consistent; 0.5 selects as if each caster were half its size.
    void SetShadowCasterDetail(float scale);
    float GetShadowCasterDetail() const { return m_ShadowCasterDetail; }

    /// Camera slices drop an instance whose biased bounding sphere is narrower than this many
    /// render-target pixels. 0 is off. Shadow slices never cull by size: a small caster can cast
    /// a large shadow.
    void SetSizeCullPx(float px);
    float GetSizeCullPx() const { return m_SizeCullPx; }

    /// Dithered crossfade duration in seconds; 0 is off. Camera slices only: a dithered caster
    /// punches holes in its shadow map. Both raster passes draw the fading pair, so the prepass
    /// writes depth for exactly the fragments the color pass keeps.
    void SetCrossfadeDuration(float seconds);
    float GetCrossfadeDuration() const { return m_CrossfadeDuration; }

    /// The dwell band as a fraction of the switch coverage; 0 is off. Gaining detail needs the
    /// coverage to clear a threshold by (1 + band); holding or losing it needs only the threshold.
    /// A non-zero band makes selection depend on the previous frame.
    void SetHysteresisBand(float band);
    float GetHysteresisBand() const { return m_HysteresisBand; }

    /// The density budget in triangles per pixel of the projected bounding disc; 0 is off. Far cascades
    /// also apply it per shadow texel. EffectiveDensityBudget scales it by the pixel budget, so one
    /// detail dial moves both.
    void SetDensityBudget(float trianglesPerPixel);
    float GetDensityBudget() const { return m_DensityBudget; }

    /// The density budget a view with this pixel budget spends: the budget times
    /// kDefaultLodErrorBudgetPx / budgetPx. A pixel budget of 0 or less keeps detail, so it turns
    /// the density budget off too.
    float EffectiveDensityBudget(float budgetPx) const;

    /// The scales of a view `viewportHeightPx` tall that spends `budgetPx`, and `skinnedBudgetScale` times it on the
    /// tight class. The density budget is 0 under the selection mode Off, which draws LOD0 everywhere.
    ViewSseScales SseScales(Rendering::LodSelectionMode mode, uint32_t viewportHeightPx, float budgetPx,
                            float skinnedBudgetScale) const;

    /// How strictly an impostor must match its mesh: the preset sets the largest size at which a far model may draw
    /// its impostor (FarFormTable). It changes no bake and never moves the size above the density budget's.
    void SetFarMatchPreset(FarMatchPreset preset) { m_FarMatchPreset = preset; }
    FarMatchPreset GetFarMatchPreset() const { return m_FarMatchPreset; }

    /// The log2 bias of every shadow slice: the global bias plus log2 of the caster detail.
    /// The cascade cache and the point-shadow atlas key on this value.
    float ShadowLodBias() const;

    /// The parameters of a camera slice. `viewportHeightPx` converts the size cull, the density budget and a far
    /// form's match size to coverage; 0 (no world pass yet) turns the cull and the far form off and converts the
    /// budget at kLodSseFallbackViewportH. `dwellBand` is false for views with no history (reflections, probes).
    Rendering::GPUDrawStreamBuilder::ViewLODParams CameraSlice(const Rendering::CameraData& camera,
                                                               uint32_t forceLevel, ViewSseScales sse,
                                                               uint32_t viewportHeightPx,
                                                               bool dwellBand) const;

    /// The parameters of a shadow slice: the camera's level and density budget, per texel from cascade 1 up.
    /// `casterTexelWorldSize` is a cascade's texel in meters, 0 for spot or area. A cascade draws a far model's far
    /// form where the density budget picks it and its far sphere's radius is at most its match radius in those texels.
    Rendering::GPUDrawStreamBuilder::ViewLODParams ShadowSlice(const Rendering::CameraData& camera,
                                                               uint32_t forceLevel, ViewSseScales sse,
                                                               uint32_t viewportHeightPx, uint8_t cascadeIndex,
                                                               float casterTexelWorldSize) const;

    /// True when a directional cascade may draw a far model as its far form: off the compatibility profile, where
    /// the far quad writes no depth. A far row casts only where this holds.
    static bool CascadesDrawFarForms();

    /// The pixel factor of the density budget: 2 / (viewportHeight * sqrt(budget)), the coverage one
    /// sqrt(triangles / pi) needs. 0 when the budget is 0. The cascade cache keys on this value.
    static float DensityToCoverage(uint32_t viewportHeightPx, float densityBudget);

    /// The budget edge of the far decision (lod_select.glsl, ge_FarDecision) in pixels of radius, at an LOD bias of
    /// 0: a far form whose density term is `densityTerm` is below it under the density budget `densityBudget`. The
    /// same for every viewport height. 0 when the budget is 0: the model never draws its far form.
    static float FarBudgetEdgeRadiusPx(float densityTerm, float densityBudget);

    /// The texel factor of the density budget for cascade `cascadeIndex`: texel / sqrt(budget).
    /// Cascade 0 keeps the camera's level, so it returns 0, as do a budget or a texel of 0.
    /// The cascade cache keys on this value.
    static float CascadeDensityToRadius(uint8_t cascadeIndex, float texelWorldSize, float densityBudget);

    /// The coverage terms of `camera`'s projection, one definition for a perspective and an
    /// orthographic camera (Rendering::LodProjection). An editor 2D view (cameraPos.w == 1) gets
    /// ScaleY 0, so it selects LOD0.
    static Rendering::LodProjection Projection(const Rendering::CameraData& camera);

    /// The level that the scatter's scan (lod_select.glsl, ge_ScanLOD, run here as C++) picks for `row` in a camera
    /// slice `viewportHeightPx` tall with the budgets `sse`, where the row's bounding sphere spans `radiusPx` pixels
    /// of radius, at a bias of 0.
    static uint32_t LevelAtRadius(const Rendering::GPUMesh& row, float radiusPx, uint32_t viewportHeightPx,
                                  ViewSseScales sse);

    /// The size at which `level` (1 or more) of `row` starts in a camera slice `viewportHeightPx` (above 0) tall, at
    /// the global bias: the diameter in pixels of LOD0's bounding sphere under which LevelAtRadius picks that level
    /// or a coarser one. 0 for a level that no size selects.
    float LevelStartDiameterPx(const Rendering::GPUMesh& row, uint32_t level, uint32_t viewportHeightPx,
                               ViewSseScales sse) const;

    /// Moves a cascade slice to the eye and the projection its cascade froze at its last refit, so a
    /// retained cascade and a fresh render select the same levels. The frozen eye is relative to the
    /// origin of `originSector`, the sector it was captured in; the scatter composes the instance
    /// centers there.
    static void UseFrozenCascadeEye(Rendering::GPUDrawStreamBuilder::ViewLODParams& params,
                                    const Mathematics::Vector3& eye, const Mathematics::Vector3Int& originSector,
                                    const Rendering::LodProjection& projection);

  private:
    float m_GlobalBias = Rendering::LodProjectSettings::kDefaultLodGlobalBias;
    float m_ShadowCasterDetail = Rendering::LodProjectSettings::kDefaultShadowCasterDetail;
    float m_SizeCullPx = Rendering::LodProjectSettings::kDefaultLodSizeCullPx;
    float m_DensityBudget = Rendering::LodProjectSettings::kDefaultLodDensityBudget;
    float m_CrossfadeDuration = Rendering::LodProjectSettings::kDefaultCrossfadeDuration;
    float m_HysteresisBand = Rendering::LodProjectSettings::kDefaultHysteresisBand;
    FarMatchPreset m_FarMatchPreset = FarMatchPreset::Default;
};

} // namespace Engine::Renderer
} // namespace GameEngine
