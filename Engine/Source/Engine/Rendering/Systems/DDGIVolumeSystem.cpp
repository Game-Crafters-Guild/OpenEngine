#include "ECSModules/Rendering/Systems/DDGIVolumeSystem.h"

#include "Components/OneOfMany.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/Query.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"  // complete type for EnsureFeature<DDGIProbeFeature>'s make_unique
#include "Engine/Rendering/DDGIEligibleView.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"

#include <cmath>

namespace GameEngine { namespace Engine::Renderer {

namespace
{
// How far the camera may drift from a following volume's centre, as a fraction
// of the volume's half-extent, before the grid re-centres on it.
//
// The trade is between two costs that pull opposite ways: re-centring clears
// the whole field, and NOT re-centring lets the camera approach the volume's
// face, where probes are least reliable because half their trilinear
// neighbourhood is outside the grid. A quarter of the half-extent keeps the
// viewer inside the well-sampled interior while bounding re-centres to one per
// quarter-half-extent of travel.
constexpr float kRecentreFraction = 0.25f;
}  // namespace

DDGIVolumeDesc DDGIVolumeSystem::ResolveActiveVolume(ECS::World& world)
{
    Components::DDGIVolume comp{};
    Components::WorldTransform xform{};
    Components::OneOfMany active(world);

    world.Query<ECS::Read<Components::DDGIVolume>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::DDGIVolume& v,
                 const Components::WorldTransform& wt)
        {
            if (!active.Offer(entity))
                return;
            comp = v;
            xform = wt;
        });

    if (active.Count() > 1)
    {
        static bool warnedMultiple = false;
        if (!warnedMultiple)
        {
            LOG_WARNING("{}", Components::OneOfManyWarning(world, active, "DDGI Volume components are on"));
            warnedMultiple = true;
        }
    }

    DDGIVolumeDesc desc{};  // default: Enabled=false -> DDGIProbeFeature declares nothing
    if (!active.Entity().IsValid())
        return desc;

    // The center is the WorldTransform's translation column. Size comes from
    // the same transform's scale — the volume is a unit cube scaled by it
    // (DDGIVolume.h's convention, shared with PostProcessVolume). v1 ignores
    // rotation only: the box stays world-axis-aligned. ComputeVolumeHalfExtents
    // is the ONE derivation, also used by the editor gizmo so the drawn box is
    // the box that reaches the GPU.
    const Mathematics::Vector3 center = xform.GetPosition() - Mathematics::WorldPosition{};
    const Mathematics::Vector3 halfExtents = DDGIProbeFeature::ComputeVolumeHalfExtents(xform.ToMatrix4x4(center));

    desc.Enabled = true;
    desc.WorldId = world.GetWorldId();
    desc.GridMinWS = center - halfExtents;
    desc.GridSizeWS = halfExtents * 2.0f;
    desc.Fit = comp.Fit;
    desc.FollowRange = comp.FollowRange;
    desc.FollowHeightFraction = comp.FollowHeightFraction;
    desc.ProbePlacement = comp.ProbePlacement;
    desc.ClassifyStrength = comp.ClassifyStrength;
    desc.DebugView = comp.DebugView;
    desc.ProbesLongAxis = comp.Divisions;
    desc.RaysPerProbe = comp.RaysPerProbe;
    desc.Intensity = comp.Intensity;
    desc.BounceIntensity = comp.BounceIntensity;
    desc.SkyIntensity = comp.SkyIntensity;
    desc.RadianceClamp = comp.RadianceClamp;
    desc.JitterMode = comp.JitterMode;
    desc.Hysteresis = comp.Hysteresis;
    desc.FireflyClamp = comp.FireflyClamp;
    desc.ChangeThreshold = comp.ChangeThreshold;
    desc.SnapAmount = comp.SnapAmount;
    desc.NormalBiasScale = comp.NormalBiasScale;
    desc.ChebyshevStrength = comp.ChebyshevStrength;
    desc.DepthSharpness = comp.DepthSharpness;
    desc.DepthResolution = comp.DepthResolution;
    desc.FilterStrength = comp.FilterStrength;
    desc.FilterSmoothness = comp.FilterSmoothness;
    desc.ContinuousSolve = comp.ContinuousSolve;
    desc.ConvergedSolve = comp.ConvergedSolve;
    desc.EnableFineCascade = comp.Cascades == Components::DDGICascadeMode::Cascaded2;
    desc.FineCascadeExtentFraction = comp.FineCascadeExtentFraction;
    desc.EnableGlossy = comp.EnableGlossy;
    desc.ReflectionIntensity = comp.ReflectionIntensity;
    desc.GlossyResolveScale = comp.GlossyResolveScale;
    desc.GridMinCell = DDGIProbeFeature::ComputeGridMinCell(desc.GridMinWS, desc.GridSizeWS, desc.ProbesLongAxis);
    return desc;
}

void DDGIVolumeSystem::ApplyCameraFit(DDGIVolumeDesc& desc)
{
    if (!desc.Enabled || desc.Fit != Components::DDGIVolumeFit::FollowCamera)
    {
        // Dropping back to Manual must forget the followed centre, or
        // re-enabling FollowCamera later would resume from a stale one.
        m_Follow.Valid = false;
        return;
    }
    if (!m_RenderServices)
        return;

    // The authored box, captured before it is replaced. It is the fallback
    // centre for the tick where no eligible view exists AND nothing has been
    // followed yet — leaving the transform's min against the synthesised size
    // would otherwise describe a box that is neither.
    const Mathematics::Vector3 authoredCentre = desc.GridMinWS + desc.GridSizeWS * 0.5f;

    // A followed volume is sized NUMERICALLY, not by the transform — see
    // Components::DDGIVolume::FollowRange. Resolved before the centre because
    // SnapToProbeGrid quantises to this box's probe spacing.
    desc.GridSizeWS = DDGIProbeFeature::ComputeFollowGridSize(desc.FollowRange, desc.FollowHeightFraction);

    Mathematics::Vector3 cameraWS;
    if (m_FollowTracker.Update(m_RenderServices->Views(), desc.WorldId, cameraWS))
    {
        UpdateFollowPlacement(m_Follow, cameraWS, desc.GridSizeWS, desc.ProbesLongAxis);
    }
    else if (m_Follow.Valid)
    {
        // No eligible view: hold the last centre, because each move re-seeds the
        // probes that enter. A size change still re-snaps the held centre.
        const Mathematics::Vector3 heldCentreWS = m_Follow.CentreWS;
        UpdateFollowPlacement(m_Follow, heldCentreWS, desc.GridSizeWS, desc.ProbesLongAxis);
    }
    else
    {
        // No eligible view yet: use the authored centre.
        m_Follow.CentreWS = authoredCentre;
    }

    for (int axis = 0; axis < 3; ++axis)
        desc.GridMinWS[axis] = m_Follow.CentreWS[axis] - desc.GridSizeWS[axis] * 0.5f;
    // The authored fallback centre is not on a snap index.
    desc.GridMinCell = m_Follow.Valid
                           ? m_Follow.MinCell
                           : DDGIProbeFeature::ComputeGridMinCell(desc.GridMinWS, desc.GridSizeWS, desc.ProbesLongAxis);
}

void DDGIVolumeSystem::UpdateFollowPlacement(FollowPlacement& placement, const Mathematics::Vector3& cameraWS,
                                             const Mathematics::Vector3& gridSizeWS, int32_t probesLongAxis)
{
    int32_t probeCount[3];
    DDGIProbeFeature::ComputeProbeGridLayout(gridSizeWS, probesLongAxis, probeCount);
    const Mathematics::Vector3Int count(probeCount[0], probeCount[1], probeCount[2]);
    // A new size or probe count changes the spacing, so the held snap index no
    // longer names the corner's cell. The feature clears the field on that change.
    bool recentre = !placement.Valid || count != placement.ProbeCount;
    for (int axis = 0; axis < 3 && !recentre; ++axis)
        recentre = gridSizeWS[axis] != placement.GridSizeWS[axis];
    for (int axis = 0; axis < 3 && !recentre; ++axis)
    {
        const float drift = std::abs(cameraWS[axis] - placement.CentreWS[axis]);
        recentre = drift > (gridSizeWS[axis] * 0.5f) * kRecentreFraction;
    }
    if (!recentre)
        return;

    // Snapping to whole probe cells lands the lattice on the same world-space
    // positions wherever it re-centres, so repeated re-centres cannot
    // accumulate a sub-cell drift in probe positions.
    const DDGIProbeFeature::ProbeGridSnap snap = DDGIProbeFeature::SnapToProbeGrid(cameraWS, gridSizeWS, probesLongAxis);
    placement.CentreWS = snap.CentreWS;
    placement.MinCell = snap.MinCell;
    placement.GridSizeWS = gridSizeWS;
    placement.ProbeCount = count;
    placement.Valid = true;
}

void DDGIVolumeSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    RenderServices* rs = m_RenderServices;
    if (!rs)
        return;

    // EnsureFeature mirrors AmbientLightSystem/SkyEnvironmentSystem: the
    // feature object is default-constructed here on first touch (or by
    // DDGINode, whichever runs first) even though its GPU state is not ready
    // until DDGINode's frame-scope Declare calls Initialize() — pushing the
    // volume desc onto an as-yet-uninitialized feature is harmless
    // (DeclareProbePasses no-ops until initialized) and means the desc is
    // already waiting the moment Initialize() runs, rather than lost for a frame.
    auto& feature = rs->EnsureFeature<DDGIProbeFeature>();
    DDGIVolumeDesc desc = ResolveActiveVolume(world);
    ApplyCameraFit(desc);
    feature.SetActiveVolume(desc);
}

} } // namespace GameEngine::Engine::Renderer
