// The far canopy on a real device: the test crown as a far form and as a mesh, lit, shadowed and cast in the sun's
// cascades (designs/rendering/far-form-lit-point-threshold-match.md).

#include "FarRepresentationGpuTestFixture.h"

using namespace FarRepresentationGpuTesting;

namespace
{

// The test crown: kCrownLeaves square leaf cards of side kCrownLeafSide, centered inside a sphere of kCrownRadius about
// the origin, each facing its own direction, placed by a fixed sequence (NextDustUnit). The far sphere holds every
// corner of every card.
constexpr uint32 kCrownLeaves = 600u;
constexpr float kCrownLeafSide = 0.35f;
constexpr float kCrownRadius = 2.0f;
constexpr float kCrownSphereRadius = kCrownRadius + 0.75f * kCrownLeafSide;
// The eye looks along +Z from this far: the crown spans about 60 px of the view, under the far form's switch size.
constexpr float kCrownEyeDistance = 10.0f;
// The side of one screen pixel at the crown's center, metres: the view spans 2 x tan(half field of view) x distance.
constexpr float kCrownScreenPixel =
    2.0f * kLitQuadTanHalfFov * kCrownEyeDistance / static_cast<float>(kLitQuadViewSide);
// The coarse cascade setting of the shadowed crown tests: the finest power of two whose cascade 0 texel at the crown is
// at least kCrownScreenPixel under the suite's cascade fit (half extent 3.75 m: 117 mm against 77.5 mm).
constexpr uint32 kCrownCoarseCascadeResolution = 64u;
// The model scale of the crown that a placement scale of 2 brings back to the test crown's world size.
constexpr float kCrownHalfScale = 0.5f;
// The largest difference of the far crown's lit luminance from the mesh crown's at each sun, as a share of the mesh
// crown's luminance under the front sun. Set before the first run: the diffuse function's error on the three
// distributions of its host test (at most 0.026 of full light, about a tenth of a lit crown) and 0.05 for the 8-bit
// maps and the frame blend, on this test crown.
constexpr double kLitCrownBound = 0.15;
// The mesh crown's luminance at each sun, as the shared lighting gave it before the far form lit from its normal
// spread; a share of 0.005 is the device's rounding. A material that no far form draws keeps it.
constexpr double kMeshCrownLuminance[4] = {0.23033, 0.09162, 0.08962, 0.01039};
constexpr double kMeshCrownRounding = 0.005;

// The sun of each run, as the direction its light travels in the view's axes (right, up, forward): from behind the eye,
// from the side, from above and from behind the crown.
struct CrownSun
{
    const char* Name;
    Mathematics::Vector3 Direction;
};
const CrownSun kCrownSuns[4] = {{"Front", Mathematics::Vector3(0.0f, -0.45f, 1.0f).Normalize()},
                                {"Side", Mathematics::Vector3(1.0f, -0.35f, 0.0f).Normalize()},
                                {"Above", Mathematics::Vector3(0.15f, -1.0f, 0.1f).Normalize()},
                                {"Behind", Mathematics::Vector3(0.0f, -0.3f, -1.0f).Normalize()}};

// A unit direction from two values in [0, 1), uniform over the sphere.
Mathematics::Vector3 UniformDirection(float u, float v)
{
    const float z = 2.0f * u - 1.0f;
    const float ring = std::sqrt(std::max(0.0f, 1.0f - z * z));
    const float angle = 2.0f * std::numbers::pi_v<float> * v;
    return Mathematics::Vector3(ring * std::cos(angle), ring * std::sin(angle), z);
}

// The corners of a leaf card: the offsets along its tangent and bitangent, and the UV.
struct CrownCorner
{
    float Along = 0.0f;
    float Across = 0.0f;
    float U = 0.0f;
    float V = 0.0f;
};
constexpr CrownCorner kCrownCorners[4] = {{-1.0f, -1.0f, 0.0f, 1.0f}, {1.0f, -1.0f, 1.0f, 1.0f},
                                          {1.0f, 1.0f, 1.0f, 0.0f}, {-1.0f, 1.0f, 0.0f, 0.0f}};

// The test crown with every position multiplied by `scale`.
Mesh CrownMesh(float scale)
{
    Mesh crown{};
    crown.Name = "TestCrown";
    uint32 state = 7u;
    Mathematics::AABB box = Mathematics::AABB::Empty();
    const float half = 0.5f * kCrownLeafSide;
    while (crown.Vertices.size() < 4u * kCrownLeaves)
    {
        // One draw a statement: C++ leaves the order of a call's arguments to the compiler, and another order makes
        // another crown. kMeshCrownLuminance belongs to this one.
        const float centerZ = (2.0f * NextDustUnit(state) - 1.0f) * kCrownRadius;
        const float centerY = (2.0f * NextDustUnit(state) - 1.0f) * kCrownRadius;
        const float centerX = (2.0f * NextDustUnit(state) - 1.0f) * kCrownRadius;
        const float normalV = NextDustUnit(state);
        const float normalU = NextDustUnit(state);
        const Mathematics::Vector3 center(centerX, centerY, centerZ);
        const Mathematics::Vector3 normal = UniformDirection(normalU, normalV);
        if (center.Length() > kCrownRadius)
            continue;
        const Mathematics::Vector3 helper =
            std::abs(normal.y) < 0.9f ? Mathematics::Vector3(0.0f, 1.0f, 0.0f) : Mathematics::Vector3(1.0f, 0.0f, 0.0f);
        const Mathematics::Vector3 tangent = Mathematics::Vector3::Cross(helper, normal).Normalize();
        const Mathematics::Vector3 bitangent = Mathematics::Vector3::Cross(normal, tangent);
        const uint32 base = static_cast<uint32>(crown.Vertices.size());
        for (const CrownCorner& corner : kCrownCorners)
        {
            const Mathematics::Vector3 position =
                (center + tangent * (corner.Along * half) + bitangent * (corner.Across * half)) * scale;
            Vertex vertex{};
            vertex.Position[0] = position.x;
            vertex.Position[1] = position.y;
            vertex.Position[2] = position.z;
            vertex.Normal[0] = normal.x;
            vertex.Normal[1] = normal.y;
            vertex.Normal[2] = normal.z;
            vertex.TexCoords[0] = corner.U;
            vertex.TexCoords[1] = corner.V;
            box.Expand(position);
            crown.Vertices.push_back(vertex);
        }
        for (const uint32 corner : {0u, 1u, 2u, 0u, 2u, 3u})
            crown.Indices.push_back(base + corner);
    }
    crown.MinBounds[0] = box.min.x;
    crown.MinBounds[1] = box.min.y;
    crown.MinBounds[2] = box.min.z;
    crown.MaxBounds[0] = box.max.x;
    crown.MaxBounds[1] = box.max.y;
    crown.MaxBounds[2] = box.max.z;
    return crown;
}

// The second eye of the crown test, from the crown's center: grid point (7.4, 7.35) of the 16 x 16 frames, so the
// blend reads frames (7, 7), (8, 7) and (7, 8) with weights 0.25, 0.40 and 0.35.
constexpr float kBetweenFramesGridX = 7.4f;
constexpr float kBetweenFramesGridY = 7.35f;

Mathematics::Vector3 BetweenFramesEyeDirection()
{
    const float count = static_cast<float>(kFarFormFrameCount);
    return Mathematics::OctahedralDecode(
               Mathematics::Vector2((kBetweenFramesGridX + 0.5f) / count, (kBetweenFramesGridY + 0.5f) / count))
        .Normalize();
}

// The crown's frame without TAA, seen from `eyeDirection` under `sunInView` (in the view's axes): the far row, or the
// crown's mesh when `crownMesh` is valid. The lit sphere stands in a corner of the view, out of the crown's disc.
FarFrameSetup CrownSetup(const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material,
                         const Mathematics::Vector3& sunInView, const Mathematics::Vector3& eyeDirection,
                         const CrownShadows& shadows)
{
    const LitQuadViewAxes view = LitQuadViewAxesFor(eyeDirection * -1.0f);
    FarFrameSetup setup;
    setup.Baked = file;
    setup.EyeDistance = kCrownEyeDistance * shadows.ViewScale;
    setup.EyeDirection = eyeDirection;
    setup.Taa = false;
    setup.SunDirection = view.Right * sunInView.x + view.Up * sunInView.y + view.Forward * sunInView.z;
    setup.SunCastsShadows = shadows.Casts;
    setup.MaxShadowDistance = shadows.MaxShadowDistance;
    setup.ShadowResolution = shadows.CascadeResolution;
    setup.CasterCenter =
        LitQuadSphereCenter() + view.Right * (3.5f * shadows.ViewScale) + view.Up * (3.5f * shadows.ViewScale);
    setup.DrawFarRows = !crownMesh.IsValid();
    setup.PartsCast = shadows.PartsCast;
    setup.RootScale = shadows.Scale;
    setup.GlobalLodBias = shadows.GlobalLodBias;
    setup.ShadowCasterDetail = shadows.ShadowCasterDetail;
    setup.ReadsCascades = !crownMesh.IsValid() && shadows.ChecksCardCast;
    const Components::ShadowCasting farShapeCasting =
        shadows.MeshUnderCard ? Components::ShadowCasting::Off : Components::ShadowCasting::ShadowsOnly;
    const MeshGPUHandle crownShape = crownMesh.IsValid() ? crownMesh : shadows.FarCaster;
    if (crownShape.IsValid())
    {
        FarFrameSetup::Shape crown;
        crown.Mesh = crownShape;
        crown.Material = material;
        crown.BoundRadius = file.Layout.SphereRadius;
        crown.Matrix = Mathematics::MakeTranslation(LitQuadSphereCenter()) *
                       Mathematics::MakeScale(Mathematics::Vector3(shadows.Scale, shadows.Scale, shadows.Scale));
        crown.Casting = crownMesh.IsValid() ? Components::ShadowCasting::On : farShapeCasting;
        setup.Shapes.push_back(crown);
    }
    if (shadows.InnerCasterRadius > 0.0f)
    {
        FarFrameSetup::Shape inner;
        const float scale = shadows.InnerCasterRadius / kLitQuadCasterRadius;
        inner.Matrix =
            Mathematics::MakeTranslation(LitQuadSphereCenter() - setup.SunDirection * shadows.InnerCasterDistance) *
            Mathematics::MakeScale(Mathematics::Vector3(scale, scale, scale));
        inner.BoundRadius = kLitQuadCasterRadius;
        inner.Casting = Components::ShadowCasting::ShadowsOnly;
        setup.Shapes.push_back(inner);
    }
    return setup;
}

// The mean linear Rec.709 luminance of the last frame's pixels that hold depth inside the crown's disc on screen, at
// a distance from the disc's center of at least `ringFrom` times its radius; 0 when none does. `pixels` counts them.
double CrownLuminance(const FarFrames& frames, uint32& pixels, float ringFrom = 0.0f)
{
    const float half = 0.5f * static_cast<float>(kLitQuadViewSide);
    const float discRadius = kCrownSphereRadius / (kCrownEyeDistance * kLitQuadTanHalfFov) * half;
    const float innerRadius = ringFrom * discRadius;
    const std::pair<uint32, uint32> center = frames.QuadPixel;
    const std::size_t last = frames.Colors.size() - 1u;
    double sum = 0.0;
    pixels = 0;
    for (uint32 y = 0; y < kLitQuadViewSide; ++y)
        for (uint32 x = 0; x < kLitQuadViewSide; ++x)
        {
            const float dx = static_cast<float>(x) - static_cast<float>(center.first);
            const float dy = static_cast<float>(y) - static_cast<float>(center.second);
            const float squared = dx * dx + dy * dy;
            if (squared > discRadius * discRadius || squared < innerRadius * innerRadius ||
                frames.DepthAt({x, y}) <= 0.0f)
                continue;
            const Mathematics::Vector4 color = frames.ColorAt(last, {x, y});
            sum += ColorUtils::LinearRec709Luminance(ColorLinear(color.x, color.y, color.z));
            ++pixels;
        }
    return pixels > 0 ? sum / pixels : 0.0;
}

// The cascades from 1 up whose view-depth range [split before it, its split] meets the crown sphere's view depths, bit
// i for cascade i; the crown's sphere and the eye's distance are the test crown's times `viewScale`.
uint32 CascadesAtTheCrown(const FarFrames& frames, float viewScale)
{
    const float nearest = (kCrownEyeDistance - kCrownSphereRadius) * viewScale;
    const float farthest = (kCrownEyeDistance + kCrownSphereRadius) * viewScale;
    uint32 cascades = 0u;
    for (uint32 cascade = 1u; cascade < frames.CascadeCount; ++cascade)
        if (frames.SplitDistances[cascade - 1u] < farthest && frames.SplitDistances[cascade] > nearest)
            cascades |= 1u << cascade;
    return cascades;
}

// True when a cascade of the last frame holds `point` (world) inside its light view and holds a written texel within
// one texel of its projection. The row of a layer's readback is checked in both orders: its order is not read here.
bool CascadeHoldsCasterAt(const FarFrames& frames, const Mathematics::Vector3& point)
{
    const uint32 side = frames.ShadowResolution;
    const std::size_t layerTexels = static_cast<std::size_t>(side) * side;
    for (uint32 cascade = 0; cascade < frames.CascadeCount; ++cascade)
    {
        if (frames.LastCascades.size() < (cascade + 1u) * layerTexels)
            return false;
        const Mathematics::Vector4 clip =
            frames.CascadeLightVP[cascade].Transform(Mathematics::Vector4(point.x, point.y, point.z, 1.0f));
        if (std::abs(clip.x) >= 1.0f || std::abs(clip.y) >= 1.0f)
            continue;
        const int column = static_cast<int>((0.5f + 0.5f * clip.x) * static_cast<float>(side));
        const int rowDown = static_cast<int>((0.5f - 0.5f * clip.y) * static_cast<float>(side));
        for (const int row : {rowDown, static_cast<int>(side) - 1 - rowDown})
            for (int y = row - 1; y <= row + 1; ++y)
                for (int x = column - 1; x <= column + 1; ++x)
                {
                    if (x < 0 || y < 0 || x >= static_cast<int>(side) || y >= static_cast<int>(side))
                        continue;
                    const float depth =
                        frames.LastCascades[cascade * layerTexels + static_cast<std::size_t>(y) * side + x];
                    if (depth != Rendering::ReverseZ::kClearFar)
                        return true;
                }
    }
    return false;
}

} // namespace

// The far and the mesh crown's lit luminance at the four suns, recorded under `label`, and for a shadowed run its
// splits and the cascades that its fit narrows. A run at a set cascade resolution is valid only when both arms drew at
// it with a cascade 0 texel of at least one screen pixel at the crown.
void FarRepresentationGpu::MeasureCrown(const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material,
                                        const Mathematics::Vector3& eyeDirection, const CrownShadows& shadows,
                                        const std::string& label, double (&meshLuminance)[4],
                                        double (&farLuminance)[4])
{
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
    {
        const FarFrames far =
            RenderFarFrames(CrownSetup(file, {}, material, kCrownSuns[sun].Direction, eyeDirection, shadows));
        const FarFrames mesh =
            RenderFarFrames(CrownSetup(file, crownMesh, material, kCrownSuns[sun].Direction, eyeDirection, shadows));
        ASSERT_TRUE(far.Rendered) << "the far crown did not draw within the frame limit, sun " << kCrownSuns[sun].Name;
        ASSERT_TRUE(mesh.Rendered) << "the mesh crown did not draw within the frame limit, sun "
                                   << kCrownSuns[sun].Name;
        if (shadows.ChecksCardCast)
            ASSERT_TRUE(CascadeHoldsCasterAt(far, LitQuadSphereCenter()))
                << "no cascade holds the far row's card at the crown's center, sun " << kCrownSuns[sun].Name;
        if (shadows.Casts)
            RecordProperty(label + "Cascade0Texel" + kCrownSuns[sun].Name,
                           std::format("resolution {}, mesh {:.1f} mm, far {:.1f} mm", mesh.ShadowResolution,
                                       1000.0f * mesh.Cascade0Texel, 1000.0f * far.Cascade0Texel));
        if (shadows.Casts && shadows.CascadeResolution != 0u)
        {
            for (const FarFrames* arm : {&far, &mesh})
            {
                ASSERT_EQ(arm->ShadowResolution, shadows.CascadeResolution) << "the cascades kept another resolution";
                ASSERT_GE(arm->Cascade0Texel, kCrownScreenPixel)
                    << "cascade 0's texel is under one screen pixel at the crown, sun " << kCrownSuns[sun].Name;
            }
        }
        const uint32 atTheCrown = CascadesAtTheCrown(far, shadows.ViewScale);
        if (shadows.Casts)
            RecordProperty(label + "Cascades" + kCrownSuns[sun].Name,
                           std::format("splits {:.2f} {:.2f} {:.2f} {:.2f} m; at the crown {:#x}; narrowed: far {:#x}, "
                                       "mesh {:#x}",
                                       far.SplitDistances[0], far.SplitDistances[1], far.SplitDistances[2],
                                       far.SplitDistances[3], atTheCrown, far.NarrowedCascades,
                                       mesh.NarrowedCascades));
        if (shadows.ExpectNarrowed)
        {
            ASSERT_NE(atTheCrown, 0u) << "no cascade from 1 up meets the crown, sun " << kCrownSuns[sun].Name;
            ASSERT_EQ(far.NarrowedCascades & atTheCrown, atTheCrown)
                << "the fit did not narrow every cascade at the far crown to the measured receivers, sun "
                << kCrownSuns[sun].Name;
        }
        uint32 farPixels = 0;
        uint32 meshPixels = 0;
        farLuminance[sun] = CrownLuminance(far, farPixels);
        meshLuminance[sun] = CrownLuminance(mesh, meshPixels);
        RecordProperty(label + kCrownSuns[sun].Name,
                       std::format("mesh {:.5f} ({} px), far {:.5f} ({} px)", meshLuminance[sun], meshPixels,
                                   farLuminance[sun], farPixels));
        ASSERT_GT(meshPixels, 0u);
        ASSERT_GT(farPixels, 0u);
    }
    // A caster as wide as the crown's sphere shades the whole crown, and the suite's frame has no ambient light.
    if (shadows.InnerCasterRadius >= kCrownSphereRadius * shadows.Scale)
        return;
    ASSERT_GT(meshLuminance[0], 0.0) << "the front-lit mesh crown is black";
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
    {
        RecordProperty(label + "Difference" + kCrownSuns[sun].Name,
                       std::format("{:+.4f}", (farLuminance[sun] - meshLuminance[sun]) / meshLuminance[0]));
        RecordProperty(label + "FarOverMesh" + kCrownSuns[sun].Name,
                       std::format("{:.3f}", farLuminance[sun] / meshLuminance[sun]));
    }
}

// The far crown is lit as its mesh is: at four suns without shadows, the luminance of the far crown's pixels differs
// from the mesh crown's by at most kLitCrownBound of the mesh crown's front-lit luminance, seen along -Z (one frame,
// weight 1) and from between three frames (BetweenFramesEyeDirection). The leaves spread their normals, so a far pixel
// that lit their mean alone would be too bright toward the sun and too dark away from it. Seen along -Z, the mesh
// crown's luminance at each sun stays as the shared lighting gave it (kMeshCrownLuminance).
TEST_F(FarRepresentationGpu, AFarCrownIsLitAsItsMeshAtFourSunsWithoutShadows)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "test-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;

    const struct
    {
        std::string Label;
        Mathematics::Vector3 EyeDirection;
    } eyes[] = {{"Crown", Mathematics::Vector3(0.0f, 0.0f, -1.0f)},
                {"CrownBetweenFrames", BetweenFramesEyeDirection()}};
    for (const auto& eye : eyes)
    {
        double meshLuminance[4] = {};
        double farLuminance[4] = {};
        MeasureCrown(file, crownMesh, material, eye.EyeDirection, CrownShadows{}, eye.Label, meshLuminance,
                     farLuminance);
        if (HasFatalFailure())
            return;
        for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
            EXPECT_LE(std::abs((farLuminance[sun] - meshLuminance[sun]) / meshLuminance[0]), kLitCrownBound)
                << "the far crown is lit unlike its mesh, " << eye.Label << ", sun " << kCrownSuns[sun].Name;
        if (eye.Label != "Crown")
            continue;
        for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
            EXPECT_NEAR(meshLuminance[sun], kMeshCrownLuminance[sun], kMeshCrownRounding * kMeshCrownLuminance[sun])
                << "the mesh crown's lighting moved, sun " << kCrownSuns[sun].Name;
    }
}

// The test crown at `scale` with `material`, baked to `output` and read back, and the crown's mesh.
void FarRepresentationGpu::BakeCrown(const GUID& material, const fs::path& output, float scale, FarFormFile& file,
                                     MeshGPUHandle& crownMesh)
{
    const FarBakeRequest request = RequestForModel(CrownMesh(scale), material, scale * kCrownSphereRadius, output);
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    ASSERT_EQ(ReadFarFormFile(request.Output, request.Model, request.Combination, &request.Key, file),
              FarFormStatus::Hit);
    crownMesh = m_Services->GetMeshGPURegistry().FindHandle({request.Model, 0u});
}

// With shadows, the far crown is within kLitCrownBound of its mesh at four suns and two eyes in a cascade whose texel
// is at least one screen pixel at the crown, also as a half-size model placed at a scale of 2; there the far row's card
// casts the far crown's shadow. At the suite's own, much finer cascade the parts cast and the differences are only
// recorded: the user page states that limit.
TEST_F(FarRepresentationGpu, AFarCrownIsLitAsItsMeshAtFourSunsWithShadows)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "shadowed-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;

    const struct
    {
        std::string Label;
        Mathematics::Vector3 EyeDirection;
    } eyes[] = {{"ShadowedCrown", Mathematics::Vector3(0.0f, 0.0f, -1.0f)},
                {"ShadowedCrownBetweenFrames", BetweenFramesEyeDirection()}};
    // The suite's cascade is finer than the far form's match (the crown's radius is over 400 of its texels), so the
    // parts cast there; the coarse cascade holds the far row's card (under 20 texels).
    const struct
    {
        std::string Label;
        uint32 Resolution;
        bool Bounded;
        bool CardCasts;
    } cascades[] = {{"SuiteCascade", 0u, false, false}, {"CoarseCascade", kCrownCoarseCascadeResolution, true, true}};
    for (const auto& cascade : cascades)
    {
        CrownShadows shadows;
        shadows.Casts = true;
        shadows.FarCaster = cascade.CardCasts ? MeshGPUHandle{} : crownMesh;
        shadows.ChecksCardCast = cascade.CardCasts;
        shadows.CascadeResolution = cascade.Resolution;
        for (const auto& eye : eyes)
        {
            double meshLuminance[4] = {};
            double farLuminance[4] = {};
            MeasureCrown(file, crownMesh, material, eye.EyeDirection, shadows, eye.Label + cascade.Label,
                         meshLuminance, farLuminance);
            if (HasFatalFailure())
                return;
            if (!cascade.Bounded)
                continue;
            for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
                EXPECT_LE(std::abs((farLuminance[sun] - meshLuminance[sun]) / meshLuminance[0]), kLitCrownBound)
                    << "the far crown is shadowed unlike its mesh, " << eye.Label << ", sun " << kCrownSuns[sun].Name;
        }
    }

    // The same world crown from a model at half size whose far row and mesh take a scale of 2: the lift is one texel
    // of the model's views, turned into world units through the placement's scale.
    FarFormFile halfFile;
    MeshGPUHandle halfMesh{};
    BakeCrown(material, s_Workspace / "half-size-crown.gefar", kCrownHalfScale, halfFile, halfMesh);
    if (HasFatalFailure())
        return;
    RecordProperty("ScaledCrownFrameSize",
                   std::format("full size {}, half size {}", file.Layout.FrameSize, halfFile.Layout.FrameSize));
    CrownShadows scaled;
    scaled.Casts = true;
    scaled.ChecksCardCast = true;
    scaled.CascadeResolution = kCrownCoarseCascadeResolution;
    scaled.Scale = 1.0f / kCrownHalfScale;
    double meshLuminance[4] = {};
    double farLuminance[4] = {};
    MeasureCrown(halfFile, halfMesh, material, BetweenFramesEyeDirection(), scaled,
                 "ScaledCrownBetweenFramesCoarseCascade", meshLuminance, farLuminance);
    if (HasFatalFailure())
        return;
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
        EXPECT_LE(std::abs((farLuminance[sun] - meshLuminance[sun]) / meshLuminance[0]), kLitCrownBound)
            << "the scaled far crown is shadowed unlike its mesh, sun " << kCrownSuns[sun].Name;
}

namespace
{

// A shadow distance that the whole test crown stands beyond: its nearest point lies kCrownEyeDistance -
// kCrownSphereRadius (7.7 m) from the eye.
constexpr float kCrownBeyondShadowDistance = 6.0f;
// A caster of another model inside the far sphere: its center 1.2 m from the crown's center toward the sun, so its far
// edge lies 2.2 m from the center, inside the far sphere (kCrownSphereRadius, 2.26 m).
constexpr float kCrownInnerCasterRadius = 1.0f;
constexpr float kCrownInnerCasterDistance = 1.2f;
// The largest difference of the far crown's darkening by the inner caster from the mesh crown's, as a share of the mesh
// crown's front-lit luminance without the caster. The mesh crown's darkening at the front sun must be twice this.
constexpr double kInnerCasterEffectTolerance = 0.03;

} // namespace

// The far crown stores no shadow of its own: with nothing of the crown in the cascades, and with the whole crown beyond
// the shadow distance, it draws as without shadows; beyond that distance it is also within kLitCrownBound of its mesh.
TEST_F(FarRepresentationGpu, AFarCrownTakesNoShadowThatItsMeshDoesNotCast)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "unshadowed-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const Mathematics::Vector3 eyeDirection(0.0f, 0.0f, -1.0f);

    double meshUnshadowed[4] = {};
    double farUnshadowed[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, CrownShadows{}, "WithoutShadows", meshUnshadowed,
                 farUnshadowed);
    if (HasFatalFailure())
        return;

    // The mesh arm draws the crown as the caster; only the far arm's numbers are read here.
    CrownShadows nothingCasts;
    nothingCasts.Casts = true;
    double meshNothingCasts[4] = {};
    double farNothingCasts[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, nothingCasts, "PartsCastNothing", meshNothingCasts,
                 farNothingCasts);
    if (HasFatalFailure())
        return;

    CrownShadows beyond;
    beyond.Casts = true;
    beyond.FarCaster = crownMesh;
    beyond.MaxShadowDistance = kCrownBeyondShadowDistance;
    double meshBeyond[4] = {};
    double farBeyond[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, beyond, "BeyondTheShadowDistance", meshBeyond, farBeyond);
    if (HasFatalFailure())
        return;

    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
    {
        EXPECT_NEAR(farNothingCasts[sun], farUnshadowed[sun], kMeshCrownRounding * farUnshadowed[sun])
            << "the far crown takes a shadow that nothing casts, sun " << kCrownSuns[sun].Name;
        EXPECT_NEAR(farBeyond[sun], farUnshadowed[sun], kMeshCrownRounding * farUnshadowed[sun])
            << "the far crown keeps a shadow beyond the shadow distance, sun " << kCrownSuns[sun].Name;
        EXPECT_LE(std::abs((farBeyond[sun] - meshBeyond[sun]) / meshBeyond[0]), kLitCrownBound)
            << "the far crown beyond the shadow distance is lit unlike its mesh, sun " << kCrownSuns[sun].Name;
    }
}

// A caster inside the far sphere, between the sun and the canopy, darkens the far crown as much as the mesh crown,
// within kInnerCasterEffectTolerance, at four suns and the coarse cascade setting.
TEST_F(FarRepresentationGpu, ACasterInsideTheFarSphereShadesTheFarCrownAsItsMesh)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "inner-caster-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const Mathematics::Vector3 eyeDirection(0.0f, 0.0f, -1.0f);

    // The coarse cascade holds the far row's card.
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.ChecksCardCast = true;
    shadows.CascadeResolution = kCrownCoarseCascadeResolution;
    double meshWithout[4] = {};
    double farWithout[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, shadows, "WithoutInnerCaster", meshWithout, farWithout);
    if (HasFatalFailure())
        return;
    shadows.InnerCasterRadius = kCrownInnerCasterRadius;
    shadows.InnerCasterDistance = kCrownInnerCasterDistance;
    double meshWith[4] = {};
    double farWith[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, shadows, "InnerCaster", meshWith, farWith);
    if (HasFatalFailure())
        return;

    double meshEffect[4] = {};
    double farEffect[4] = {};
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
    {
        meshEffect[sun] = (meshWithout[sun] - meshWith[sun]) / meshWithout[0];
        farEffect[sun] = (farWithout[sun] - farWith[sun]) / meshWithout[0];
        RecordProperty(std::string("InnerCasterEffect") + kCrownSuns[sun].Name,
                       std::format("mesh {:+.4f}, far {:+.4f}", meshEffect[sun], farEffect[sun]));
    }
    ASSERT_GE(meshEffect[0], 2.0 * kInnerCasterEffectTolerance)
        << "the inner caster darkens the front-lit mesh crown too little to tell its shade from the tolerance";
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
        EXPECT_NEAR(farEffect[sun], meshEffect[sun], kInnerCasterEffectTolerance)
            << "the caster inside the far sphere shades the far crown unlike its mesh, sun " << kCrownSuns[sun].Name;
}

namespace
{

// The test crown placed at this scale and seen from this many times its usual distance: a crown of the bench tree's
// size (world sphere radius 9.05 m) 40 m from the eye, in the same pixels and frame levels as the test crown.
constexpr float kTreeSizeCrownScale = 4.0f;
// A sphere drawn in the cascades only, of this many world crown radii, its center this many radii from the crown's
// center toward the sun: its shadow holds the whole crown sphere, and it clears the crown sphere by a quarter radius.
constexpr float kShadingCasterRadii = 1.25f;
constexpr float kShadingCasterDistanceRadii = 2.5f;

} // namespace

// A far crown of a tree's size in cascades that the Close projection narrows to the measured receivers, above an
// empty background, under a caster that shades the whole crown: the far crown is shaded as its mesh is, within
// kLitCrownBound, at four suns. A far pixel reads the cascades at a stored sample up to the far sphere's diameter
// along its ray from the depth that the fit measured, and a read past a cascade's box is lit.
TEST_F(FarRepresentationGpu, AFarCrownUnderACasterThatShadowsItReadsTheShadeOfANarrowedCascadeAsItsMesh)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "narrowed-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const Mathematics::Vector3 eyeDirection(0.0f, 0.0f, -1.0f);

    CrownShadows shadows;
    shadows.Casts = true;
    shadows.FarCaster = crownMesh;
    shadows.Scale = kTreeSizeCrownScale;
    shadows.ViewScale = kTreeSizeCrownScale;
    shadows.ExpectNarrowed = true;
    double meshUnshaded[4] = {};
    double farUnshaded[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, shadows, "TreeSizeCrown", meshUnshaded, farUnshaded);
    if (HasFatalFailure())
        return;

    const float crownRadius = kCrownSphereRadius * kTreeSizeCrownScale;
    shadows.InnerCasterRadius = kShadingCasterRadii * crownRadius;
    shadows.InnerCasterDistance = kShadingCasterDistanceRadii * crownRadius;
    double meshShaded[4] = {};
    double farShaded[4] = {};
    MeasureCrown(file, crownMesh, material, eyeDirection, shadows, "TreeSizeCrownShaded", meshShaded, farShaded);
    if (HasFatalFailure())
        return;

    ASSERT_GE(meshUnshaded[0] - meshShaded[0], 2.0 * kLitCrownBound * meshUnshaded[0])
        << "the caster shades the front-lit mesh crown too little for a far crown that reads lit to show";
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
        EXPECT_LE(std::abs((farShaded[sun] - meshShaded[sun]) / meshUnshaded[0]), kLitCrownBound)
            << "the far crown reads lit where its mesh is shaded, sun " << kCrownSuns[sun].Name;
}

namespace
{

// The ground of the ground shadow test: the unit sphere flattened to a disc of this radius and thickness, this far under
// the crown's center, drawn in the camera only. The ground is a receiver of the Close fit, so a wider ground widens the
// cascades and their texel. The wall behind the crown of the mesh-under-card test takes the wider radius.
constexpr float kGroundRadius = 6.0f;
constexpr float kWallRadius = 15.0f;
constexpr float kGroundThickness = 0.01f;
constexpr float kGroundDrop = 3.0f;
// The eye of the ground shadow test, from the crown's center: 37 degrees above the horizon, looking along +Z.
const Mathematics::Vector3 kGroundEyeDirection(0.0f, 0.6f, -0.8f);
// The lit ground is the 90th percentile of the mesh arm's ground pixels; it must be at least this bright for a shadow to
// show.
constexpr double kLitGroundPercentile = 0.9;
constexpr double kLitGroundFloor = 0.02;
// The moment form: a run is valid where the mesh arm holds at least kMinShadedGroundPixels pixels with a deficit above
// zero.
constexpr uint32 kMinShadedGroundPixels = 200u;

// The ground pixels of a frame of the ground shadow test: pixels holding depth outside the crown's disc and outside the
// lit sphere's disc.
struct GroundPixels
{
    Vector<std::size_t> Indices;
    Vector<double> Luminance;
};

// True when pixel (x, y) lies outside the disc of `radius` pixels about `center`.
bool OutsideDisc(uint32 x, uint32 y, std::pair<uint32, uint32> center, float radius)
{
    const float dx = static_cast<float>(x) - static_cast<float>(center.first);
    const float dy = static_cast<float>(y) - static_cast<float>(center.second);
    return dx * dx + dy * dy > radius * radius;
}

GroundPixels GroundPixelsOf(const FarFrames& frames, const Mathematics::Vector3& eye,
                            const Mathematics::Vector3& casterCenter)
{
    const float half = 0.5f * static_cast<float>(kLitQuadViewSide);
    const float crownDisc =
        kCrownSphereRadius / ((LitQuadSphereCenter() - eye).Length() * kLitQuadTanHalfFov) * half + 1.0f;
    const float casterDisc = kLitQuadCasterRadius / ((casterCenter - eye).Length() * kLitQuadTanHalfFov) * half + 1.0f;
    GroundPixels ground;
    const std::size_t last = frames.Colors.size() - 1u;
    for (uint32 y = 0; y < kLitQuadViewSide; ++y)
        for (uint32 x = 0; x < kLitQuadViewSide; ++x)
        {
            if (frames.DepthAt({x, y}) <= 0.0f || !OutsideDisc(x, y, frames.QuadPixel, crownDisc) ||
                !OutsideDisc(x, y, frames.CasterPixel, casterDisc))
                continue;
            const Mathematics::Vector4 color = frames.ColorAt(last, {x, y});
            ground.Indices.push_back(static_cast<std::size_t>(y) * kLitQuadViewSide + x);
            ground.Luminance.push_back(ColorUtils::LinearRec709Luminance(ColorLinear(color.x, color.y, color.z)));
        }
    return ground;
}

// The point where the ray through the view's pixel coordinate (column, row) from `eye` meets the plane y = `height`;
// pixel (x, y) spans the coordinates [x, x + 1) x [y, y + 1).
Mathematics::Vector3 GroundPointAt(float column, float row, const Mathematics::Vector3& eye, float height)
{
    const LitQuadViewAxes view = LitQuadViewAxesFor((LitQuadSphereCenter() - eye).Normalize());
    const float half = 0.5f * static_cast<float>(kLitQuadViewSide);
    const Mathematics::Vector3 ray = view.Forward + view.Right * ((column / half - 1.0f) * kLitQuadTanHalfFov) +
                                     view.Up * ((1.0f - row / half) * kLitQuadTanHalfFov);
    return eye + ray * ((height - eye.y) / ray.y);
}

// The point where the center ray of view pixel `index` meets the plane y = `height`.
Mathematics::Vector3 GroundPointOf(std::size_t index, const Mathematics::Vector3& eye, float height)
{
    return GroundPointAt(static_cast<float>(index % kLitQuadViewSide) + 0.5f,
                         static_cast<float>(index / kLitQuadViewSide) + 0.5f, eye, height);
}

// The view's pixels that show ground in every one of `frames` (GroundPixelsOf), as a mask.
Vector<uint8> GroundInEvery(std::initializer_list<const FarFrames*> frames, const Mathematics::Vector3& eye,
                            const Mathematics::Vector3& casterCenter)
{
    Vector<uint8> counts(static_cast<std::size_t>(kLitQuadViewSide) * kLitQuadViewSide, 0u);
    for (const FarFrames* frame : frames)
        for (const std::size_t index : GroundPixelsOf(*frame, eye, casterCenter).Indices)
            ++counts[index];
    for (uint8& count : counts)
        count = count == frames.size() ? 1u : 0u;
    return counts;
}

// A frame's ground shade as a mass on the ground plane: each pixel of `ground` weighs d = max(0, 1 - L / L_ref) against
// the same pixel of `reference`, times its ground area. Center is the centroid in (x, z), Spread1 >= Spread2 the
// principal standard deviations, ShadedPixels the pixels with d above zero.
struct GroundShadeMoments
{
    double Mass = 0.0;
    double CenterX = 0.0;
    double CenterZ = 0.0;
    double Spread1 = 0.0;
    double Spread2 = 0.0;
    uint32 ShadedPixels = 0;
};

// The luminance of a pixel of the last kept frame.
double LastFrameLuminance(const FarFrames& frames, std::size_t index)
{
    const Mathematics::Vector4 color = frames.Colors.back()[index];
    return ColorUtils::LinearRec709Luminance(ColorLinear(color.x, color.y, color.z));
}

GroundShadeMoments GroundShadeMomentsOf(const FarFrames& frames, const FarFrames& reference,
                                        const Vector<uint8>& ground, const Mathematics::Vector3& eye, float height)
{
    struct Weighted
    {
        double Weight;
        double X;
        double Z;
    };
    Vector<Weighted> points;
    GroundShadeMoments moments;
    for (std::size_t index = 0; index < ground.size(); ++index)
    {
        if (ground[index] == 0u)
            continue;
        const double lit = LastFrameLuminance(reference, index);
        const double deficit = lit > 0.0 ? std::max(0.0, 1.0 - LastFrameLuminance(frames, index) / lit) : 0.0;
        moments.ShadedPixels += deficit > 0.0 ? 1u : 0u;
        const float x = static_cast<float>(index % kLitQuadViewSide);
        const float y = static_cast<float>(index / kLitQuadViewSide);
        const Mathematics::Vector3 alongX =
            GroundPointAt(x + 1.0f, y + 0.5f, eye, height) - GroundPointAt(x, y + 0.5f, eye, height);
        const Mathematics::Vector3 alongY =
            GroundPointAt(x + 0.5f, y + 1.0f, eye, height) - GroundPointAt(x + 0.5f, y, eye, height);
        const double area = Mathematics::Vector3::Cross(alongX, alongY).Length();
        const Mathematics::Vector3 point = GroundPointOf(index, eye, height);
        points.push_back({deficit * area, point.x, point.z});
        moments.Mass += deficit * area;
    }
    if (moments.Mass <= 0.0)
        return moments;
    for (const Weighted& point : points)
    {
        moments.CenterX += point.Weight * point.X / moments.Mass;
        moments.CenterZ += point.Weight * point.Z / moments.Mass;
    }
    double xx = 0.0;
    double xz = 0.0;
    double zz = 0.0;
    for (const Weighted& point : points)
    {
        const double dx = point.X - moments.CenterX;
        const double dz = point.Z - moments.CenterZ;
        xx += point.Weight * dx * dx / moments.Mass;
        xz += point.Weight * dx * dz / moments.Mass;
        zz += point.Weight * dz * dz / moments.Mass;
    }
    const double mean = 0.5 * (xx + zz);
    const double radius = std::sqrt(0.25 * (xx - zz) * (xx - zz) + xz * xz);
    moments.Spread1 = std::sqrt(mean + radius);
    moments.Spread2 = std::sqrt(std::max(mean - radius, 0.0));
    return moments;
}

// The moment form of the ground shadow: `compared` against `reference`, with `compared`'s centroid moved back by `shift`
// along X. Mass within kLitCrownBound of the reference's; centroid and both spreads within half of `cascadeTexel`. A run
// is valid where the reference holds at least kMinShadedGroundPixels shaded pixels.
void ExpectGroundShadeMomentsMatch(const GroundShadeMoments& compared, const GroundShadeMoments& reference, float shift,
                                   float cascadeTexel)
{
    ASSERT_GE(reference.ShadedPixels, kMinShadedGroundPixels) << "not valid: too few shaded ground pixels";
    const double halfTexel = 0.5 * cascadeTexel;
    EXPECT_LE(std::abs(compared.Mass - reference.Mass), kLitCrownBound * reference.Mass) << "the shade's mass";
    EXPECT_LE(std::hypot(compared.CenterX - shift - reference.CenterX, compared.CenterZ - reference.CenterZ),
              halfTexel)
        << "the shade's centroid";
    EXPECT_LE(std::abs(compared.Spread1 - reference.Spread1), halfTexel) << "the shade's larger spread";
    EXPECT_LE(std::abs(compared.Spread2 - reference.Spread2), halfTexel) << "the shade's smaller spread";
}

// The moments of two arms as one recorded line.
std::string DescribeGroundShadeMoments(const GroundShadeMoments& compared, const GroundShadeMoments& reference,
                                       float shift)
{
    return std::format("mass {:.4f} / {:.4f} m2 ({:+.4f}), centroid offset {:.1f} mm, spreads {:.1f} / {:.1f} mm and "
                       "{:.1f} / {:.1f} mm, shaded pixels {} / {}",
                       compared.Mass, reference.Mass,
                       reference.Mass > 0.0 ? (compared.Mass - reference.Mass) / reference.Mass : 0.0,
                       1000.0 * std::hypot(compared.CenterX - shift - reference.CenterX,
                                           compared.CenterZ - reference.CenterZ),
                       1000.0 * compared.Spread1, 1000.0 * reference.Spread1, 1000.0 * compared.Spread2,
                       1000.0 * reference.Spread2, compared.ShadedPixels, reference.ShadedPixels);
}

// The ground frame of the ground shadow test with the crown of `crownMesh` (the far rows when invalid) moved by `shift`
// along the ground's X. Without `crownCasts` the crown draws in the camera only: the mesh with Shadow Casting off, the
// far rows with their parts' casting off, so their far row casts nothing either. That frame is the crown's reference.
FarFrameSetup GroundShadowSetup(const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material, float shift,
                                bool crownCasts)
{
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.ChecksCardCast = true;
    shadows.CascadeResolution = kCrownCoarseCascadeResolution;
    shadows.PartsCast = crownCasts;
    FarFrameSetup setup = CrownSetup(file, crownMesh, material, kCrownSuns[2].Direction, kGroundEyeDirection, shadows);
    if (crownMesh.IsValid())
    {
        setup.Shapes.front().Matrix =
            Mathematics::MakeTranslation(LitQuadSphereCenter() + Mathematics::Vector3(shift, 0.0f, 0.0f));
        setup.Shapes.front().Casting = crownCasts ? Components::ShadowCasting::On : Components::ShadowCasting::Off;
    }
    FarFrameSetup::Shape ground;
    ground.Matrix = Mathematics::MakeTranslation(LitQuadSphereCenter() - Mathematics::Vector3(0.0f, kGroundDrop, 0.0f)) *
                    Mathematics::MakeScale(Mathematics::Vector3(kGroundRadius, kGroundThickness, kGroundRadius));
    ground.Color = Mathematics::Vector4(0.8f, 0.8f, 0.8f, 1.0f);
    ground.Casting = Components::ShadowCasting::Off;
    setup.Shapes.push_back(ground);
    return setup;
}

// The lit ground of a frame's ground pixels: their kLitGroundPercentile percentile.
double LitGroundOf(const GroundPixels& ground)
{
    Vector<double> sorted = ground.Luminance;
    std::sort(sorted.begin(), sorted.end());
    return sorted.empty() ? 0.0 : sorted[static_cast<std::size_t>(kLitGroundPercentile * (sorted.size() - 1u))];
}

// The run is void unless `frames` drew with the cascade 0 texel and light view-projection of `fit`, bit for bit: the
// cascade's texel size and origin.
void AssertSameCascadeFit(const FarFrames& frames, const FarFrames& fit, const char* name)
{
    ASSERT_TRUE(frames.Rendered && fit.Rendered) << name << ": a frame did not draw within the frame limit";
    ASSERT_EQ(frames.Cascade0Texel, fit.Cascade0Texel) << "void: the cascade's texel differs, " << name;
    ASSERT_EQ(std::memcmp(&frames.CascadeLightVP[0], &fit.CascadeLightVP[0], sizeof(Mathematics::Matrix4x4)), 0)
        << "void: the cascade's origin differs, " << name;
}

} // namespace

// In a cascade that holds the far row's card, the ground shade against each arm's frame with the crown's cast off has
// the mesh arm's mass within kLitCrownBound and its centroid and both spreads within half a cascade texel: the shadow's
// amount, place and spread match.
TEST_F(FarRepresentationGpu, TheGroundUnderAFarTreeIsShadowedAsUnderItsMesh)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "ground-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const FarFrameSetup farSetup = GroundShadowSetup(file, {}, material, 0.0f, true);
    const FarFrames far = RenderFarFrames(farSetup);
    const FarFrames mesh = RenderFarFrames(GroundShadowSetup(file, crownMesh, material, 0.0f, true));
    const FarFrames farReference = RenderFarFrames(GroundShadowSetup(file, {}, material, 0.0f, false));
    const FarFrames meshReference = RenderFarFrames(GroundShadowSetup(file, crownMesh, material, 0.0f, false));
    ASSERT_TRUE(far.Rendered && mesh.Rendered) << "the ground frames did not draw within the frame limit";
    ASSERT_TRUE(CascadeHoldsCasterAt(far, LitQuadSphereCenter())) << "no cascade holds the far row's card";
    AssertSameCascadeFit(farReference, far, "the far crown's reference");
    AssertSameCascadeFit(meshReference, mesh, "the mesh crown's reference");
    if (HasFatalFailure())
        return;

    const Mathematics::Vector3 eye = LitQuadSphereCenter() + kGroundEyeDirection * farSetup.EyeDistance;
    const Mathematics::Vector3 casterCenter = *farSetup.CasterCenter;
    const GroundPixels farGround = GroundPixelsOf(far, eye, casterCenter);
    const GroundPixels meshGround = GroundPixelsOf(mesh, eye, casterCenter);
    ASSERT_FALSE(meshGround.Luminance.empty()) << "the mesh arm shows no ground";
    const double litGround = LitGroundOf(meshGround);
    ASSERT_GT(litGround, kLitGroundFloor) << "the lit ground is too dark to show a shadow";

    // The ground's top face.
    const float groundTop = LitQuadSphereCenter().y - kGroundDrop + kGroundThickness;
    const Vector<uint8> compared = GroundInEvery({&far, &mesh, &farReference, &meshReference}, eye, casterCenter);
    const GroundShadeMoments farMoments = GroundShadeMomentsOf(far, farReference, compared, eye, groundTop);
    const GroundShadeMoments meshMoments = GroundShadeMomentsOf(mesh, meshReference, compared, eye, groundTop);
    RecordProperty("GroundShadowMoments", DescribeGroundShadeMoments(farMoments, meshMoments, 0.0f) +
                                              std::format(", cascade 0 texel {:.1f} mm", 1000.0f * mesh.Cascade0Texel));
    ExpectGroundShadeMomentsMatch(farMoments, meshMoments, 0.0f, mesh.Cascade0Texel);
}

// The noise floor of the ground shadow test: the mesh crown and the same crown moved by half a cascade texel along X
// differ only in the cascade's raster, and match in the moment form, the centroid taken in the frame that moves with
// the crown. The run is void unless both arms have the same cascade 0 texel and light view-projection.
TEST_F(FarRepresentationGpu, TheGroundShadowOfAMeshCrownMovedByHalfACascadeTexelMatchesInTheMomentForm)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "ground-control-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const FarFrameSetup placedSetup = GroundShadowSetup(file, crownMesh, material, 0.0f, true);
    const FarFrames placed = RenderFarFrames(placedSetup);
    ASSERT_TRUE(placed.Rendered) << "the crown at the test's place did not draw";
    const float shift = 0.5f * placed.Cascade0Texel;
    const FarFrames moved = RenderFarFrames(GroundShadowSetup(file, crownMesh, material, shift, true));
    const FarFrames placedReference = RenderFarFrames(GroundShadowSetup(file, crownMesh, material, 0.0f, false));
    const FarFrames movedReference = RenderFarFrames(GroundShadowSetup(file, crownMesh, material, shift, false));
    AssertSameCascadeFit(moved, placed, "the moved crown");
    AssertSameCascadeFit(placedReference, placed, "the placed crown's reference");
    AssertSameCascadeFit(movedReference, moved, "the moved crown's reference");
    if (HasFatalFailure())
        return;

    const Mathematics::Vector3 eye = LitQuadSphereCenter() + kGroundEyeDirection * placedSetup.EyeDistance;
    const Mathematics::Vector3 casterCenter = *placedSetup.CasterCenter;
    const GroundPixels placedGround = GroundPixelsOf(placed, eye, casterCenter);
    const GroundPixels movedGround = GroundPixelsOf(moved, eye, casterCenter);
    const double litGround = LitGroundOf(placedGround);
    ASSERT_GT(litGround, kLitGroundFloor) << "the lit ground is too dark to show a shadow";

    const float groundTop = LitQuadSphereCenter().y - kGroundDrop + kGroundThickness;
    const Vector<uint8> compared =
        GroundInEvery({&placed, &moved, &placedReference, &movedReference}, eye, casterCenter);
    const GroundShadeMoments movedMoments = GroundShadeMomentsOf(moved, movedReference, compared, eye, groundTop);
    const GroundShadeMoments placedMoments = GroundShadeMomentsOf(placed, placedReference, compared, eye, groundTop);
    RecordProperty("GroundShadowControlMoments", DescribeGroundShadeMoments(movedMoments, placedMoments, shift));
    ExpectGroundShadeMomentsMatch(movedMoments, placedMoments, shift, placed.Cascade0Texel);
}

namespace
{

// The eye's move on each frame of the strafe test: along the view's right.
constexpr float kStrafeMetresPerFrame = 0.01f;
constexpr uint32 kStrafeKeptFrames = 12u;
// The share of the crown's disc radius from which the band of the slope test starts: sin(46 degrees), the incidence on
// the far sphere past which a push of one texel without the slope term leaves taps of a 2-texel kernel shaded.
constexpr float kSlopeBandFrom = 0.719f;
constexpr uint32 kSlopeBandMinPixels = 200u;
// A sun along the view axis, in the view's axes: its light travels away from the eye.
const Mathematics::Vector3 kSunAlongTheView(0.0f, 0.0f, 1.0f);
// The wall behind the crown in the run that shows the camera draws no far quad: this far behind the crown's center.
constexpr float kMeshUnderCardWallDistance = 20.0f;

// The pixels of the last frame inside the crown's disc on screen whose depth is nearer than `depth` (reverse-Z: larger).
uint32 CrownDiscPixelsNearerThan(const FarFrames& frames, float depth)
{
    const float half = 0.5f * static_cast<float>(kLitQuadViewSide);
    const float discRadius = kCrownSphereRadius / (kCrownEyeDistance * kLitQuadTanHalfFov) * half;
    uint32 nearer = 0;
    for (uint32 y = 0; y < kLitQuadViewSide; ++y)
        for (uint32 x = 0; x < kLitQuadViewSide; ++x)
        {
            const float dx = static_cast<float>(x) - static_cast<float>(frames.QuadPixel.first);
            const float dy = static_cast<float>(y) - static_cast<float>(frames.QuadPixel.second);
            if (dx * dx + dy * dy <= discRadius * discRadius && frames.DepthAt({x, y}) > depth)
                ++nearer;
        }
    return nearer;
}

} // namespace

// A cascade that holds a far row's card stays cached while the camera strafes: with the cache on, no cascade renders
// after the first kept frame; with the cascades drawn on every frame, no texel of them changes. The card turns to the
// light, so its shape does not follow the eye.
TEST_F(FarRepresentationGpu, ACascadeThatHoldsAFarCardStaysCachedWhileTheCameraStrafes)
{
    const char* cacheSwitch = std::getenv("GE_SHADOW_STATIC_CACHE");
    ASSERT_TRUE(cacheSwitch == nullptr || std::string_view(cacheSwitch) != "0") << "the cascade cache is off";
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "strafe-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const Mathematics::Vector3 eyeDirection(0.0f, 0.0f, -1.0f);
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.CascadeResolution = kCrownCoarseCascadeResolution;
    const LitQuadViewAxes view = LitQuadViewAxesFor(eyeDirection * -1.0f);

    FarFrameSetup cached = CrownSetup(file, {}, material, kCrownSuns[0].Direction, eyeDirection, shadows);
    cached.KeptFrames = kStrafeKeptFrames;
    cached.EyeStrafePerFrame = view.Right * kStrafeMetresPerFrame;
    cached.CountsCascadeRenders = true;
    FarFrameSetup redrawn = cached;
    redrawn.ReadsCascades = true;

    const FarFrames cachedFrames = RenderFarFrames(cached);
    const FarFrames redrawnFrames = RenderFarFrames(redrawn);
    ASSERT_TRUE(cachedFrames.Rendered && redrawnFrames.Rendered) << "the strafe did not draw within the frame limit";
    ASSERT_TRUE(CascadeHoldsCasterAt(redrawnFrames, LitQuadSphereCenter())) << "no cascade holds the far row's card";
    for (const FarFrames* arm : {&cachedFrames, &redrawnFrames})
        for (const uint64 hash : arm->LightMatrixHashes)
            ASSERT_EQ(hash, arm->LightMatrixHashes.front()) << "a cascade refit during the strafe";
    for (const uint64 evaluations : cachedFrames.CascadeEvaluations)
        ASSERT_GT(evaluations, 0u) << "the cascade cache evaluated no cascade in a kept frame";

    std::string renders;
    for (const uint64 count : cachedFrames.CascadeRenders)
        renders += std::format("{} ", count);
    std::string changed;
    for (const uint64 count : redrawnFrames.CascadeTexelsChanged)
        changed += std::format("{} ", count);
    RecordProperty("StrafeCascadeRenders", renders);
    RecordProperty("StrafeCascadeTexelsChanged", changed);
    for (std::size_t frame = 1; frame < cachedFrames.CascadeRenders.size(); ++frame)
        EXPECT_EQ(cachedFrames.CascadeRenders[frame], 0u) << "a cascade rendered again in kept frame " << frame;
    for (std::size_t frame = 0; frame < redrawnFrames.CascadeTexelsChanged.size(); ++frame)
        EXPECT_EQ(redrawnFrames.CascadeTexelsChanged[frame], 0u)
            << "the card in the cascade moved with the eye, kept frame " << frame + 1u;
}

// A scene with no far row: the cascade texels that its casters write and a hash of cascade 0, recorded so that two
// builds can be compared. It asserts only that the frame drew.
TEST_F(FarRepresentationGpu, TheCascadesOfASceneWithNoFarRowAreRecorded)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "no-far-row-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.CascadeResolution = kCrownCoarseCascadeResolution;
    FarFrameSetup setup =
        CrownSetup(file, crownMesh, material, kCrownSuns[0].Direction, Mathematics::Vector3(0.0f, 0.0f, -1.0f), shadows);
    setup.ReadsCascades = true;
    const FarFrames frames = RenderFarFrames(setup);
    ASSERT_TRUE(frames.Rendered);
    ASSERT_FALSE(frames.CascadeTexelsWritten.empty());
    const std::size_t layer = static_cast<std::size_t>(frames.ShadowResolution) * frames.ShadowResolution;
    ASSERT_GE(frames.LastCascades.size(), layer);
    RecordProperty("NoFarRowCascades",
                   std::format("written {}, cascade 0 hash {:016x}", frames.CascadeTexelsWritten.back(),
                               Hashing::Fnv1a64(frames.LastCascades.data(), layer * sizeof(float))));
}

// The rim of a far crown, under a sun along the view, in a cascade that holds its card: where the crown's shell turns
// away from the sun by more than 46 degrees, a push of one texel alone leaves the card shading its own crown. With the
// caster slope rule the far rim is lit as the mesh's rim, within kLitCrownBound of the mesh crown's luminance.
TEST_F(FarRepresentationGpu, TheRimOfAFarCrownIsLitAsItsMeshWhereTheCardsShellTurnsFromTheSun)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "rim-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const Mathematics::Vector3 eyeDirection(0.0f, 0.0f, -1.0f);
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.CascadeResolution = kCrownCoarseCascadeResolution;
    CrownShadows checked = shadows;
    checked.ChecksCardCast = true;
    const FarFrames far = RenderFarFrames(CrownSetup(file, {}, material, kSunAlongTheView, eyeDirection, checked));
    const FarFrames mesh = RenderFarFrames(CrownSetup(file, crownMesh, material, kSunAlongTheView, eyeDirection, shadows));
    ASSERT_TRUE(far.Rendered && mesh.Rendered);
    ASSERT_TRUE(CascadeHoldsCasterAt(far, LitQuadSphereCenter())) << "no cascade holds the far row's card";
    uint32 farBandPixels = 0;
    uint32 meshBandPixels = 0;
    uint32 meshPixels = 0;
    const double farBand = CrownLuminance(far, farBandPixels, kSlopeBandFrom);
    const double meshBand = CrownLuminance(mesh, meshBandPixels, kSlopeBandFrom);
    const double meshWhole = CrownLuminance(mesh, meshPixels);
    RecordProperty("RimBand", std::format("mesh {:.5f} ({} px), far {:.5f} ({} px), mesh crown {:.5f}, difference "
                                          "{:+.4f}",
                                          meshBand, meshBandPixels, farBand, farBandPixels, meshWhole,
                                          meshWhole > 0.0 ? (farBand - meshBand) / meshWhole : 0.0));
    ASSERT_GE(farBandPixels, kSlopeBandMinPixels) << "the far crown's rim band holds too few pixels";
    ASSERT_GE(meshBandPixels, kSlopeBandMinPixels) << "the mesh crown's rim band holds too few pixels";
    ASSERT_GT(meshWhole, 0.0) << "the mesh crown is black";
    EXPECT_LE(std::abs((farBand - meshBand) / meshWhole), kLitCrownBound)
        << "the far crown's rim is shaded unlike its mesh's";
}

// The mesh crown under its far row's card is lit as under its own mesh, within kLitCrownBound, at four suns and two
// eyes in the coarse cascade. At 10 m the global bias of +1 keeps the camera at the mesh (29 px over the budget edge of
// 22.75 px), and a caster detail of 0.25 takes every cascade under it to the card.
TEST_F(FarRepresentationGpu, AMeshCrownUnderItsFarCardIsLitAsUnderItsMesh)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "mesh-under-card-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const struct
    {
        std::string Label;
        Mathematics::Vector3 EyeDirection;
    } eyes[] = {{"MeshUnderCard", Mathematics::Vector3(0.0f, 0.0f, -1.0f)},
                {"MeshUnderCardBetweenFrames", BetweenFramesEyeDirection()}};
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.FarCaster = crownMesh;
    shadows.MeshUnderCard = true;
    shadows.ChecksCardCast = true;
    shadows.CascadeResolution = kCrownCoarseCascadeResolution;
    shadows.GlobalLodBias = 1.0f;
    shadows.ShadowCasterDetail = LodProjectSettings::kMinShadowCasterDetail;
    for (const auto& eye : eyes)
    {
        // The far rows alone in front of a wall: no pixel nearer than the crown sphere's far side, so the camera drew no
        // far quad.
        CrownShadows cardOnly = shadows;
        cardOnly.FarCaster = {};
        FarFrameSetup cardSetup = CrownSetup(file, {}, material, kCrownSuns[0].Direction, eye.EyeDirection, cardOnly);
        FarFrameSetup::Shape wall;
        wall.Matrix =
            Mathematics::MakeTranslation(LitQuadSphereCenter() - eye.EyeDirection * kMeshUnderCardWallDistance) *
            Mathematics::MakeScale(Mathematics::Vector3(kWallRadius, kWallRadius, kGroundThickness));
        wall.Casting = Components::ShadowCasting::Off;
        cardSetup.Shapes.push_back(wall);
        const FarFrames camera = RenderFarFrames(cardSetup);
        ASSERT_TRUE(camera.Rendered) << "the far rows before the wall did not draw, " << eye.Label;
        ASSERT_EQ(CrownDiscPixelsNearerThan(camera, LitQuadDepthOfDistance(kCrownEyeDistance + kCrownSphereRadius)), 0u)
            << "the camera drew the far quad, " << eye.Label;

        double meshLuminance[4] = {};
        double underCard[4] = {};
        MeasureCrown(file, crownMesh, material, eye.EyeDirection, shadows, eye.Label, meshLuminance, underCard);
        if (HasFatalFailure())
            return;
        for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
            EXPECT_LE(std::abs((underCard[sun] - meshLuminance[sun]) / meshLuminance[0]), kLitCrownBound)
                << "the mesh crown under its card is shadowed unlike under its mesh, " << eye.Label << ", sun "
                << kCrownSuns[sun].Name;
    }
}

namespace
{

// The far canopy's luminance with map 3 must exceed the same far canopy without it by at least this, under the sun
// from behind. Set before the first run: half of the transmission term's floor alone, GE_SSS_AMBIENT 0.04 x the share
// 0.6 x the leaf color's luminance 0.41 x the sun's 3, which every transmitting pixel gets whatever its angle.
constexpr double kTransmissionMargin = 0.015;
constexpr float kTransmissiveThickness = 0.6f;

} // namespace

// A canopy whose leaves let light through (Subsurface, thickness 0.6) bakes map 3, and its far material sets
// farTransmission to 1 and binds map 3. Lit from behind, the far canopy with map 3 is brighter than the same far canopy
// without it by kTransmissionMargin: the light through the leaves reaches the far quad at run time.
TEST_F(FarRepresentationGpu, AFarCanopyThatLetsLightThroughGlowsWhenLitFromBehind)
{
    MaterialDocument document = CardDocument(1.0f);
    document.properties["enableSubsurface"] = true;
    document.properties["thickness"] = kTransmissiveThickness;
    const GUID material = RegisterMaterial(document);
    const FarBakeRequest request =
        RequestForModel(CrownMesh(1.0f), material, kCrownSphereRadius, s_Workspace / "transmissive-canopy.gefar");
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, request.Model, request.Combination, &request.Key, file),
              FarFormStatus::Hit);
    ASSERT_FALSE(file.Maps.Map3.empty()) << "a canopy that lets light through baked no map 3";

    std::string error;
    const std::unique_ptr<FarFormMaterial> farMaterial =
        FarFormMaterial::Create(*m_Services, request.Model, 9u, FarFormMaterialUse::Check, file.Layout, file.Maps,
                                error);
    ASSERT_NE(farMaterial, nullptr) << error;
    const Material* registered = m_Services->Materials().Registry().Find(farMaterial->GetGuid());
    ASSERT_NE(registered, nullptr);
    // An int property keeps its bits in the float lane that GetFloat reads.
    EXPECT_EQ(std::bit_cast<int32_t>(registered->GetFloat(HashStringId("farTransmission"))), 1);
    EXPECT_TRUE(registered->GetTexture(HashStringId(FarFormMaterial::kMap3Slot)).IsValid()) << "map 3 is not bound";

    FarFormFile opaque = file;
    opaque.Maps.Map3.clear();
    // Only the draw material of the form with map 3 compiles the subsurface term; the form without it runs none.
    for (const FarFormFile* form : {&file, &opaque})
    {
        const uint64 identity = form == &file ? 10u : 11u;
        const std::unique_ptr<FarFormMaterial> draw = FarFormMaterial::Create(
            *m_Services, request.Model, identity, FarFormMaterialUse::Draw, form->Layout, form->Maps, error);
        ASSERT_NE(draw, nullptr) << error;
        const Material* drawn = m_Services->Materials().Registry().Find(draw->GetGuid());
        ASSERT_NE(drawn, nullptr);
        EXPECT_EQ(HasKeyword(drawn->GetVariantKey().materialKeywords, MaterialKeyword::Subsurface), form == &file)
            << (form == &file ? "the far material of a form with map 3 does not compile Subsurface"
                               : "the far material of a form without map 3 compiles Subsurface");
    }
    const Mathematics::Vector3 eyeDirection(0.0f, 0.0f, -1.0f);
    const Mathematics::Vector3& behind = kCrownSuns[3].Direction;
    const FarFrames through = RenderFarFrames(CrownSetup(file, {}, material, behind, eyeDirection, CrownShadows{}));
    const FarFrames shut = RenderFarFrames(CrownSetup(opaque, {}, material, behind, eyeDirection, CrownShadows{}));
    ASSERT_TRUE(through.Rendered) << "the far canopy with map 3 did not draw within the frame limit";
    ASSERT_TRUE(shut.Rendered) << "the far canopy without map 3 did not draw within the frame limit";
    uint32 throughPixels = 0;
    uint32 shutPixels = 0;
    const double withMap = CrownLuminance(through, throughPixels);
    const double withoutMap = CrownLuminance(shut, shutPixels);
    RecordProperty("CanopyLitFromBehind", std::format("with map 3 {:.5f} ({} px), without {:.5f} ({} px)", withMap,
                                                      throughPixels, withoutMap, shutPixels));
    ASSERT_GT(throughPixels, 0u);
    EXPECT_GE(withMap - withoutMap, kTransmissionMargin) << "the light through the leaves does not reach the far quad";
}

namespace FarRepresentationGpuTesting
{

// The state of a crown frame: what the camera draws (the crown's mesh or its far form) and what the cascade at the
// crown holds (the parts, through the crown's mesh as their stand-in, or the far row's card).
enum class CanopyState : uint32
{
    MeshUnderMesh,
    FarUnderParts,
    FarUnderCard,
    MeshUnderCard
};
constexpr std::size_t kCanopyStates = 4u;

// A cascade setting of the single-edge pair tests: the cascades' resolution, and whether a run is valid only where the
// cascade 0 texel at the crown is at least one screen pixel (the setting of the shadowed crown test).
struct CanopySetting
{
    const char* Name;
    uint32 Resolution;
    bool TexelOverScreenPixel;
};

// The luminance of each state at each sun with shadows, and of the mesh and the far crown at each sun without them.
struct CanopyStates
{
    double Shadowed[kCanopyStates][4]{};
    double MeshUnshadowed[4]{};
    double FarUnshadowed[4]{};
};

} // namespace FarRepresentationGpuTesting

namespace
{

// The texel-edge setting of the single-edge pair tests: the finest power of two whose cascade 0 texel at the crown stays
// over the far form's match, the far sphere's radius over 45.5 texels (49.7 mm), at every sun: 58.6 to 85.9 mm.
constexpr uint32 kTexelEdgeCascadeResolution = 128u;
const CanopySetting kCanopySettings[2] = {{"CoarseCascade", kCrownCoarseCascadeResolution, true},
                                          {"TexelEdgeCascade", kTexelEdgeCascadeResolution, false}};
const char* const kCanopyStateNames[kCanopyStates] = {"MeshUnderMesh", "FarUnderParts", "FarUnderCard",
                                                      "MeshUnderCard"};

// The crown frame of `state` under `sunInView` at `setting`. The far arms read their cascades.
FarFrameSetup CanopyStateSetup(CanopyState state, const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material,
                               const Mathematics::Vector3& sunInView, const Mathematics::Vector3& eyeDirection,
                               const CanopySetting& setting)
{
    CrownShadows shadows;
    shadows.Casts = true;
    shadows.CascadeResolution = setting.Resolution;
    shadows.ChecksCardCast = true;
    if (state == CanopyState::FarUnderParts)
    {
        shadows.PartsCast = false;
        shadows.FarCaster = crownMesh;
    }
    if (state == CanopyState::MeshUnderCard)
    {
        shadows.MeshUnderCard = true;
        shadows.FarCaster = crownMesh;
        shadows.GlobalLodBias = 1.0f;
        shadows.ShadowCasterDetail = LodProjectSettings::kMinShadowCasterDetail;
    }
    const MeshGPUHandle cameraMesh = state == CanopyState::MeshUnderMesh ? crownMesh : MeshGPUHandle{};
    return CrownSetup(file, cameraMesh, material, sunInView, eyeDirection, shadows);
}

} // namespace

// The four states of the crown at four suns from `eyeDirection` at `setting`, recorded under `label` with their shade
// shares. Valid where every frame drew at the setting's resolution, each state's cascade holds a caster at the crown,
// the parts' state without the stand-in holds none, and the camera draws no far quad under the mesh state's knobs.
void FarRepresentationGpu::MeasureCanopyStates(const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material,
                                               const Mathematics::Vector3& eyeDirection, const CanopySetting& setting,
                                               const std::string& label, CanopyStates& states)
{
    const Mathematics::Vector3 center = LitQuadSphereCenter();
    for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
    {
        const Mathematics::Vector3& sunInView = kCrownSuns[sun].Direction;
        const FarFrames meshUnshadowed =
            RenderFarFrames(CrownSetup(file, crownMesh, material, sunInView, eyeDirection, CrownShadows{}));
        const FarFrames farUnshadowed =
            RenderFarFrames(CrownSetup(file, {}, material, sunInView, eyeDirection, CrownShadows{}));
        ASSERT_TRUE(meshUnshadowed.Rendered && farUnshadowed.Rendered)
            << label << ": the crown without shadows did not draw, sun " << kCrownSuns[sun].Name;
        uint32 pixels = 0;
        states.MeshUnshadowed[sun] = CrownLuminance(meshUnshadowed, pixels);
        states.FarUnshadowed[sun] = CrownLuminance(farUnshadowed, pixels);
        for (std::size_t state = 0; state < kCanopyStates; ++state)
        {
            const CanopyState kind = static_cast<CanopyState>(state);
            const std::string name = label + kCanopyStateNames[state] + kCrownSuns[sun].Name;
            const FarFrames frames = RenderFarFrames(
                CanopyStateSetup(kind, file, crownMesh, material, sunInView, eyeDirection, setting));
            ASSERT_TRUE(frames.Rendered) << name << " did not draw within the frame limit";
            ASSERT_EQ(frames.ShadowResolution, setting.Resolution) << name << ": the cascades kept another resolution";
            if (setting.TexelOverScreenPixel)
                ASSERT_GE(frames.Cascade0Texel, kCrownScreenPixel)
                    << name << ": cascade 0's texel is under one screen pixel at the crown";
            if (kind != CanopyState::MeshUnderMesh)
                ASSERT_TRUE(CascadeHoldsCasterAt(frames, center)) << name << ": no cascade holds a caster at the crown";
            uint32 statePixels = 0;
            states.Shadowed[state][sun] = CrownLuminance(frames, statePixels);
            ASSERT_GT(statePixels, 0u) << name << " shows no crown pixel";
            const bool meshInCamera = kind == CanopyState::MeshUnderMesh || kind == CanopyState::MeshUnderCard;
            const double unshadowed = meshInCamera ? states.MeshUnshadowed[sun] : states.FarUnshadowed[sun];
            RecordProperty(name, std::format("{:.5f} ({} px), without shadows {:.5f}, shade share {:.3f}, cascade 0 "
                                             "texel {:.1f} mm, far sphere radius over it {:.1f}",
                                             states.Shadowed[state][sun], statePixels, unshadowed,
                                             unshadowed > 0.0 ? 1.0 - states.Shadowed[state][sun] / unshadowed : 0.0,
                                             1000.0f * frames.Cascade0Texel,
                                             file.Layout.SphereRadius / std::max(frames.Cascade0Texel, 1e-6f)));
        }
    }

    // The far crown under the parts casts nothing of its own: without the stand-in its cascade holds no caster there.
    FarFrameSetup partsOnly = CanopyStateSetup(CanopyState::FarUnderParts, file, crownMesh, material,
                                               kCrownSuns[0].Direction, eyeDirection, setting);
    partsOnly.Shapes.clear();
    const FarFrames noStandIn = RenderFarFrames(partsOnly);
    ASSERT_TRUE(noStandIn.Rendered) << label << ": the far rows without the stand-in did not draw";
    ASSERT_FALSE(CascadeHoldsCasterAt(noStandIn, center))
        << label << ": the far row casts although its parts cast nothing";

    // The far rows alone in front of a wall, with the knobs of the mesh under the card: no pixel nearer than the crown
    // sphere's far side, so there the camera draws no far quad.
    FarFrameSetup cardOnly = CanopyStateSetup(CanopyState::MeshUnderCard, file, crownMesh, material,
                                              kCrownSuns[0].Direction, eyeDirection, setting);
    cardOnly.Shapes.clear();
    FarFrameSetup::Shape wall;
    wall.Matrix = Mathematics::MakeTranslation(center - eyeDirection * kMeshUnderCardWallDistance) *
                  Mathematics::MakeScale(Mathematics::Vector3(kWallRadius, kWallRadius, kGroundThickness));
    wall.Casting = Components::ShadowCasting::Off;
    cardOnly.Shapes.push_back(wall);
    const FarFrames camera = RenderFarFrames(cardOnly);
    ASSERT_TRUE(camera.Rendered) << label << ": the far rows before the wall did not draw";
    ASSERT_EQ(CrownDiscPixelsNearerThan(camera, LitQuadDepthOfDistance(kCrownEyeDistance + kCrownSphereRadius)), 0u)
        << label << ": the camera drew the far quad under the knobs of the mesh under the card";
    ASSERT_GT(states.Shadowed[0][0], 0.0) << label << ": the front-lit mesh crown under its mesh is black";
}

// At the border between a parts cascade and a card cascade, the far crown under its card is lit as under its parts (the
// crown's mesh as their stand-in, the far row casting nothing), within kLitCrownBound of the mesh crown's front-lit
// luminance, at four suns and two eyes, in the coarse cascade and at the texel edge.
TEST_F(FarRepresentationGpu, AFarCrownUnderItsCardIsLitAsUnderItsMeshParts)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "card-against-parts-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const struct
    {
        std::string Label;
        Mathematics::Vector3 EyeDirection;
    } eyes[] = {{"CardAgainstParts", Mathematics::Vector3(0.0f, 0.0f, -1.0f)},
                {"CardAgainstPartsBetweenFrames", BetweenFramesEyeDirection()}};
    constexpr std::size_t kMesh = static_cast<std::size_t>(CanopyState::MeshUnderMesh);
    constexpr std::size_t kParts = static_cast<std::size_t>(CanopyState::FarUnderParts);
    constexpr std::size_t kCard = static_cast<std::size_t>(CanopyState::FarUnderCard);
    for (const CanopySetting& setting : kCanopySettings)
        for (const auto& eye : eyes)
        {
            CanopyStates states;
            const std::string label = eye.Label + setting.Name;
            MeasureCanopyStates(file, crownMesh, material, eye.EyeDirection, setting, label, states);
            if (HasFatalFailure())
                return;
            for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
            {
                const double difference =
                    (states.Shadowed[kCard][sun] - states.Shadowed[kParts][sun]) / states.Shadowed[kMesh][0];
                RecordProperty(label + "Difference" + kCrownSuns[sun].Name, std::format("{:+.4f}", difference));
                EXPECT_LE(std::abs(difference), kLitCrownBound)
                    << "the far crown under its card is lit unlike under its parts, " << label << ", sun "
                    << kCrownSuns[sun].Name;
            }
        }
}

// Across the camera's switch inside a card cascade, the far crown and the mesh crown under the card are lit alike,
// within kLitCrownBound of the mesh crown's front-lit luminance, at four suns and two eyes, in both settings. At 10 m a
// global bias of +1 keeps the camera's mesh, and a caster detail of 0.25 keeps the cascade's card.
TEST_F(FarRepresentationGpu, AFarCrownAndAMeshCrownUnderTheCardAreLitAlike)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarFormFile file;
    MeshGPUHandle crownMesh{};
    BakeCrown(material, s_Workspace / "far-against-mesh-under-card-crown.gefar", 1.0f, file, crownMesh);
    if (HasFatalFailure())
        return;
    const struct
    {
        std::string Label;
        Mathematics::Vector3 EyeDirection;
    } eyes[] = {{"FarAgainstMeshUnderCard", Mathematics::Vector3(0.0f, 0.0f, -1.0f)},
                {"FarAgainstMeshUnderCardBetweenFrames", BetweenFramesEyeDirection()}};
    constexpr std::size_t kMesh = static_cast<std::size_t>(CanopyState::MeshUnderMesh);
    constexpr std::size_t kCard = static_cast<std::size_t>(CanopyState::FarUnderCard);
    constexpr std::size_t kMeshUnderCard = static_cast<std::size_t>(CanopyState::MeshUnderCard);
    for (const CanopySetting& setting : kCanopySettings)
        for (const auto& eye : eyes)
        {
            CanopyStates states;
            const std::string label = eye.Label + setting.Name;
            MeasureCanopyStates(file, crownMesh, material, eye.EyeDirection, setting, label, states);
            if (HasFatalFailure())
                return;
            for (std::size_t sun = 0; sun < std::size(kCrownSuns); ++sun)
            {
                const double difference =
                    (states.Shadowed[kCard][sun] - states.Shadowed[kMeshUnderCard][sun]) / states.Shadowed[kMesh][0];
                RecordProperty(label + "Difference" + kCrownSuns[sun].Name, std::format("{:+.4f}", difference));
                EXPECT_LE(std::abs(difference), kLitCrownBound)
                    << "the far crown and the mesh crown under the card are lit unlike, " << label << ", sun "
                    << kCrownSuns[sun].Name;
            }
        }
}
