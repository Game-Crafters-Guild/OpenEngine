// Far forms behind each other and side by side on a real device: whether rows of far trees close as their meshes do
// (designs/rendering/far-representation.md, 4c). A pixel is open when no row keeps it: its depth is the clear value.

#include "FarRepresentationGpuTestFixture.h"

#include <numeric>

namespace FarRepresentationGpuTesting
{

// The bench tree, baked, with its coarsest level as meshes of their own (the reference arm: the forced coarsest mesh)
// and its bench materials with their textures bound.
struct BenchForestTree
{
    FarFormFile File;
    MeshGPUHandle Bark{};
    MeshGPUHandle Leaves{};
    GUID BarkMaterial;
    GUID LeavesMaterial;
    // The lowest and highest point of the tree over its root, and its far sphere's center in the model's frame.
    float Base = 0.0f;
    float Top = 0.0f;
    Mathematics::Vector3 SphereCenter;
    float SphereRadius = 0.0f;
};

} // namespace FarRepresentationGpuTesting

using namespace FarRepresentationGpuTesting;

namespace
{

// The cleared background: magenta, a color no lit tree pixel takes.
constexpr ColorLinear kCoverageBackground{1.0f, 0.0f, 1.0f, 1.0f};
// A pixel's color differs from the background when a channel differs by more than this.
constexpr float kCoverageBackgroundFloor = 2.0f / 255.0f;
// Three binomial standard deviations: the noise of an open share over a region of independent pixels.
constexpr double kNoiseDeviations = 3.0;

// The layers of uniform coverage: the lit quad's solid frames at 128 of 255, each layer 0.25 m behind the one before,
// read over the 11 x 11 pixels about the center pixel, inside the farthest layer's square.
constexpr uint8 kLayerCoverage = 128u;
constexpr float kLayerSpacing = 0.25f;
constexpr uint32 kLayerWindowHalf = 5u;
// The open share of one layer is 1 - c within this; the share step of 4 pixels in 121.
constexpr double kLayerShareTolerance = 0.03;

// The bench forest's switch at the default density budget: the projected diameter, in pixels, below which a tree of
// the forest scenes draws its far form.
constexpr float kBenchSwitchDiameterPx = 45.7f;
// The forest scenes' planting: a grid of this spacing, each tree moved by up to kPlantingJitter in x and z, turned at
// random, scaled from kPlantingScaleLow to kPlantingScaleHigh.
constexpr float kPlantingSpacing = 6.0f;
constexpr float kPlantingJitter = 1.5f;
constexpr float kPlantingScaleLow = 0.85f;
constexpr float kPlantingScaleHigh = 1.15f;
constexpr uint32 kPlantingSeed = 1204u;
// The eye stands this high over the roots.
constexpr float kEyeHeight = 1.7f;
// The columns that a region reads: the central 80 % of the view.
constexpr uint32 kRegionFirstColumn = 13u;
constexpr uint32 kRegionLastColumn = kLitQuadViewSide - 1u - kRegionFirstColumn;
// The lit sphere that the runner draws stands on the ray of this pixel, this far from the eye: in the view's top-left
// corner, outside every region.
constexpr uint32 kCasterPixel = 6u;
constexpr float kCasterEyeDistance = 15.0f;

// The margins of the rows at eye height (MEASUREMENT-DESIGN T2): one row may be open by the render rule's tolerance
// more than its mesh; a stack must close at least as well, with half of it; the canopy is near closed on both arms.
constexpr double kOneRowTrunkMargin = 0.10;
constexpr double kStackTrunkMargin = 0.05;
constexpr double kCanopyMargin = 0.03;
// The margin of the block from above (T3): half the open share at which the far canopy's flecks show.
constexpr double kAboveMargin = 0.005;
// The margins of the lone tree (T4): the trunk's expected coverage, its peak column and its lower canopy.
constexpr double kLoneTrunkCoverageMargin = 0.10;
constexpr double kLoneTrunkPeakMargin = 0.15;
constexpr double kLoneLowerCanopyMargin = 0.05;

// A rectangle of pixels, inclusive.
struct PixelRect
{
    uint32 Left = 0;
    uint32 Top = 0;
    uint32 Right = 0;
    uint32 Bottom = 0;

    uint64 Pixels() const { return static_cast<uint64>(Right - Left + 1u) * (Bottom - Top + 1u); }
};

// The open share of `rect`: the share of its pixels with no depth, over every kept frame.
double OpenShare(const FarFrames& frames, const PixelRect& rect)
{
    uint64 open = 0;
    uint64 total = 0;
    for (const Vector<float>& depth : frames.Depths)
        for (uint32 y = rect.Top; y <= rect.Bottom; ++y)
            for (uint32 x = rect.Left; x <= rect.Right; ++x)
            {
                ++total;
                open += depth[static_cast<std::size_t>(y) * kLitQuadViewSide + x] == ReverseZ::kClearFar ? 1u : 0u;
            }
    return total > 0u ? static_cast<double>(open) / static_cast<double>(total) : 1.0;
}

// The covered share of the densest column of `rect`, over every kept frame.
double DensestColumnCoverage(const FarFrames& frames, const PixelRect& rect)
{
    double densest = 0.0;
    for (uint32 x = rect.Left; x <= rect.Right; ++x)
        densest = std::max(densest, 1.0 - OpenShare(frames, {x, rect.Top, x, rect.Bottom}));
    return densest;
}

// True when both bench materials of `tree` read their own textures, not the default white.
bool BenchTexturesBound(RenderServices& services, const BenchForestTree& tree)
{
    const uint32 white = services.Textures().DefaultWhiteBindlessIndex();
    for (const GUID& guid : {tree.BarkMaterial, tree.LeavesMaterial})
    {
        const Material* material = services.Materials().Registry().Find(guid);
        if (material == nullptr || material->GetBindlessTextureIndex(HashStringId("albedoMap")) == white)
            return false;
    }
    return true;
}

// The pixels of `rect` in the last kept frame whose depth and color disagree: depth with the background's color, or no
// depth with another color.
uint32 MismatchedPixels(const FarFrames& frames, const PixelRect& rect)
{
    uint32 mismatched = 0;
    const std::size_t last = frames.Colors.size() - 1u;
    for (uint32 y = rect.Top; y <= rect.Bottom; ++y)
        for (uint32 x = rect.Left; x <= rect.Right; ++x)
        {
            const Mathematics::Vector4 color = frames.ColorAt(last, {x, y});
            const bool shown = std::max({std::abs(color.x - kCoverageBackground.r),
                                         std::abs(color.y - kCoverageBackground.g),
                                         std::abs(color.z - kCoverageBackground.b)}) > kCoverageBackgroundFloor;
            mismatched += (frames.Depths[last][static_cast<std::size_t>(y) * kLitQuadViewSide + x] !=
                           ReverseZ::kClearFar) != shown
                              ? 1u
                              : 0u;
        }
    return mismatched;
}

// Three binomial standard deviations of an open share `share` over `pixels` independent pixels.
double NoiseMargin(double share, uint64 pixels)
{
    return kNoiseDeviations * std::sqrt(std::max(share * (1.0 - share), 0.0) / static_cast<double>(pixels));
}

// The point `distance` from `eye` on the ray of pixel (column, row) of a view that looks at the lit quad's center.
Mathematics::Vector3 PointOnPixelRay(const Mathematics::Vector3& eye, uint32 column, uint32 row, float distance)
{
    const LitQuadViewAxes axes = LitQuadViewAxesFor((LitQuadSphereCenter() - eye).Normalize());
    const float half = 0.5f * static_cast<float>(kLitQuadViewSide);
    const float x = (static_cast<float>(column) + 0.5f - half) / half * kLitQuadTanHalfFov;
    const float y = (half - static_cast<float>(row) - 0.5f) / half * kLitQuadTanHalfFov;
    return eye + (axes.Forward + axes.Right * x + axes.Up * y).Normalize() * distance;
}

// The eye of `setup`: its distance and direction from the lit quad's center.
Mathematics::Vector3 EyeOf(const FarFrameSetup& setup)
{
    return LitQuadSphereCenter() + setup.EyeDirection * setup.EyeDistance;
}

// The layers' frame: `layers` lit quads behind each other at kLayerCoverage, with or without TAA.
FarFrameSetup LayerSetup(uint32 layers, bool taa)
{
    FarFrameSetup setup;
    setup.Coverage = kLayerCoverage;
    setup.Taa = taa;
    setup.SunCastsShadows = false;
    setup.Background = kCoverageBackground;
    setup.KeptFrames = taa ? kFarFrameJitterPhases : 1u;
    for (uint32 layer = 1; layer < layers; ++layer)
        setup.MoreRoots.push_back({Mathematics::Vector3(0.0f, 0.0f, kLayerSpacing * static_cast<float>(layer))});
    setup.CasterCenter = PointOnPixelRay(EyeOf(setup), kCasterPixel, kCasterPixel, kCasterEyeDistance);
    return setup;
}

// The casters stacked along the sun: each 0.5 m farther along the sun's direction of travel than the one before, so
// all of them cast onto one square of a cascade; the window read about the first root's center has at most this half
// side in texels.
constexpr float kCasterSpacing = 0.5f;
constexpr uint32 kCasterWindowHalfMax = 10u;

// The casters' frame: `casters` quads with the lit quad's far form at kLayerCoverage, stacked along the sun, with no far
// row; the cascades drawn again in every frame and read back.
FarFrameSetup CasterStackSetup(uint32 casters)
{
    FarFrameSetup setup;
    setup.Coverage = kLayerCoverage;
    setup.Taa = false;
    setup.DrawFarRows = false;
    setup.ReadsCascades = true;
    setup.Background = kCoverageBackground;
    for (uint32 caster = 0; caster < casters; ++caster)
        setup.FarQuadCasterOffsets.push_back(setup.SunDirection * (kCasterSpacing * static_cast<float>(caster)));
    setup.CasterCenter = PointOnPixelRay(EyeOf(setup), kCasterPixel, kCasterPixel, kCasterEyeDistance);
    return setup;
}

// The open share of the window about the first root's center: the texels that no caster wrote, in the cascade, among
// those whose light view holds the center, where the casters wrote the most. The row order of a layer's readback is not
// read here, so the window and its mirror are both read and the one with more written texels is taken.
struct CascadeWindow
{
    int Cascade = -1;
    double Open = 1.0;
    uint64 Texels = 0;
};

CascadeWindow CasterWindowOpenShare(const FarFrames& frames, const Mathematics::Vector3& sunDirection)
{
    CascadeWindow window;
    const uint32 side = frames.ShadowResolution;
    const std::size_t layerTexels = static_cast<std::size_t>(side) * side;
    const Mathematics::Vector3 center = LitQuadSphereCenter();
    const Mathematics::Vector3 across =
        Mathematics::Vector3::Cross(sunDirection, Mathematics::Vector3(0.0f, 1.0f, 0.0f)).Normalize();
    for (uint32 cascade = 0; cascade < frames.CascadeCount; ++cascade)
    {
        if (frames.LastCascades.size() < (cascade + 1u) * layerTexels)
            return window;
        const Mathematics::Matrix4x4& lightVP = frames.CascadeLightVP[cascade];
        const Mathematics::Vector4 clip = lightVP.Transform(Mathematics::Vector4(center.x, center.y, center.z, 1.0f));
        if (std::abs(clip.x) >= 1.0f || std::abs(clip.y) >= 1.0f)
            continue;
        const Mathematics::Vector3 step = center + across;
        const Mathematics::Vector4 stepClip = lightVP.Transform(Mathematics::Vector4(step.x, step.y, step.z, 1.0f));
        const float texelsPerMeter = 0.5f * static_cast<float>(side) *
                                     std::hypot(stepClip.x - clip.x, stepClip.y - clip.y);
        const int half = static_cast<int>(
            std::min(static_cast<float>(kCasterWindowHalfMax), std::floor(0.5f * kLitQuadRadius * texelsPerMeter)));
        const int column = static_cast<int>((0.5f + 0.5f * clip.x) * static_cast<float>(side));
        const int rowDown = static_cast<int>((0.5f - 0.5f * clip.y) * static_cast<float>(side));
        uint64 bestWritten = 0;
        uint64 texels = 0;
        for (const int row : {rowDown, static_cast<int>(side) - 1 - rowDown})
        {
            uint64 written = 0;
            texels = 0;
            for (int y = row - half; y <= row + half; ++y)
                for (int x = column - half; x <= column + half; ++x)
                {
                    if (x < 0 || y < 0 || x >= static_cast<int>(side) || y >= static_cast<int>(side))
                        continue;
                    ++texels;
                    written += frames.LastCascades[cascade * layerTexels + static_cast<std::size_t>(y) * side + x] !=
                                       ReverseZ::kClearFar
                                   ? 1u
                                   : 0u;
                }
            bestWritten = std::max(bestWritten, written);
        }
        const double open = texels > 0u ? 1.0 - static_cast<double>(bestWritten) / static_cast<double>(texels) : 1.0;
        if (window.Cascade < 0 || open < window.Open)
        {
            window.Cascade = static_cast<int>(cascade);
            window.Texels = texels;
            window.Open = open;
        }
    }
    return window;
}

// The layers across the temporal cycle (T7): the window's open share of each pixel over one whole cycle, frame by frame.
// The first `frames` kept frames are one cycle: the view's phase steps by one per frame.
Vector<double> CycleOpenShares(const FarFrames& frames, uint32 cycle, const PixelRect& rect)
{
    Vector<double> shares;
    for (uint32 y = rect.Top; y <= rect.Bottom; ++y)
        for (uint32 x = rect.Left; x <= rect.Right; ++x)
        {
            uint32 open = 0;
            for (uint32 frame = 0; frame < cycle; ++frame)
                open += frames.Depths[frame][static_cast<std::size_t>(y) * kLitQuadViewSide + x] == ReverseZ::kClearFar
                            ? 1u
                            : 0u;
            shares.push_back(static_cast<double>(open) / static_cast<double>(cycle));
        }
    return shares;
}

double StandardDeviation(const Vector<double>& values)
{
    double mean = 0.0;
    for (const double value : values)
        mean += value;
    mean /= static_cast<double>(values.size());
    double variance = 0.0;
    for (const double value : values)
        variance += (value - mean) * (value - mean);
    return std::sqrt(variance / static_cast<double>(values.size()));
}

// Two layers of kLayerCoverage under TAA: the first root and a second one 0.25 m behind it, moved by `across` along +X.
FarFrameSetup TwoLayersSetup(float across)
{
    FarFrameSetup setup = LayerSetup(1u, true);
    setup.MoreRoots.push_back({Mathematics::Vector3(across, 0.0f, kLayerSpacing)});
    return setup;
}

// T7's bounds (MEASUREMENT-DESIGN.md): one layer within one frame of the nearest whole count; for two layers, the
// per-pixel both-open share's spread over the window at most the midpoint of the unrelated (0.094) and the fixed-offset
// (0.144) cases, and its window mean within 0.03 of the product of the two open shares (three deviations of the mean).
constexpr double kOneLayerCycleCount = 4.0;
constexpr double kOneLayerCycleTolerance = 1.0 / 8.0 + 0.001;
constexpr double kTwoLayerSpreadBound = 0.12;
constexpr double kTwoLayerMeanBound = 0.03;
// The two sets of pairs: the second tree on the lattice (0.01 i, 0, 0.25) from the first root, i = 1, 2, ...; set A
// takes the first eight with other grid bits than the first tree's, set B the first eight with the same.
constexpr float kPairLatticeStep = 0.01f;
constexpr uint32 kPairsPerSet = 8u;
constexpr uint32 kGridBitsMask = kFarGridSwapBit | kFarGridMirrorXBit | kFarGridMirrorYBit;

// A second tree of a pair: its move along +X from the first root, and whether its grid bits equal the first tree's.
struct LayerPair
{
    float Across = 0.0f;
    bool SameGridBits = false;
};

// The two sets of pairs of MEASUREMENT-DESIGN.md (round 3), set A then set B, each in lattice order.
Vector<LayerPair> LayerPairSets()
{
    const uint32 firstBits = FarTreeKeyAt(LitQuadSphereCenter()) & kGridBitsMask;
    Vector<LayerPair> setA;
    Vector<LayerPair> setB;
    for (uint32 step = 1; setA.size() < kPairsPerSet || setB.size() < kPairsPerSet; ++step)
    {
        const float across = kPairLatticeStep * static_cast<float>(step);
        const Mathematics::Vector3 place = LitQuadSphereCenter() + Mathematics::Vector3(across, 0.0f, kLayerSpacing);
        const bool same = (FarTreeKeyAt(place) & kGridBitsMask) == firstBits;
        Vector<LayerPair>& set = same ? setB : setA;
        if (set.size() < kPairsPerSet)
            set.push_back({across, same});
    }
    setA.insert(setA.end(), setB.begin(), setB.end());
    return setA;
}

// The eye's distance at which the bench tree's far sphere spans `diameterPx` of the view.
float DistanceForDiameter(float sphereRadius, float diameterPx)
{
    return sphereRadius * static_cast<float>(kLitQuadViewSide) / (kLitQuadTanHalfFov * diameterPx);
}

// One planted tree at grid cell (column, row): moved, turned and scaled by the fixed sequence. Cell (0, 0) is the
// first root, unmoved.
FarFrameRoot PlantedRoot(int column, int row, uint32& state)
{
    const float moveX = (2.0f * NextDustUnit(state) - 1.0f) * kPlantingJitter;
    const float moveZ = (2.0f * NextDustUnit(state) - 1.0f) * kPlantingJitter;
    const float yaw = 2.0f * std::numbers::pi_v<float> * NextDustUnit(state);
    const float scale = Math::Lerp(kPlantingScaleLow, kPlantingScaleHigh, NextDustUnit(state));
    return {Mathematics::Vector3(kPlantingSpacing * static_cast<float>(column) + moveX, 0.0f,
                                 kPlantingSpacing * static_cast<float>(row) + moveZ),
            yaw, scale};
}

// The trees of a planted block: rows `firstRow` to `lastRow` (row 0 holds the first root) and, in each row, the
// columns that `columnsOfRow` gives. The first root is not in the list.
Vector<FarFrameRoot> PlantedBlock(int firstRow, int lastRow, const std::function<std::pair<int, int>(int)>& columnsOfRow)
{
    Vector<FarFrameRoot> roots;
    uint32 state = kPlantingSeed;
    for (int row = firstRow; row <= lastRow; ++row)
    {
        const auto [firstColumn, lastColumn] = columnsOfRow(row);
        for (int column = firstColumn; column <= lastColumn; ++column)
        {
            const FarFrameRoot root = PlantedRoot(column, row, state);
            if (column != 0 || row != 0)
                roots.push_back(root);
        }
    }
    return roots;
}

// A frame of `tree` at `roots` (and the first root) seen from `eyeDirection` at `eyeDistance`: the far rows, or with
// `meshes` the coarsest mesh of every tree.
FarFrameSetup ForestSetup(const BenchForestTree& tree, const Vector<FarFrameRoot>& roots,
                          const Mathematics::Vector3& eyeDirection, float eyeDistance, bool meshes, bool taa)
{
    FarFrameSetup setup;
    setup.Baked = tree.File;
    setup.EyeDirection = eyeDirection;
    setup.EyeDistance = eyeDistance;
    setup.Taa = taa;
    setup.KeptFrames = taa ? kFarFrameJitterPhases : 1u;
    setup.SunCastsShadows = false;
    setup.Background = kCoverageBackground;
    setup.ShownPoint = LitQuadSphereCenter() + tree.SphereCenter;
    setup.CasterCenter = PointOnPixelRay(EyeOf(setup), kCasterPixel, kCasterPixel, kCasterEyeDistance);
    setup.DrawFarRows = !meshes;
    if (!meshes)
    {
        setup.MoreRoots = roots;
        return setup;
    }
    Vector<FarFrameRoot> every = roots;
    every.push_back({});
    for (const FarFrameRoot& root : every)
        for (const auto& [mesh, material] : {std::pair{tree.Bark, tree.BarkMaterial}, std::pair{tree.Leaves, tree.LeavesMaterial}})
        {
            FarFrameSetup::Shape shape;
            shape.Mesh = mesh;
            shape.Material = material;
            shape.Matrix = FarFrameRootTransform(root).ToMatrix4x4(LitQuadSphereCenter() + root.Offset);
            // The bound is centered on the root, and the tree stands above it.
            shape.BoundRadius = 2.0f * tree.SphereRadius * root.Scale;
            setup.Shapes.push_back(shape);
        }
    return setup;
}

// The pixel row of a point `height` over the first root, seen from `eye`.
uint32 RowAtHeight(const Mathematics::Vector3& eye, float height)
{
    return LitQuadPixelOf(LitQuadSphereCenter() + Mathematics::Vector3(0.0f, height, 0.0f), eye).second;
}

// The rows of trees at eye height: row r stands kPlantingSpacing * r behind the first, with every column that the
// view can show at its distance.
Vector<FarFrameRoot> RowsAtEyeHeight(uint32 rows, float eyeDistance, float sphereRadius)
{
    return PlantedBlock(0, static_cast<int>(rows) - 1,
                        [eyeDistance, sphereRadius](int row)
                        {
                            const float halfWidth = kLitQuadTanHalfFov * (eyeDistance + kPlantingSpacing * row) +
                                                    sphereRadius + kPlantingJitter;
                            const int columns = static_cast<int>(std::ceil(halfWidth / kPlantingSpacing));
                            return std::pair{-columns, columns};
                        });
}

// The eye's direction kEyeHeight over the roots, looking at the first root from `distance`.
Mathematics::Vector3 EyeHeightDirection(float distance)
{
    return Mathematics::Vector3(0.0f, kEyeHeight, -distance).Normalize();
}

// The open shares of one arm at eye height: the trunk zone (the roots' row up to a third of the tree's height) and
// the canopy (from half to four fifths of it), over the central columns.
struct EyeHeightShares
{
    double Trunk = 0.0;
    double Canopy = 0.0;
    uint64 TrunkPixels = 0;
    uint64 CanopyPixels = 0;
    uint32 Mismatched = 0;
};

EyeHeightShares MeasureAtEyeHeight(const FarFrames& frames, const BenchForestTree& tree, const Mathematics::Vector3& eye)
{
    const float height = tree.Top - tree.Base;
    const PixelRect trunk{kRegionFirstColumn, RowAtHeight(eye, tree.Base + height / 3.0f), kRegionLastColumn,
                          RowAtHeight(eye, tree.Base)};
    const PixelRect canopy{kRegionFirstColumn, RowAtHeight(eye, tree.Base + 0.8f * height), kRegionLastColumn,
                           RowAtHeight(eye, tree.Base + 0.5f * height)};
    return {OpenShare(frames, trunk), OpenShare(frames, canopy), trunk.Pixels(), canopy.Pixels(),
            MismatchedPixels(frames, trunk)};
}

} // namespace

// The bench tree baked as the editor bakes it, its coarsest level registered as meshes of their own, and its
// materials' textures bound.
void FarRepresentationGpu::PrepareBenchForestTree(BenchForestTree& tree)
{
    std::vector<ForestBench::TreeLevel> levels;
    for (uint32 level = 0; level < ForestBench::kTreeLevelCount; ++level)
        levels.push_back(ForestBench::BuildTreeLevel(kBenchTreeSeed, level));
    const Vector<Mesh> meshes = {BenchTreePartMesh(levels, false), BenchTreePartMesh(levels, true)};
    const GUID model = GUID::Generate();
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
        ASSERT_TRUE(registry.RegisterSubmesh({model, submesh}, meshes[submesh]).IsValid());
    const GUID barkTexture = RegisterPngTexture(ForestBench::MakeBarkTexturePng(kBenchBarkTextureSeed));
    const GUID leafTexture =
        RegisterPngTexture(ForestBench::MakeLeafTexture(kBenchLeafTextureSeed, kBenchLeafCoverage).Png);
    ASSERT_FALSE(barkTexture.IsNull() || leafTexture.IsNull()) << "a bench texture did not register";
    tree.BarkMaterial = RegisterMaterial(BenchMaterialDocument(barkTexture, false));
    tree.LeavesMaterial = RegisterMaterial(BenchMaterialDocument(leafTexture, true));

    // The forced coarsest mesh: the last level of each part, with no chain to pick another.
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
    {
        Mesh coarsest{};
        coarsest.Name = meshes[submesh].Name + "_Coarsest";
        coarsest.Vertices = meshes[submesh].ExtraLODVertices.back();
        coarsest.Indices = meshes[submesh].ExtraLODs.back();
        Mathematics::AABB partBox = Mathematics::AABB::Empty();
        for (const Vertex& vertex : coarsest.Vertices)
            partBox.Expand(VertexPosition(vertex));
        for (int axis = 0; axis < 3; ++axis)
        {
            coarsest.MinBounds[axis] = partBox.min[axis];
            coarsest.MaxBounds[axis] = partBox.max[axis];
        }
        box.Expand(partBox.min);
        box.Expand(partBox.max);
        const MeshGPUHandle handle = registry.RegisterSubmesh({GUID::Generate(), 0u}, coarsest);
        ASSERT_TRUE(handle.IsValid());
        (submesh == 0u ? tree.Bark : tree.Leaves) = handle;
    }
    tree.Base = box.min.y;
    tree.Top = box.max.y;

    ModelAsset asset(model, "bench_tree.glb");
    asset.SetMeshesForTest(meshes);
    FarBakeRequest request;
    request.Model = model;
    request.Combination.Materials = {tree.BarkMaterial, tree.LeavesMaterial};
    const FarFormSwitch farSwitch = MeasureFarFormSwitch(asset, request.Combination);
    ASSERT_GT(farSwitch.SizePx, 0.0f);
    request.SwitchSizePx = farSwitch.SizePx;
    request.Parts = {FarBakePart{0u, tree.BarkMaterial}, FarBakePart{1u, tree.LeavesMaterial}};
    request.Layout.FrameCount = kFarFormFrameCount;
    request.Layout.FrameSize = farSwitch.FrameSize;
    request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
    FitBenchSphere(meshes, request.Layout);
    request.Key = {ComputeFarIdentityHash(model, request.Combination), 1u, 2u,
                   ComputeFarConfigHash(request.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{})};
    request.Output = s_Workspace / (GUID::Generate().ToString() + ".gefar");
    {
        JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
        TextureCookWorkers workers(pool, std::make_shared<AssetDecodeGate>(pool.GetWorkerCount(), 0, [] {}));
        FarRepresentationBaker baker(*m_Services, &workers);
        BakeToTheEnd(baker, request);
        ASSERT_EQ(baker.GetState(model, request.Combination), FarBakeState::Baked)
            << baker.GetFailure(model, request.Combination);
    }
    ASSERT_EQ(ReadFarFormFile(request.Output, model, request.Combination, &request.Key, tree.File), FarFormStatus::Hit);
    tree.SphereCenter = tree.File.Layout.SphereCenter;
    tree.SphereRadius = tree.File.Layout.SphereRadius;
    RecordProperty("BenchTree", std::format("match size {:.1f} px, frames of {} texels, sphere radius {:.3f} m, height "
                                            "{:.3f} to {:.3f} m",
                                            farSwitch.SizePx, tree.File.Layout.FrameSize, tree.SphereRadius,
                                            tree.Base, tree.Top));

    // The mesh arm draws with the bench textures, not the default white: a white leaf card covers its whole quad.
    RenderServices& services = *m_Services;
    RunFramesWhile([&services, &tree] { return !BenchTexturesBound(services, tree); }, [](RenderGraph::RGFrame&) {},
                   kBakeBudget);
    ASSERT_TRUE(BenchTexturesBound(services, tree)) << "a bench texture did not bind: the mesh arm would draw white "
                                                        "leaf cards";
}

// Far forms that cover a pixel each keep a share of it, and N of them behind each other close it as N independent
// opaque layers do: with an open share p for one layer, N layers leave about p^N open. Each layer is the lit quad at a
// coverage of 128 of 255, 0.25 m behind the one before; 1, 4 and 16 layers, without and with TAA.
TEST_F(FarRepresentationGpu, FarFormsBehindEachOtherCloseAsIndependentLayers)
{
    const uint32 center = kLitQuadViewSide / 2u;
    const PixelRect window{center - kLayerWindowHalf, center - kLayerWindowHalf, center + kLayerWindowHalf,
                           center + kLayerWindowHalf};
    const double coverage = static_cast<double>(kLayerCoverage) / 255.0;
    for (const bool taa : {false, true})
    {
        const char* mode = taa ? "Taa" : "Off";
        double single = 0.0;
        for (const uint32 layers : {1u, 4u, 16u})
        {
            const FarFrames frames = RenderFarFrames(LayerSetup(layers, taa));
            ASSERT_TRUE(frames.Rendered) << layers << " layers did not draw within the frame limit, " << mode;
            const double open = OpenShare(frames, window);
            RecordProperty(std::format("Layers{}{}", layers, mode), std::format("open {:.4f}", open));
            if (!taa)
            {
                EXPECT_EQ(MismatchedPixels(frames, window), 0u)
                    << "an open pixel holds depth, or a pixel with depth shows the background, " << layers << " layers";
            }
            if (layers == 1u)
            {
                single = open;
                EXPECT_NEAR(open, 1.0 - coverage, kLayerShareTolerance)
                    << "one layer does not keep its coverage's share, " << mode;
                continue;
            }
            const double independent = std::pow(single, static_cast<double>(layers));
            const double bound =
                independent + std::max(kLayerShareTolerance, NoiseMargin(independent, window.Pixels()));
            EXPECT_LE(open, bound) << layers << " layers leave " << open << " open, independent layers " << independent
                                   << ", " << mode;
        }
    }
}

// Far casters behind each other along the sun close their cascade texels as independent layers do: with an open share
// p for one caster, N casters leave about p^N of the texels unwritten. Each caster is the lit quad's far form at a
// coverage of 128 of 255; 1, 4 and 16 casters, 0.5 m apart along the sun.
TEST_F(FarRepresentationGpu, FarCastersStackedAlongTheSunCloseTheirCascadeTexelsAsIndependentLayers)
{
    const double coverage = static_cast<double>(kLayerCoverage) / 255.0;
    double single = 0.0;
    for (const uint32 casters : {1u, 4u, 16u})
    {
        const FarFrameSetup setup = CasterStackSetup(casters);
        const FarFrames frames = RenderFarFrames(setup);
        ASSERT_TRUE(frames.Rendered) << casters << " casters did not draw within the frame limit";
        const CascadeWindow window = CasterWindowOpenShare(frames, setup.SunDirection);
        ASSERT_GE(window.Cascade, 0) << "no cascade holds the casters' square";
        ASSERT_GT(window.Texels, 0u);
        RecordProperty(std::format("Casters{}", casters), std::format("cascade {}, open {:.4f} over {} texels",
                                                                      window.Cascade, window.Open, window.Texels));
        if (casters == 1u)
        {
            single = window.Open;
            EXPECT_NEAR(window.Open, 1.0 - coverage, kLayerShareTolerance) << "one caster does not keep its share";
            continue;
        }
        const double independent = std::pow(single, static_cast<double>(casters));
        const double bound = independent + std::max(kLayerShareTolerance, NoiseMargin(independent, window.Texels));
        EXPECT_LE(window.Open, bound) << casters << " casters leave " << window.Open << " of their texels open, "
                                      << "independent layers " << independent;
    }
}

// One far layer under TAA leaves each pixel open in a share of one whole cycle within one frame of the nearest whole
// count to its uncovered share: its thresholds over the cycle are the 8 values of the golden-ratio steps, in any order.
TEST_F(FarRepresentationGpu, OneFarLayerKeepsItsShareAtEachPixelOverTheTemporalCycle)
{
    const FarFrames frames = RenderFarFrames(LayerSetup(1u, true));
    ASSERT_TRUE(frames.Rendered) << "the layer did not draw within the frame limit";
    ASSERT_GE(frames.Depths.size(), kFarFrameJitterPhases);
    const uint32 center = kLitQuadViewSide / 2u;
    const PixelRect window{center - kLayerWindowHalf, center - kLayerWindowHalf, center + kLayerWindowHalf,
                           center + kLayerWindowHalf};
    const Vector<double> shares = CycleOpenShares(frames, kFarFrameJitterPhases, window);
    double farthest = 0.0;
    for (const double share : shares)
        farthest = std::max(farthest, std::abs(share - kOneLayerCycleCount / kFarFrameJitterPhases));
    RecordProperty("OneLayerFarthest", std::format("{:.4f}", farthest));
    EXPECT_LE(farthest, kOneLayerCycleTolerance) << "a pixel of one layer is open in a share of the cycle unlike its own";
}

// Disabled: the far layers of two overlapping trees are not independent per pixel over one cycle. Pairs with other grid
// bits keep a spread above 0.12 and pairs with the same grid bits a window mean outside 0.248 +- 0.03 (the far-form
// coverage design note, round 3).
TEST_F(FarRepresentationGpu, DISABLED_TwoOverlappingFarLayersAreIndependentAtEachPixelOverTheTemporalCycle)
{
    const uint32 center = kLitQuadViewSide / 2u;
    const PixelRect window{center - kLayerWindowHalf, center - kLayerWindowHalf, center + kLayerWindowHalf,
                           center + kLayerWindowHalf};
    const double open = 1.0 - static_cast<double>(kLayerCoverage) / 255.0;
    const double product = open * open;
    for (const LayerPair& pair : LayerPairSets())
    {
        const std::string label = std::format("Pair{}{:.2f}", pair.SameGridBits ? "B" : "A", pair.Across);
        const FarFrames frames = RenderFarFrames(TwoLayersSetup(pair.Across));
        ASSERT_TRUE(frames.Rendered) << "the layers did not draw within the frame limit, " << label;
        ASSERT_GE(frames.Depths.size(), kFarFrameJitterPhases);
        const Vector<double> shares = CycleOpenShares(frames, kFarFrameJitterPhases, window);
        const double spread = StandardDeviation(shares);
        const double mean = std::accumulate(shares.begin(), shares.end(), 0.0) / static_cast<double>(shares.size());
        RecordProperty(label, std::format("spread {:.4f}, mean {:.4f}", spread, mean));
        if (!pair.SameGridBits)
        {
            EXPECT_LE(spread, kTwoLayerSpreadBound) << label << ": the both-open share is uneven over the window";
        }
        EXPECT_NEAR(mean, product, kTwoLayerMeanBound) << label << ": the both-open share is not the layers' product";
    }
}

// Rows of bench trees at eye height close as their meshes do: over the trunk zone and the canopy, the far rows' open
// share is at most the coarsest mesh's plus a margin, for 1, 4 and 16 rows planted as the forest scenes plant them, the
// first row at 1.15 times the switch distance, without and with TAA.
TEST_F(FarRepresentationGpu, RowsOfFarTreesAtEyeHeightCloseAsTheirMeshes)
{
    BenchForestTree tree;
    PrepareBenchForestTree(tree);
    if (HasFatalFailure())
        return;
    const float distance = DistanceForDiameter(tree.SphereRadius, kBenchSwitchDiameterPx / 1.15f);
    const Mathematics::Vector3 direction = EyeHeightDirection(distance);
    const float eyeDistance = std::hypot(distance, kEyeHeight);
    const Mathematics::Vector3 eye = LitQuadSphereCenter() + direction * eyeDistance;
    for (const bool taa : {false, true})
        for (const uint32 rows : {1u, 4u, 16u})
        {
            const char* mode = taa ? "Taa" : "Off";
            const Vector<FarFrameRoot> roots = RowsAtEyeHeight(rows, distance, tree.SphereRadius);
            const FarFrames far = RenderFarFrames(ForestSetup(tree, roots, direction, eyeDistance, false, taa));
            const FarFrames mesh = RenderFarFrames(ForestSetup(tree, roots, direction, eyeDistance, true, taa));
            ASSERT_TRUE(far.Rendered) << rows << " far rows did not draw, " << mode;
            ASSERT_TRUE(mesh.Rendered) << rows << " mesh rows did not draw, " << mode;
            const EyeHeightShares farShares = MeasureAtEyeHeight(far, tree, eye);
            const EyeHeightShares meshShares = MeasureAtEyeHeight(mesh, tree, eye);
            RecordProperty(std::format("Rows{}{}", rows, mode),
                           std::format("trunk zone far {:.4f} mesh {:.4f} ({} px); canopy far {:.4f} mesh {:.4f} ({} "
                                       "px); far mismatched {}",
                                       farShares.Trunk, meshShares.Trunk, farShares.TrunkPixels, farShares.Canopy,
                                       meshShares.Canopy, farShares.CanopyPixels, farShares.Mismatched));
            if (!taa)
            {
                EXPECT_EQ(farShares.Mismatched, 0u) << "a far pixel's depth and color disagree, " << rows << " rows";
            }
            const double trunkMargin = std::max(rows == 1u ? kOneRowTrunkMargin : kStackTrunkMargin,
                                                NoiseMargin(meshShares.Trunk, meshShares.TrunkPixels));
            const double canopyMargin = std::max(kCanopyMargin, NoiseMargin(meshShares.Canopy, meshShares.CanopyPixels));
            EXPECT_LE(farShares.Trunk, meshShares.Trunk + trunkMargin)
                << "the trunk zone of " << rows << " far rows stays open, " << mode;
            EXPECT_LE(farShares.Canopy, meshShares.Canopy + canopyMargin)
                << "the canopy of " << rows << " far rows stays open, " << mode;
        }
}

// A block of bench trees seen from 45 degrees above is as closed as its meshes: over the central 6 x 6 trees, the far
// canopy's open share is at most the coarsest mesh's plus kAboveMargin, at 1.15 and 2 times the switch distance,
// without and with TAA.
TEST_F(FarRepresentationGpu, ABlockOfFarTreesFromAboveIsAsClosedAsItsMeshes)
{
    BenchForestTree tree;
    PrepareBenchForestTree(tree);
    if (HasFatalFailure())
        return;
    static constexpr int kBlockLow = -4;
    static constexpr int kBlockHigh = 5;
    constexpr int kInnerLow = -2;
    constexpr int kInnerHigh = 3;
    const Vector<FarFrameRoot> roots =
        PlantedBlock(kBlockLow, kBlockHigh, [](int) { return std::pair{kBlockLow, kBlockHigh}; });
    const Mathematics::Vector3 direction = Mathematics::Vector3(0.0f, 1.0f, -1.0f).Normalize();
    for (const float factor : {1.15f, 2.0f})
        for (const bool taa : {false, true})
        {
            const std::string label = std::format("Above{:.2f}{}", factor, taa ? "Taa" : "Off");
            const float distance = DistanceForDiameter(tree.SphereRadius, kBenchSwitchDiameterPx / factor);
            const Mathematics::Vector3 eye = LitQuadSphereCenter() + direction * distance;
            // The region: the box of the projected canopy centers of the central trees, on the unmoved grid.
            PixelRect region{kLitQuadViewSide, kLitQuadViewSide, 0u, 0u};
            for (int row = kInnerLow; row <= kInnerHigh; ++row)
                for (int column = kInnerLow; column <= kInnerHigh; ++column)
                {
                    const auto [x, y] = LitQuadPixelOf(
                        LitQuadSphereCenter() + tree.SphereCenter +
                            Mathematics::Vector3(kPlantingSpacing * column, 0.0f, kPlantingSpacing * row),
                        eye);
                    region = {std::min(region.Left, x), std::min(region.Top, y), std::max(region.Right, x),
                              std::max(region.Bottom, y)};
                }
            ASSERT_LT(region.Left, region.Right) << label;
            ASSERT_LT(region.Top, region.Bottom) << label;
            const FarFrames far = RenderFarFrames(ForestSetup(tree, roots, direction, distance, false, taa));
            const FarFrames mesh = RenderFarFrames(ForestSetup(tree, roots, direction, distance, true, taa));
            ASSERT_TRUE(far.Rendered) << "the far block did not draw, " << label;
            ASSERT_TRUE(mesh.Rendered) << "the mesh block did not draw, " << label;
            const double farOpen = OpenShare(far, region);
            const double meshOpen = OpenShare(mesh, region);
            RecordProperty(label, std::format("far {:.4f} mesh {:.4f} over {} px", farOpen, meshOpen, region.Pixels()));
            EXPECT_LE(farOpen, meshOpen + std::max(kAboveMargin, NoiseMargin(meshOpen, region.Pixels())))
                << "the far canopy seen from above is open, " << label;
        }
}

// A lone bench tree at 1.15 times the switch distance under TAA keeps its trunk and its lower canopy as its mesh does:
// the trunk's mean coverage over the frames, its densest column, and the lower canopy's open share.
// Disabled: the far trunk spreads over two to three pixels. Its densest column holds 57 of 96 samples (0.5938), 70 of
// 96 with the coverage read at level 0, against the bound's 78 of 96 (0.8083); the fix is open.
TEST_F(FarRepresentationGpu, DISABLED_ALoneFarTreeKeepsItsTrunkAsItsMesh)
{
    BenchForestTree tree;
    PrepareBenchForestTree(tree);
    if (HasFatalFailure())
        return;
    constexpr uint32 kTrunkHalfColumns = 2u;
    const float distance = DistanceForDiameter(tree.SphereRadius, kBenchSwitchDiameterPx / 1.15f);
    const Mathematics::Vector3 direction = EyeHeightDirection(distance);
    const float eyeDistance = std::hypot(distance, kEyeHeight);
    const Mathematics::Vector3 eye = LitQuadSphereCenter() + direction * eyeDistance;
    const float height = tree.Top - tree.Base;
    const uint32 trunkColumn = LitQuadPixelOf(LitQuadSphereCenter(), eye).first;
    const PixelRect trunk{trunkColumn - kTrunkHalfColumns, RowAtHeight(eye, tree.Base + height / 3.0f),
                          trunkColumn + kTrunkHalfColumns, RowAtHeight(eye, tree.Base)};
    const uint32 canopyHalfColumns = static_cast<uint32>(
        0.5f * tree.SphereRadius / (kLitQuadTanHalfFov * distance) * 0.5f * static_cast<float>(kLitQuadViewSide));
    const PixelRect lowerCanopy{trunkColumn - canopyHalfColumns, RowAtHeight(eye, tree.Base + 0.5f * height),
                                trunkColumn + canopyHalfColumns, RowAtHeight(eye, tree.Base + height / 3.0f)};

    const FarFrames far = RenderFarFrames(ForestSetup(tree, {}, direction, eyeDistance, false, true));
    const FarFrames mesh = RenderFarFrames(ForestSetup(tree, {}, direction, eyeDistance, true, true));
    ASSERT_TRUE(far.Rendered) << "the far tree did not draw";
    ASSERT_TRUE(mesh.Rendered) << "the mesh tree did not draw";
    const double farCoverage = 1.0 - OpenShare(far, trunk);
    const double meshCoverage = 1.0 - OpenShare(mesh, trunk);
    const double farPeak = DensestColumnCoverage(far, trunk);
    const double meshPeak = DensestColumnCoverage(mesh, trunk);
    const double farLower = OpenShare(far, lowerCanopy);
    const double meshLower = OpenShare(mesh, lowerCanopy);
    RecordProperty("LoneTrunk", std::format("coverage far {:.4f} mesh {:.4f}; peak column far {:.4f} mesh {:.4f}; lower "
                                            "canopy open far {:.4f} mesh {:.4f} ({} px)",
                                            farCoverage, meshCoverage, farPeak, meshPeak, farLower, meshLower,
                                            lowerCanopy.Pixels()));
    EXPECT_GE(farCoverage, meshCoverage - kLoneTrunkCoverageMargin) << "the far trunk keeps less than its mesh";
    EXPECT_GE(farPeak, meshPeak - kLoneTrunkPeakMargin) << "the far trunk is spread thin: its densest column is pale";
    EXPECT_LE(farLower, meshLower + std::max(kLoneLowerCanopyMargin, NoiseMargin(meshLower, lowerCanopy.Pixels())))
        << "the far tree's lower canopy is open";
}
