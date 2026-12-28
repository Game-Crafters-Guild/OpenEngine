#include "Engine/Rendering/ViewLodPolicy.h"

#include "Engine/Rendering/PropCoverageFloor.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/LodSelectConstants.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

// The level scan of lod_select.glsl, as C++. The block uses only scalar GLSL built-ins, and the standard library's
// min, max, sqrt and exp2 have their semantics in float.
namespace GameEngine::Engine::Renderer::LevelScanShader
{
using uint = std::uint32_t;
using std::exp2;
using std::max;
using std::min;
using std::sqrt;

// The scan over one mesh row: the block's two reads of its row are members, and the mesh index is unused.
struct RowScan
{
    const Rendering::GPUMesh& Row;
#include "LevelScanExtracted.h"
};

float RowScan::ge_LodSlotThreshold(uint, uint level)
{
    return Row.lodThreshold[level];
}

// The indices one level draws. A level with no range draws LOD0's range, as in draw_command_scatter.comp.
uint RowScan::ge_LodIndexCount(uint, uint level)
{
    const uint indexCount = Row.lodIndexCount[level];
    return indexCount != 0u ? indexCount : Row.indexCount;
}
} // namespace GameEngine::Engine::Renderer::LevelScanShader

namespace GameEngine::Engine::Renderer
{
namespace
{
using Rendering::LodProjectSettings;
using ViewLODParams = Rendering::GPUDrawStreamBuilder::ViewLODParams;

// A value outside the persisted range clamps to it; a NaN or an infinity takes the default.
float ClampKnob(float value, float minValue, float maxValue, float fallback)
{
    return std::isfinite(value) ? std::clamp(value, minValue, maxValue) : fallback;
}

// The coverage of a radius of 1 px in a raster `viewportHeightPx` tall: NDC spans 2 over the height. A height of
// 0 (no world pass yet) gives 0, which turns the far form off.
float PixelRadiusToCoverage(uint32_t viewportHeightPx)
{
    constexpr float kNdcHeight = 2.0f;
    return viewportHeightPx != 0u ? kNdcHeight / static_cast<float>(viewportHeightPx) : 0.0f;
}

// The selection inputs every slice of a view shares.
ViewLODParams ViewSlice(const Rendering::CameraData& camera, float biasLog2, uint32_t forceLevel,
                        ViewSseScales sse)
{
    ViewLODParams params{};
    params.cameraPos = CameraEyeRelativeToOrigin(camera);
    params.originSector = CameraRenderOriginSector(camera);
    params.projection = ViewLodPolicy::Projection(camera);
    params.lodBiasGlobal = biasLog2;
    params.forceLod = forceLevel;
    params.sseThresholdToCoverage = sse.Default;
    params.sseThresholdToCoverageTight = sse.Tight;
    return params;
}
} // namespace

Rendering::LodProjection ViewLodPolicy::Projection(const Rendering::CameraData& camera)
{
    Rendering::LodProjection projection;
    if (camera.cameraPos.w == 1.0f)
        return projection;
    projection.ScaleY = std::abs(camera.proj[1][1]);
    projection.ClipWPerDistance = std::abs(camera.proj[2][3]);
    projection.ClipWConstant = std::abs(camera.proj[3][3]);
    return projection;
}

uint32_t ViewLodPolicy::LevelAtRadius(const Rendering::GPUMesh& row, float radiusPx, uint32_t viewportHeightPx,
                                      ViewSseScales sse)
{
    // ge_SelectLOD: one level draws LOD0; a camera slice has no texel need, so the density factor is the pixel one.
    if (row.lodCount <= 1u)
        return 0u;
    const float sliceCoverage = radiusPx * PixelRadiusToCoverage(viewportHeightPx);
    LevelScanShader::RowScan scan{row};
    const float coverage = scan.ge_LodCoverage(sliceCoverage, row.lodCoverageScale, 0.0f);
    return scan.ge_ScanLOD(0u, row.lodCount, row.lodFlags, row.lodSseScaleCeil, coverage, sse.Default, sse.Tight,
                           DensityToCoverage(viewportHeightPx, sse.DensityBudget));
}

float ViewLodPolicy::LevelStartDiameterPx(const Rendering::GPUMesh& row, uint32_t level, uint32_t viewportHeightPx,
                                          ViewSseScales sse) const
{
    if (level >= row.lodCount)
        return 0.0f;
    // The scan picks a finer level at a larger radius, so a bisection finds the edge: `starts` picks `level` or a
    // coarser one and `finer` does not. 2^24 px is above every switch point; 40 halvings reach float precision.
    constexpr float kMaxRadiusPx = 16777216.0f;
    constexpr int kHalvings = 40;
    float starts = 0.0f;
    float finer = kMaxRadiusPx;
    for (int halving = 0; halving < kHalvings; ++halving)
    {
        const float middle = 0.5f * (starts + finer);
        (LevelAtRadius(row, middle, viewportHeightPx, sse) >= level ? starts : finer) = middle;
    }
    return 2.0f * starts * row.lodCoverageScale / std::exp2(m_GlobalBias);
}

void ViewLodPolicy::SetGlobalBias(float biasLog2)
{
    m_GlobalBias = ClampKnob(biasLog2, LodProjectSettings::kMinLodGlobalBias,
                             LodProjectSettings::kMaxLodGlobalBias, LodProjectSettings::kDefaultLodGlobalBias);
}

void ViewLodPolicy::SetShadowCasterDetail(float scale)
{
    m_ShadowCasterDetail =
        ClampKnob(scale, LodProjectSettings::kMinShadowCasterDetail, LodProjectSettings::kMaxShadowCasterDetail,
                  LodProjectSettings::kDefaultShadowCasterDetail);
}

void ViewLodPolicy::SetSizeCullPx(float px)
{
    m_SizeCullPx = ClampKnob(px, LodProjectSettings::kMinLodSizeCullPx, LodProjectSettings::kMaxLodSizeCullPx,
                             LodProjectSettings::kDefaultLodSizeCullPx);
}

void ViewLodPolicy::SetDensityBudget(float trianglesPerPixel)
{
    m_DensityBudget = ClampKnob(trianglesPerPixel, LodProjectSettings::kMinLodDensityBudget,
                                LodProjectSettings::kMaxLodDensityBudget, LodProjectSettings::kDefaultLodDensityBudget);
}

float ViewLodPolicy::EffectiveDensityBudget(float budgetPx) const
{
    if (budgetPx <= 0.0f)
        return 0.0f;
    return m_DensityBudget * Rendering::kDefaultLodErrorBudgetPx / budgetPx;
}

ViewSseScales ViewLodPolicy::SseScales(Rendering::LodSelectionMode mode, uint32_t viewportHeightPx, float budgetPx,
                                       float skinnedBudgetScale) const
{
    ViewSseScales scales;
    scales.Default = Rendering::LodSseThresholdToCoverage(viewportHeightPx, budgetPx);
    scales.Tight = Rendering::LodSseThresholdToCoverage(viewportHeightPx, budgetPx * skinnedBudgetScale);
    // Mode Off draws LOD0 everywhere, so no budget may coarsen it.
    if (mode != Rendering::LodSelectionMode::Off)
        scales.DensityBudget = EffectiveDensityBudget(budgetPx);
    return scales;
}

float ViewLodPolicy::DensityToCoverage(uint32_t viewportHeightPx, float densityBudget)
{
    if (densityBudget <= 0.0f)
        return 0.0f;
    const uint32_t height = viewportHeightPx != 0u ? viewportHeightPx : Rendering::kLodSseFallbackViewportH;
    return 2.0f / (static_cast<float>(height) * std::sqrt(densityBudget));
}

float ViewLodPolicy::FarBudgetEdgeRadiusPx(float densityTerm, float densityBudget)
{
    // The edge in coverage is densityTerm x DensityToCoverage; a pixel of radius is PixelRadiusToCoverage. The
    // height cancels.
    const uint32_t height = Rendering::kLodSseFallbackViewportH;
    return densityTerm * DensityToCoverage(height, densityBudget) / PixelRadiusToCoverage(height);
}

float ViewLodPolicy::CascadeDensityToRadius(uint8_t cascadeIndex, float texelWorldSize, float densityBudget)
{
    if (cascadeIndex == 0u || texelWorldSize <= 0.0f || densityBudget <= 0.0f)
        return 0.0f;
    return texelWorldSize / std::sqrt(densityBudget);
}

void ViewLodPolicy::SetCrossfadeDuration(float seconds)
{
    m_CrossfadeDuration =
        ClampKnob(seconds, LodProjectSettings::kMinCrossfadeDuration, LodProjectSettings::kMaxCrossfadeDuration,
                  LodProjectSettings::kMinCrossfadeDuration);
}

void ViewLodPolicy::SetHysteresisBand(float band)
{
    m_HysteresisBand = ClampKnob(band, LodProjectSettings::kMinHysteresisBand,
                                 LodProjectSettings::kMaxHysteresisBand, LodProjectSettings::kMinHysteresisBand);
}

float ViewLodPolicy::ShadowLodBias() const
{
    // log2(1) is exactly 0, so the default caster detail leaves the global bias unchanged.
    return m_GlobalBias + std::log2(m_ShadowCasterDetail);
}

ViewLODParams ViewLodPolicy::CameraSlice(const Rendering::CameraData& camera, uint32_t forceLevel,
                                         ViewSseScales sse, uint32_t viewportHeightPx, bool dwellBand) const
{
    ViewLODParams params = ViewSlice(camera, m_GlobalBias, forceLevel, sse);
    params.smallCullCoverage = Rendering::CoverageFloorNdc(m_SizeCullPx, static_cast<float>(viewportHeightPx));
    params.densityToCoverage = DensityToCoverage(viewportHeightPx, sse.DensityBudget);
    params.pixelsToCoverage = PixelRadiusToCoverage(viewportHeightPx);
    params.crossfadeDuration = m_CrossfadeDuration;
    params.lodHysteresisBand = dwellBand ? m_HysteresisBand : 0.0f;
    return params;
}

ViewLODParams ViewLodPolicy::ShadowSlice(const Rendering::CameraData& camera, uint32_t forceLevel,
                                         ViewSseScales sse, uint32_t viewportHeightPx, uint8_t cascadeIndex,
                                         float casterTexelWorldSize) const
{
    ViewLODParams params = ViewSlice(camera, ShadowLodBias(), forceLevel, sse);
    params.densityToCoverage = DensityToCoverage(viewportHeightPx, sse.DensityBudget);
    params.densityToRadius = CascadeDensityToRadius(cascadeIndex, casterTexelWorldSize, sse.DensityBudget);
    if (casterTexelWorldSize > 0.0f && CascadesDrawFarForms())
        params.farTexelWorldSize = casterTexelWorldSize;
    return params;
}

bool ViewLodPolicy::CascadesDrawFarForms()
{
    return !Rendering::IsCompatShaderProfile();
}

void ViewLodPolicy::UseFrozenCascadeEye(ViewLODParams& params, const Mathematics::Vector3& eye,
                                        const Mathematics::Vector3Int& originSector,
                                        const Rendering::LodProjection& projection)
{
    params.cameraPos = eye;
    params.originSector = originSector;
    params.projection = projection;
}

} // namespace GameEngine::Engine::Renderer
