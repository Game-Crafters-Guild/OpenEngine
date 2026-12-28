#pragma once

#include "ECS/ECS.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Sky/SkyIrradianceTable.h"
#include "Types/Color.h"

#include <cstdint>

namespace GameEngine
{
namespace Rendering::RenderGraph
{
class RGFrame;
} // namespace Rendering::RenderGraph
namespace Rendering
{
class IDevice;
} // namespace Rendering

namespace Engine::Renderer
{
class ImageBasedLightingFeature;
struct FeatureCullingContext;

/// The three-color ambient gradient tint (scene-linear RGB). White is the identity.
struct EnvironmentAmbientGradientTint
{
    ColorLinear Sky{1.0f, 1.0f, 1.0f};
    ColorLinear Equator{1.0f, 1.0f, 1.0f};
    ColorLinear Ground{1.0f, 1.0f, 1.0f};
};

/// The box parallax of a local reflection probe. The probe position and the box center are exact world
/// positions: the IBL feature stores them relative to one sector, and each view subtracts its own origin.
struct EnvironmentLocalReflectionData
{
    bool BoxProjection = false;
    Mathematics::WorldPosition ProbePosition;
    Mathematics::WorldPosition BoxCenter;
    Mathematics::Vector3 BoxHalfExtentsWS;
    Mathematics::Vector3 BoxAxisXWS{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 BoxAxisYWS{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 BoxAxisZWS{0.0f, 0.0f, 1.0f};
};

/// The sky light at each shaded point: the sky's irradiance table over the sun cosine and the height,
/// in the cubes' units (E / pi). On a sphere it replaces the cubes' magnitude; on a flat planet it
/// scales the cubes by the point's height. PlanetRadius 0 means the cubes as they are (no table).
struct EnvironmentSkyLightScale
{
    Mathematics::Vector3 PlanetCenterWS;
    float PlanetRadius = 0.0f;
    /// A flat planet: the world's frame, one sun angle, and a point's height is its y over SeaLevelY.
    bool Flat = false;
    /// The flat planet's sea level in world meters along +Y.
    float SeaLevelY = 0.0f;
    Mathematics::Vector3 SunDirectionWS{0.0f, 1.0f, 0.0f};
    /// The luminance of the cubes' read at the bake eye's up under which their sky reads as night
    /// (SkyLightCubeFloorLuminance).
    float CubeFloorLuminance = 0.0f;
    /// The atmosphere's thickness in meters: the table's top row.
    float AtmosphereThickness = 0.0f;
    GameEngine::Rendering::SkyIrradianceTable Irradiance{};
};

/// The kind of environment that image-based lighting uses.
enum class EnvironmentSourceKind : uint8_t
{
    None,
    Sky,
    ReflectionProbe,
};

/// The identity of an environment source. For a reflection probe, ProbeEntity is the probe's
/// entity in the world that ProbeWorldId names: an entity id is unique only inside its own world.
struct EnvironmentSourceIdentity
{
    EnvironmentSourceKind Kind = EnvironmentSourceKind::None;
    ECS::EntityHandle ProbeEntity; // invalid unless Kind is ReflectionProbe
    uint64_t ProbeWorldId = 0;
};

// Context handed to an environment source when the IBL generation node asks it
// to (re)generate the environment for a frame. Carries this frame's RGFrame (the
// source declares its bake passes onto it immediately, digest-gated like the sky
// LUTs) and the feature that owns the capture cube / IBLSet the source writes into.
struct EnvironmentBakeContext
{
    GameEngine::Rendering::RenderGraph::RGFrame* Frame = nullptr;
    GameEngine::Rendering::IDevice* Device = nullptr;
    ImageBasedLightingFeature* Feature = nullptr;
    float DeltaTimeSeconds = 0.0f;
};

// Produces the environment that image-based lighting samples. The IBL feature
// owns one active source; the source fills the feature's capture cube — which
// the feature then convolves into an irradiance cube + a prefiltered specular
// cube — or, for a pre-convolved source, supplies those cubes directly.
//
// The split-sum consumer shader (Includes/ibl.glsl) and the IBLSet binding are
// source-agnostic: they never change as sources are added. Today's only
// implementation is the analytic sky (SkyEnvironmentSource). Future sources —
// an HDRI backdrop, a captured reflection probe, a baked KTX2 set — implement
// this same contract.
class IEnvironmentSource
{
  public:
    virtual ~IEnvironmentSource() = default;

    // Stable identifier for logging / debug overlays.
    virtual const char* Name() const = 0;

    /// The kind of this source and, for a reflection probe, the probe's entity id and world id.
    virtual EnvironmentSourceIdentity Identity() const = 0;

    // Digest of the inputs that determine this source's output. When it matches
    // the previous frame's value, the generation node skips the rebake. (Sky:
    // sun direction + atmosphere; HDRI: asset hash; baked: a constant.)
    virtual uint64_t InputDigest() const = 0;

    // True iff this source currently has content to light with. The cheap predicate for
    // "is the IBL live", so the generation node can zero the IBL intensity without hashing
    // InputDigest() every frame just to test its no-content sentinel (InputDigest() == 0).
    // Sky: an active sky; HDRI: a loaded asset.
    virtual bool HasActiveContent() const = 0;

    // Dynamic multiplier applied by ImageBasedLightingFeature's EnvData UBO. Source
    // implementations keep this out of InputDigest when changing intensity does not
    // alter the baked cubemaps.
    virtual float IblIntensity() const { return 1.0f; }

    // Runtime lower-hemisphere occlusion applied by ordinary IBL consumers.
    // Keeping this out of the baked cubemaps makes the control non-destructive:
    // specialized surfaces such as an unbounded ocean can opt out without
    // requiring a second environment capture.
    virtual float LowerHemisphereDarkness() const { return 0.0f; }

    // Three-color ambient gradient tint (scene-linear RGB) the IBL consumer multiplies
    // into the diffuse irradiance ONLY (specular stays physical), blended by world-normal.y
    // (up=sky, horizon=equator, down=ground). Applied at sampling time via the EnvData UBO,
    // so it is deliberately kept OUT of InputDigest (changing it never re-bakes). White =
    // identity: the default leaves every consumer byte-identical.
    virtual EnvironmentAmbientGradientTint AmbientGradientTint() const { return {}; }

    // Optional local-reflection projection data consumed by the IBL shader. The
    // default is a distant/global environment with no parallax correction.
    virtual EnvironmentLocalReflectionData LocalReflectionData() const { return {}; }

    // The per-point scale of the sky light on a spherical planet. The default is no scale.
    virtual EnvironmentSkyLightScale SkyLightScale() const { return {}; }

    /// Publishes a finished bake: every reader binds its cubes from now on. Call it only before the app frame's draws
    /// are emitted (see RenderServices::AreWorldDrawListsBuilt), so all readers of a frame see one environment.
    /// Without a finished bake it does nothing. A source that bakes whole inside ScheduleBake needs none.
    virtual void PublishFinishedBake(ImageBasedLightingFeature& /*feature*/) {}

    // Schedule the GPU work that fills the feature's capture cube for this frame.
    // Invoked by the IBL generation node only when the digest changed or on first
    // use; the feature then convolves the capture cube into the IBLSet.
    virtual void ScheduleBake(const EnvironmentBakeContext& ctx) = 0;

    // GPU culling submissions for the source's own capture views, forwarded from
    // ImageBasedLightingFeature::OnScheduleCulling once per frame (before
    // GPUCullingPipeline::EndFrame). A source that captures the scene submits
    // its capture frusta here; an analytic sky has nothing to cull.
    virtual void ScheduleCulling(const FeatureCullingContext& /*ctx*/) {}
};

} // namespace Engine::Renderer
} // namespace GameEngine
