#include "SceneView/Gizmos/GizmoOverlayStreams.h"

#include "GizmoTestCamera.h"
#include "GizmoTestView.h"
#include "Mathematics/WorldPosition.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Editor::SceneTools;
using Editor::TestStubs::MakeGizmoTestCamera;
using Editor::TestStubs::MakeGizmoTestView;
using Mathematics::Vector3;
using Mathematics::Vector4;
using Mathematics::WorldPosition;

namespace
{

constexpr Rendering::ViewId kView = 9311;
const Color kOpaque(0.2f, 0.4f, 0.6f, 1.0f);

struct PackedGizmos
{
    std::vector<std::byte> Block;
    std::vector<GizmoOverlayDraw> LineDraws;
    std::vector<GizmoOverlayDraw> TriangleDraws;

    // Element `index` of the buffer whose block starts at `bufferOffset`, as a vertex stage with this stride reads it.
    template <class Element>
    Element Read(std::uint64_t bufferOffset, std::size_t index) const
    {
        Element element;
        std::memcpy(static_cast<void*>(&element), Block.data() + index * sizeof(Element) - bufferOffset, sizeof(Element));
        return element;
    }
};

// Packs what the view recorded into a block that starts at `bufferOffset`, and checks that nothing past it is written.
PackedGizmos Pack(std::uint64_t bufferOffset, const Mathematics::Matrix4x4& viewRel = {})
{
    constexpr std::byte kGuard{0xCD};
    constexpr std::size_t kGuardBytes = 64;
    const GizmoOverlayStreams streams(kView);
    PackedGizmos packed;
    packed.Block.assign(streams.GetByteSize() + kGuardBytes, kGuard);
    packed.LineDraws.resize(streams.GetLineDrawCount());
    packed.TriangleDraws.resize(streams.GetTriangleDrawCount());
    streams.Write(packed.Block.data(), bufferOffset, viewRel, packed.LineDraws, packed.TriangleDraws);
    for (std::size_t i = streams.GetByteSize(); i < packed.Block.size(); ++i)
        EXPECT_EQ(packed.Block[i], kGuard) << "byte " << i << " past the block";
    return packed;
}

class GizmoOverlayStreamsTests : public ::testing::Test
{
protected:
    void SetUp() override { ReleaseGizmoGroups(kView); }
    void TearDown() override { ReleaseGizmoGroups(kView); }
};

} // namespace

// Every draw finds its elements at its first index, whatever the strides of the streams before it: an odd number of
// 16-byte points comes first, then the 32-byte and the 64-byte instances.
TEST_F(GizmoOverlayStreamsTests, EveryDrawReadsItsOwnElements)
{
    static const GizmoLineShape shape({Vector3(0.0f, 0.0f, 0.0f), Vector3(1.0f, 2.0f, 3.0f)});
    GizmoRenderContext context(kView, kView, MakeGizmoTestCamera());
    const GizmoPoint origin = context.ToDrawFrame(WorldPosition{});
    const GizmoPoint corners[3] = {origin, origin + Vector3(1.0f, 0.0f, 0.0f), origin + Vector3(0.0f, 1.0f, 0.0f)};
    context.DrawColoredLine(origin, origin + Vector3(4.0f, 5.0f, 6.0f), kOpaque);
    context.DrawTriangles(corners, 3u, kOpaque);
    const GizmoThickLine line{Vector3(1.0f, 1.0f, 1.0f), 0.5f, Vector3(2.0f, 2.0f, 2.0f), 1.0f};
    context.DrawThickLines({&line, 1u}, kOpaque);
    const GizmoMarker markers[2] = {{Vector3(7.0f, 8.0f, 9.0f), 0.25f}, {Vector3(3.0f, 2.0f, 1.0f), 0.75f}};
    context.DrawMarkers(GizmoMarkerShape::Sphere, markers, kOpaque);
    context.DrawLineShape(shape, origin + Vector3(10.0f, 20.0f, 30.0f), Vector3(2.0f, 0.0f, 0.0f),
                          Vector3(0.0f, 3.0f, 0.0f), Vector3(0.0f, 0.0f, 4.0f), kOpaque);

    constexpr std::uint64_t kBufferOffset = 3u * GizmoOverlayStreams::kAlignment;
    const PackedGizmos packed = Pack(kBufferOffset);
    ASSERT_EQ(packed.LineDraws.size(), 2u);
    ASSERT_EQ(packed.TriangleDraws.size(), 3u);

    const GizmoOverlayDraw& shapeDraw = packed.LineDraws[0];
    ASSERT_EQ(shapeDraw.Kind, GizmoDrawKind::LineShape);
    EXPECT_EQ(shapeDraw.VertexCount, 2u);
    EXPECT_EQ(packed.Read<Vector4>(kBufferOffset, shapeDraw.FirstVertex + 1u).z, 3.0f);
    const auto instance = packed.Read<GizmoShapeInstance>(kBufferOffset, shapeDraw.FirstInstance);
    EXPECT_EQ(instance.AxisY.y, 3.0f);
    EXPECT_EQ(instance.AxisY.w, 20.0f) << "the center's y rides in the second axis";
    EXPECT_EQ(instance.InstanceColor, kOpaque);

    const GizmoOverlayDraw& lineDraw = packed.LineDraws[1];
    ASSERT_EQ(lineDraw.Kind, GizmoDrawKind::Vertices);
    EXPECT_EQ(packed.Read<Vector4>(kBufferOffset, lineDraw.FirstVertex + 1u).y, 5.0f);

    ASSERT_EQ(packed.TriangleDraws[0].Kind, GizmoDrawKind::Vertices);
    EXPECT_EQ(packed.Read<Vector4>(kBufferOffset, packed.TriangleDraws[0].FirstVertex + 2u).y, 1.0f);
    ASSERT_EQ(packed.TriangleDraws[1].Kind, GizmoDrawKind::ThickLines);
    EXPECT_EQ(packed.TriangleDraws[1].VertexCount, 6u);
    const auto packedLine = packed.Read<GizmoThickLine>(kBufferOffset, packed.TriangleDraws[1].FirstInstance);
    EXPECT_EQ(packedLine.HalfWidth, 0.5f);
    EXPECT_EQ(packedLine.To.x, 2.0f);
    ASSERT_EQ(packed.TriangleDraws[2].Kind, GizmoDrawKind::Markers);
    EXPECT_EQ(packed.TriangleDraws[2].MarkerShape, GizmoMarkerShape::Sphere);
    EXPECT_EQ(packed.TriangleDraws[2].InstanceCount, 2u);
    EXPECT_EQ(packed.Read<GizmoMarker>(kBufferOffset, packed.TriangleDraws[2].FirstInstance + 1u).HalfExtent, 0.75f);
}

// The shapes of a lower layer draw first, whatever the order the gizmos used them in.
TEST_F(GizmoOverlayStreamsTests, LineShapesDrawByLayer)
{
    static const GizmoLineShape icon({Vector3(), Vector3(1.0f, 0.0f, 0.0f)}, /*layer=*/1);
    static const GizmoLineShape range({Vector3(), Vector3(1.0f, 0.0f, 0.0f), Vector3(), Vector3(0.0f, 1.0f, 0.0f)});
    GizmoRenderContext context(kView, kView, MakeGizmoTestCamera());
    const Vector3 unit(1.0f, 1.0f, 1.0f);
    context.DrawLineShape(icon, context.ToDrawFrame(WorldPosition{}), unit, unit, unit, kOpaque);
    context.DrawLineShape(range, context.ToDrawFrame(WorldPosition{}), unit, unit, unit, kOpaque);
    const PackedGizmos packed = Pack(0u);
    ASSERT_EQ(packed.LineDraws.size(), 2u);
    EXPECT_EQ(packed.LineDraws[0].VertexCount, 4u) << "the range of layer 0 draws under the icon";
    EXPECT_EQ(packed.LineDraws[1].VertexCount, 2u);
}

// Opaque triangle draws keep the order the gizmos recorded them in; translucent ones follow, the farthest first; a
// higher layer comes after both.
TEST_F(GizmoOverlayStreamsTests, TriangleDrawsSortByLayerThenOpacityThenDepth)
{
    const Rendering::CameraData camera = MakeGizmoTestView(WorldPosition{}, Vector3(0.0f, 0.0f, 1.0f));
    GizmoRenderContext context(kView, kView, camera);
    const Color nearGlass(1.0f, 0.0f, 0.0f, 0.5f);
    const Color farGlass(0.0f, 1.0f, 0.0f, 0.5f);
    const Color second(0.9f, 0.9f, 0.9f, 1.0f);
    const Color upperLayer(0.1f, 0.1f, 0.1f, 1.0f);
    const GizmoMarker nearMarker{Vector3(0.0f, 0.0f, 5.0f), 1.0f};
    const GizmoMarker farMarker{Vector3(0.0f, 0.0f, 50.0f), 1.0f};
    context.SetTriangleLayer(1);
    context.DrawMarkers(GizmoMarkerShape::Cube, {&nearMarker, 1u}, upperLayer);
    context.SetTriangleLayer(0);
    context.DrawMarkers(GizmoMarkerShape::Cube, {&nearMarker, 1u}, nearGlass);
    context.DrawMarkers(GizmoMarkerShape::Cube, {&farMarker, 1u}, kOpaque);
    context.DrawMarkers(GizmoMarkerShape::Cube, {&farMarker, 1u}, farGlass);
    context.DrawMarkers(GizmoMarkerShape::Cube, {&nearMarker, 1u}, second);

    const PackedGizmos packed = Pack(0u, camera.viewRel);
    ASSERT_EQ(packed.TriangleDraws.size(), 5u);
    const Color expected[5] = {kOpaque, second, farGlass, nearGlass, upperLayer};
    for (std::size_t i = 0; i < 5u; ++i)
        EXPECT_EQ(packed.TriangleDraws[i].DrawColor, expected[i]) << "draw " << i;
}

// What is in the view and how wide it is there, at a 90 degree view of 1000 pixels: one meter at 500 m is one pixel.
TEST_F(GizmoOverlayStreamsTests, TheContextTellsWhatTheViewCanShow)
{
    const WorldPosition eye{};
    GizmoRenderContext context(kView, kView, MakeGizmoTestView(eye, Vector3(0.0f, 0.0f, 1.0f)), &eye);
    const GizmoPoint origin = context.ToDrawFrame(eye);
    EXPECT_TRUE(context.IsInView(origin + Vector3(0.0f, 0.0f, 10.0f), 1.0f));
    EXPECT_FALSE(context.IsInView(origin + Vector3(0.0f, 0.0f, -10.0f), 1.0f)) << "behind the eye";
    EXPECT_TRUE(context.IsInView(origin + Vector3(0.0f, 0.0f, -10.0f), 11.0f)) << "reaches past the eye";
    EXPECT_FALSE(context.IsInView(origin + Vector3(13.0f, 0.0f, 10.0f), 2.0f)) << "past the right edge";
    EXPECT_TRUE(context.IsInView(origin + Vector3(11.0f, 0.0f, 10.0f), 2.0f)) << "straddles the right edge";
    const Mathematics::AABB box{Vector3(-1.0f, -1.0f, 9.0f), Vector3(1.0f, 1.0f, 11.0f)};
    EXPECT_TRUE(context.IsInView(origin, box));
    EXPECT_FALSE(context.IsInView(origin + Vector3(0.0f, 0.0f, -20.0f), box));
    EXPECT_FALSE(context.IsInView(origin, Mathematics::AABB::Empty()));

    const GizmoPoint far = origin + Vector3(0.0f, 0.0f, 500.0f);
    EXPECT_FALSE(context.IsNarrowerThan(far, 0.1f, 1.0f)) << "a context with no viewport height drops nothing";
    context.SetViewportHeight(1000.0f);
    EXPECT_TRUE(context.IsNarrowerThan(far, 0.99f, 1.0f));
    EXPECT_FALSE(context.IsNarrowerThan(far, 1.01f, 1.0f));
    EXPECT_TRUE(context.IsNarrowerThan(far, 0.24f, 0.25f));
    EXPECT_FALSE(context.IsNarrowerThan(far, 0.26f, 0.25f));
    context.SetOrthoHeight(4.0f);
    EXPECT_FALSE(context.IsNarrowerThan(far, 0.01f, 1.0f)) << "an orthographic view has one scale at every distance";
}
