#include "FarMatchCapture.h"

#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/StickyGeometryBinder.h"
#include "FarMatchMeasures.h"
#include "Mathematics/Angle.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/CommandList.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Engine::Renderer
{

namespace
{

// The near and far planes of the check's camera, in sphere radii from the sphere's center.
constexpr float kDepthMarginRadii = 1.5f;
// The targets that one pass may hold, in bytes.
constexpr uint64 kPassTargetBytes = 32ull << 20;
// Bytes per sample of a capture pass: RGBA8 color, RGBA16F normal and depth, RGBA8 surface, D32 depth.
constexpr uint64 kSampleBytes = 4u + 8u + 4u + 4u;

// True when `value` of `direction` is lower than the kept `lowest` of `lowestDirection`, or equal at a lower direction.
bool IsLowerAt(float value, uint32 direction, float lowest, uint32 lowestDirection)
{
    return value < lowest || (value == lowest && direction < lowestDirection);
}

// True when `value` of `direction` has a larger magnitude than the kept `largest` of `largestDirection`, or an equal
// magnitude at a lower direction.
bool IsLargerAt(float value, uint32 direction, float largest, uint32 largestDirection)
{
    const float magnitude = std::fabs(value);
    const float largestMagnitude = std::fabs(largest);
    return magnitude > largestMagnitude || (magnitude == largestMagnitude && direction < largestDirection);
}

} // namespace

Vector<float> FarMatchLadder(float switchSizePx, const FarMatchLadderSpec& ladder)
{
    Vector<float> sizes;
    if (!(switchSizePx > 0.0f) || ladder.StepsPerOctave == 0u)
        return sizes;
    for (int32 step = ladder.TopStep;; --step)
    {
        const float size = switchSizePx * std::exp2(static_cast<float>(step) / static_cast<float>(ladder.StepsPerOctave));
        if (size < ladder.FloorPx || sizes.size() == kFarMatchMaxSizes)
            break;
        if (size <= kFarMatchViewHeightPx)
            sizes.push_back(size);
    }
    return sizes;
}

FarMatchView MakeFarMatchView(float sphereRadius, uint32 sizePx)
{
    const float tanHalfReference = std::tan(0.5f * Mathematics::ToRadians(kFarMatchViewFovDegrees));
    FarMatchView view;
    view.SizePx = sizePx;
    view.Tile = sizePx * kFarCaptureSupersample;
    view.Distance = sphereRadius * kFarMatchViewHeightPx / (static_cast<float>(sizePx) * tanHalfReference);
    const float tanHalfTile = static_cast<float>(sizePx) * tanHalfReference / kFarMatchViewHeightPx;
    view.NearPlane = view.Distance - kDepthMarginRadii * sphereRadius;
    view.FarPlane = view.Distance + kDepthMarginRadii * sphereRadius;
    view.Camera.view = Mathematics::Matrix4x4::Identity();
    view.Camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(2.0f * std::atan(tanHalfTile), 1.0f, view.NearPlane,
                                                                  view.FarPlane);
    view.Camera.viewProj = view.Camera.proj;
    SetCameraEye(view.Camera, Mathematics::WorldPosition::FromVector3(Mathematics::Vector3(0.0f, 0.0f, 0.0f)));
    return view;
}

Mathematics::Matrix4x4 FarMatchModelMatrix(const FarFrameAxes& axes, const FarFormLayout& layout, float distance)
{
    Mathematics::Matrix4x4 basis = Mathematics::Matrix4x4::Identity();
    basis[0] = {axes.Right.x, axes.Up.x, axes.Forward.x, 0.0f};
    basis[1] = {axes.Right.y, axes.Up.y, axes.Forward.y, 0.0f};
    basis[2] = {axes.Right.z, axes.Up.z, axes.Forward.z, 0.0f};
    return Mathematics::MakeTranslation(Mathematics::Vector3(0.0f, 0.0f, distance)) * basis *
           Mathematics::MakeTranslation(layout.SphereCenter * -1.0f);
}

uint32 FarMatchDirectionsPerPass(uint32 tile)
{
    const uint64 perDirection = 2ull * tile * tile * kSampleBytes;
    return static_cast<uint32>(std::max<uint64>(1u, kPassTargetBytes / std::max<uint64>(1u, perDirection)));
}

void RecordFarMatchTiles(RenderServices& services, Rendering::ViewId viewId, Rendering::RenderGraph::RGContext& ctx,
                         ResolvedPassResources resources, std::span<const FarMatchPart> reference,
                         std::span<const FarMatchPart> candidate, std::span<const Mathematics::Matrix4x4> models,
                         uint32 tile, std::atomic<bool>& failed)
{
    if (!ctx.Cmd)
    {
        failed.store(true);
        return;
    }
    MaterialSystem& materials = services.Materials();
    PassBindingContext pass = materials.Binder().BeginPass(*ctx.Cmd, viewId, ctx,
                                                           Rendering::MaterialKeyword::SurfaceCapture,
                                                           std::move(resources), 0);
    StickyGeometryBinder geometry(*ctx.Cmd);
    for (uint32 index = 0; index < models.size(); ++index)
        for (uint32 row = 0; row < 2u; ++row)
        {
            ctx.Cmd->SetViewport(static_cast<float>(index * tile), static_cast<float>(row * tile),
                                 static_cast<float>(tile), static_cast<float>(tile));
            ctx.Cmd->SetScissor(index * tile, row * tile, tile, tile);
            for (const FarMatchPart& part : row == 0u ? reference : candidate)
                if (!RecordFarCaptureDraw(services, pass, geometry, ctx, *part.DrawMaterial, *part.Entry, part.Bindings,
                                          part.Range, models[index] * part.Node, part.Winding))
                    failed.store(true);
        }
    materials.Binder().EndPass(pass);
}

bool FoldFarMatchScore(FarMatchSizeRecord& size, const FarMatchScore& score, uint32 direction)
{
    if (score.ReferenceCovered < kFarMatchScoredTexels && score.CandidateCovered < kFarMatchScoredTexels)
    {
        ++size.Unscored;
        return false;
    }
    if (IsLowerAt(score.TolerantOverlap, direction, size.TolerantOverlap, size.TolerantOverlapDirection))
    {
        size.TolerantOverlap = score.TolerantOverlap;
        size.TolerantOverlapDirection = direction;
    }
    if (IsLowerAt(score.Overlap, direction, size.Overlap, size.OverlapDirection))
    {
        size.Overlap = score.Overlap;
        size.OverlapDirection = direction;
    }
    const float luminance = score.LuminanceDifference();
    if (IsLargerAt(luminance, direction, size.Luminance, size.LuminanceDirection))
    {
        size.Luminance = luminance;
        size.LuminanceDirection = direction;
    }
    const float density = score.Density();
    if (IsLargerAt(density, direction, size.Density, size.DensityDirection))
    {
        size.Density = density;
        size.DensityDirection = direction;
    }
    if (IsLowerAt(score.ThinPartsKept, direction, size.ThinPartsKept, size.ThinPartsKeptDirection))
    {
        size.ThinPartsKept = score.ThinPartsKept;
        size.ThinPartsKeptDirection = direction;
    }
    return true;
}

void FoldFarMatchNormalResponse(FarMatchRecord& record, float response, uint32 direction)
{
    if (!IsLargerAt(response, direction, record.NormalResponse, record.NormalResponseDirection))
        return;
    record.NormalResponse = response;
    record.NormalResponseDirection = direction;
}

} // namespace GameEngine::Engine::Renderer
