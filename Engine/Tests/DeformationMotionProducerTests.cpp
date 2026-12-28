// The deforming-motion producer's decisions, each on its own instrument.
//
// The producer makes four decisions before it records anything, and every one
// of them is a correctness gate rather than a policy knob:
//   - whether the view can be written at all (its refusals);
//   - whether this frame's endpoint pair can be differenced at all, which is
//     the discontinuity policy;
//   - which materials are in its lane, which is also which instances the mover
//     lane must stop writing;
//   - which keywords a draw segment composes with, where two of the engine's
//     fragment shapes are mutually exclusive by name.
//
// None of these needs a device: they are the producer's arithmetic and its
// predicates. The rendered halves are elsewhere — the payload's reconstruction
// in DeformationMotionPayloadTests, the composed variant's shape in
// ShaderVariantKeyTests.

#include <gtest/gtest.h>

#include "Engine/Rendering/DeformationMotionParams.h"
#include "Pipeline/DeformationMotionViewClassifier.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialDeformationClassify.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ViewTemporalHistory.h"
#include "AssetCore/GUID.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/WorldPosition.h"

#include <cstring>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Rendering::MaterialKeyword;

namespace
{
Material MakeMaterial(MaterialKeyword keywords, MaterialAlphaMode alphaMode)
{
    Material mat = Material::TestFactory::Create(GUID::Generate(), "DeformationProbe", 32u);
    Rendering::ShaderVariantKey key{};
    key.materialKeywords = keywords;
    Material::TestFactory::SetVariantKey(mat, key);
    Material::TestFactory::SetAlphaMode(mat, alphaMode);
    return mat;
}

// A camera at `eye` with its relative frame set by SetCameraEye.
Rendering::CameraData MakeCamera(const Mathematics::WorldPosition& eye)
{
    const Mathematics::Vector3 eyeF{static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z)};
    Rendering::CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eyeF, eyeF + Mathematics::Vector3{0.45f, -0.18f, 0.87f},
                                            Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, eye);
    return camera;
}

DeformationMotionRaster MakeRaster()
{
    DeformationMotionRaster raster{};
    raster.Viewport = Mathematics::Rect{12.0f, 5.0f, 640.0f, 360.0f};
    raster.NdcJitterX = 0.25f;
    raster.NdcJitterY = -0.125f;
    return raster;
}
} // namespace

// The block the producer uploads, member by member, against values the test
// computes itself.
TEST(DeformationMotionProducer, TheBlockCarriesThePreviousEndpointAndTheRasterItWasBuiltFor)
{
    ViewTemporalSample previous{};
    previous.DeformationTimeSeconds = 41.5f;
    previous.DeformationScrollSeconds = 7.25f;
    previous.DeformationOrigin = 128.0;
    SetCameraEye(previous.Camera, Mathematics::WorldPosition{});
    // The relative view-projection is the one uploaded: the full-world one is
    // a different matrix here, so a copy of it fails the row.
    for (int i = 0; i < 16; ++i)
    {
        previous.Camera.viewProjRel[i / 4][i % 4] = static_cast<float>(i) + 0.5f;
        previous.Camera.viewProj[i / 4][i % 4] = -1.0f;
    }
    ViewTemporalSample current{};
    current.DeformationOrigin = 128.0;
    SetCameraEye(current.Camera, Mathematics::WorldPosition{});

    DeformationMotionEndpoint endpoint{};
    endpoint.Previous = &previous;
    endpoint.PreviousValid = true;
    endpoint.Current = &current;

    const DeformationMotionRaster raster = MakeRaster();
    DeformationMotionParamsGPU params{};
    ASSERT_TRUE(BuildDeformationMotionParams(endpoint, raster, params));

    for (int i = 0; i < 16; ++i)
        EXPECT_FLOAT_EQ(params.PrevViewProj[i], static_cast<float>(i) + 0.5f);
    EXPECT_FLOAT_EQ(params.PrevTimeParams[0], 41.5f);
    EXPECT_FLOAT_EQ(params.PrevTimeParams[1], 7.25f);
    // The rect is the one handed to SetViewport: top-left corner and size, in
    // framebuffer pixels, before the backend's negative-height flip.
    EXPECT_FLOAT_EQ(params.ViewportRect[0], 12.0f);
    EXPECT_FLOAT_EQ(params.ViewportRect[1], 5.0f);
    EXPECT_FLOAT_EQ(params.ViewportRect[2], 640.0f);
    EXPECT_FLOAT_EQ(params.ViewportRect[3], 360.0f);
    // Normalized-device-coordinate offsets become viewport-UV offsets by
    // halving, and y inverts: the jitter is ADDED in Y-up coordinates and
    // consumed in a Y-down UV. The rendered proof of the convention is
    // DeformationMotionPayload.JitterIsTakenBackOffInBothSigns; this row pins
    // the arithmetic that feeds it.
    EXPECT_FLOAT_EQ(params.JitterUv[0], 0.125f);
    EXPECT_FLOAT_EQ(params.JitterUv[1], 0.0625f);
}

// The camera crossed a sector edge 300 km out between the two frames. The previous view-projection moves into
// the current sector, the frame the vertex stage composes the previous endpoint in.
TEST(DeformationMotionProducer, ThePreviousViewProjectionMovesIntoTheCurrentSector)
{
    const double edge = 293.0 * Mathematics::kWorldSectorSize - 0.5 * Mathematics::kWorldSectorSize;
    ViewTemporalSample previous{};
    previous.Camera = MakeCamera(Mathematics::WorldPosition{edge - 0.002, 2.0, 299999.81});
    ViewTemporalSample current{};
    current.Camera = MakeCamera(Mathematics::WorldPosition{edge + 0.002, 2.0, 299999.81});
    ASSERT_NE(previous.Camera.renderOriginSector[0], current.Camera.renderOriginSector[0]);

    DeformationMotionEndpoint endpoint{};
    endpoint.Previous = &previous;
    endpoint.PreviousValid = true;
    endpoint.Current = &current;
    // The raster renders in the sector of the current camera.
    DeformationMotionRaster raster = MakeRaster();
    raster.RenderOriginSector = CameraRenderOriginSector(current.Camera);
    DeformationMotionParamsGPU params{};
    ASSERT_TRUE(BuildDeformationMotionParams(endpoint, raster, params));

    const TemporalReprojection expected = ResolveTemporalReprojection(current.Camera, previous.Camera);
    EXPECT_EQ(std::memcmp(params.PrevViewProj, expected.PreviousViewProj.Data(), sizeof(params.PrevViewProj)), 0);
    EXPECT_NE(std::memcmp(params.PrevViewProj, previous.Camera.viewProjRel.Data(), sizeof(params.PrevViewProj)), 0)
        << "the matrix moved by the sector step";
    // The previous eye in the current sector's frame: 4 mm behind this frame's eye along x.
    const Mathematics::Vector3 currentEye = CameraEyeRelativeToOrigin(current.Camera);
    EXPECT_NEAR(params.PrevEyeRel[0], currentEye.x - 0.004f, 1e-3f);
    EXPECT_NEAR(params.PrevEyeRel[1], currentEye.y, 1e-3f);
    EXPECT_NEAR(params.PrevEyeRel[2], currentEye.z, 1e-3f);
}

// The discontinuity policy: no differenceable pair means no draw, so the
// surface keeps the clear sentinel. Never a zero vector, which would claim the
// surface did not move.
TEST(DeformationMotionProducer, AnUndifferenceableEndpointPairProducesNoBlock)
{
    const DeformationMotionRaster raster = MakeRaster();
    DeformationMotionParamsGPU params{};

    ViewTemporalSample previous{};
    previous.DeformationOrigin = 64.0;
    SetCameraEye(previous.Camera, Mathematics::WorldPosition{});
    ViewTemporalSample current{};
    current.DeformationOrigin = 64.0;
    SetCameraEye(current.Camera, Mathematics::WorldPosition{});
    ViewTemporalSample reanchoredCurrent{};
    reanchoredCurrent.DeformationOrigin = 4096.0 + 64.0;

    DeformationMotionEndpoint noHistory{};
    noHistory.Previous = nullptr;
    noHistory.PreviousValid = false;
    noHistory.Current = &current;
    EXPECT_FALSE(BuildDeformationMotionParams(noHistory, raster, params))
        << "a view's first frame has no previous rendered frame";

    DeformationMotionEndpoint standIn{};
    standIn.Previous = &previous;
    standIn.PreviousValid = false;
    standIn.Current = &current;
    EXPECT_FALSE(BuildDeformationMotionParams(standIn, raster, params))
        << "the history reports the current sample as a stand-in, not a previous frame";

    DeformationMotionEndpoint reanchored{};
    reanchored.Previous = &previous;
    reanchored.PreviousValid = true;
    reanchored.Current = &reanchoredCurrent;
    EXPECT_FALSE(BuildDeformationMotionParams(reanchored, raster, params))
        << "two samples formed against different origins are not differenceable";

    DeformationMotionEndpoint valid{};
    valid.Previous = &previous;
    valid.PreviousValid = true;
    valid.Current = &current;
    DeformationMotionRaster empty = raster;
    empty.Viewport.Width = 0.0f;
    EXPECT_FALSE(BuildDeformationMotionParams(valid, empty, params))
        << "an empty viewport has no pixels to measure gl_FragCoord against";

    EXPECT_TRUE(BuildDeformationMotionParams(valid, raster, params))
        << "the control: the same endpoint with a real viewport DOES build";
}

// Lane membership. The three refusals mirror the adapter's own.
TEST(DeformationMotionProducer, OnlyTheSimpleModifierFormOnANonBlendedMaterialIsInTheLane)
{
    const Material simple = MakeMaterial(MaterialKeyword::HasVertexMod, MaterialAlphaMode::Opaque);
    EXPECT_TRUE(SupportsDeformationMotion(simple));

    const Material masked = MakeMaterial(
        MaterialKeyword::HasVertexMod | MaterialKeyword::AlphaTest, MaterialAlphaMode::Mask);
    EXPECT_TRUE(SupportsDeformationMotion(masked))
        << "a masked deformer runs the prepass's own cutoff in the motion fragment";

    const Material rigid = MakeMaterial(MaterialKeyword::None, MaterialAlphaMode::Opaque);
    EXPECT_FALSE(SupportsDeformationMotion(rigid))
        << "a rigid surface's motion is the mover lane's transform delta";

    const Material extended =
        MakeMaterial(MaterialKeyword::HasVertexOutputMod, MaterialAlphaMode::Opaque);
    EXPECT_FALSE(SupportsDeformationMotion(extended))
        << "the extended output form has no prevTransform to pair its previous endpoint with";

    const Material procedural = MakeMaterial(MaterialKeyword::HasVertexMod |
                                                 MaterialKeyword::HasVertexOutputMod |
                                                 MaterialKeyword::CustomVertexShader,
                                             MaterialAlphaMode::Opaque);
    EXPECT_FALSE(SupportsDeformationMotion(procedural))
        << "procedural geometry has no vertex buffer and always takes the extended form";

    const Material blended = MakeMaterial(MaterialKeyword::HasVertexMod, MaterialAlphaMode::Blend);
    EXPECT_FALSE(SupportsDeformationMotion(blended))
        << "a blended surface writes no prepass depth for the motion draw to agree with";
}

// The keyword the variant cache reads is the KEY, and two of the engine's
// fragment shapes claim the same output. A motion tail must dither without
// asking for the coverage shape.
TEST(DeformationMotionProducer, AMotionTailDithersWithoutTheCoverageFragmentKeyword)
{
    const MaterialKeyword motionHead =
        MaterialKeyword::Instanced | MaterialKeyword::MotionVectors;
    const auto tail = ChooseDepthSegmentPipeline(motionHead, /*headUsesSharedDepth=*/false,
                                                 /*headComposesFragment=*/true,
                                                 /*crossfading=*/true);
    EXPECT_TRUE(HasKeyword(tail.Keywords, MaterialKeyword::MotionVectors));
    EXPECT_TRUE(HasKeyword(tail.Keywords, MaterialKeyword::LodCrossfade));
    EXPECT_FALSE(HasKeyword(tail.Keywords, MaterialKeyword::DepthOnlyFragment))
        << "the adapter refuses motion beside the depth-only fragment shape by name";
    EXPECT_FALSE(tail.UseSharedDepth);
    EXPECT_TRUE(tail.ComposesFragment);

    // The depth pass's own tail is unchanged: it still asks for the coverage
    // shape, because that is the shape it draws with.
    const MaterialKeyword depthHead = MaterialKeyword::Instanced;
    const auto depthTail = ChooseDepthSegmentPipeline(depthHead, /*headUsesSharedDepth=*/true,
                                                      /*headComposesFragment=*/false,
                                                      /*crossfading=*/true);
    EXPECT_TRUE(HasKeyword(depthTail.Keywords, MaterialKeyword::DepthOnlyFragment));
    EXPECT_TRUE(HasKeyword(depthTail.Keywords, MaterialKeyword::LodCrossfade));

    // And a non-fading motion head composes the key it was handed, unchanged —
    // nothing from the shading path joins it on the way.
    const auto head = ChooseDepthSegmentPipeline(motionHead, /*headUsesSharedDepth=*/false,
                                                 /*headComposesFragment=*/true,
                                                 /*crossfading=*/false);
    EXPECT_EQ(head.Keywords, motionHead);
    EXPECT_FALSE(HasKeyword(head.Keywords, MaterialKeyword::SSSRNormalRoughness));
}

// Every refusal names its own cause, and the producer is refused for its shape
// only when the view has something to produce. The fallback for all of them is
// the mover lane owning the target: the producer reports that it recorded
// nothing, and ViewMotionVectors then clears the target in its own pass.
TEST(DeformationMotionProducer, ARefusedViewNamesItsCause)
{
    DeformationMotionViewState ready{};
    ready.HasDeformingBatchKeys = true;
    ready.HasRenderedHistory = true;
    EXPECT_EQ(ClassifyDeformationMotionView(ready), DeformationMotionRefusal::None)
        << "the control: a full-viewport, single-sample view with a deformer and its history";

    DeformationMotionViewState letterboxed = ready;
    letterboxed.Letterboxed = true;
    EXPECT_EQ(ClassifyDeformationMotionView(letterboxed), DeformationMotionRefusal::Letterboxed)
        << "the mover lane writes nothing on a letterboxed view, and neither does the producer";

    DeformationMotionViewState compatibility = ready;
    compatibility.CompatibilityProfile = true;
    EXPECT_EQ(ClassifyDeformationMotionView(compatibility),
              DeformationMotionRefusal::CompatibilityProfile)
        << "the compatibility profile's cooked materials have no motion variant";

    DeformationMotionViewState multisampled = ready;
    multisampled.DepthSampleCount = 4;
    EXPECT_EQ(ClassifyDeformationMotionView(multisampled), DeformationMotionRefusal::Multisampled);

    DeformationMotionViewState noHistory = ready;
    noHistory.HasRenderedHistory = false;
    EXPECT_EQ(ClassifyDeformationMotionView(noHistory), DeformationMotionRefusal::NoRenderedHistory)
        << "the motion variant reads validity from the history unconditionally";

    DeformationMotionViewState nothingDeforms = letterboxed;
    nothingDeforms.DepthSampleCount = 4;
    nothingDeforms.CompatibilityProfile = true;
    nothingDeforms.HasDeformingBatchKeys = false;
    EXPECT_EQ(ClassifyDeformationMotionView(nothingDeforms),
              DeformationMotionRefusal::NoDeformingMaterial)
        << "a view with nothing to produce is not refused for its shape";

    DeformationMotionViewState grassOnly = ready;
    grassOnly.HasDeformingBatchKeys = false;
    grassOnly.HasContributorMotionHeads = true;
    grassOnly.HasRenderedHistory = false;
    EXPECT_EQ(ClassifyDeformationMotionView(grassOnly), DeformationMotionRefusal::None)
        << "a view whose only deforming draws are a forward producer's motion heads is produced for, and those "
           "heads read no per-instance history";

    for (const DeformationMotionRefusal refusal :
         {DeformationMotionRefusal::CompatibilityProfile, DeformationMotionRefusal::Letterboxed,
          DeformationMotionRefusal::Multisampled,
          DeformationMotionRefusal::NoDeformingMaterial, DeformationMotionRefusal::NoRenderedHistory})
    {
        EXPECT_STRNE(DeformationMotionRefusalReason(refusal),
                     DeformationMotionRefusalReason(DeformationMotionRefusal::None));
    }
}
