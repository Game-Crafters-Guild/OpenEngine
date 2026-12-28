// The instanced vertex stages of the gizmo pass on a device. Each test draws the same geometry twice through the pass
// that the Scene View records: as the instances the gizmos emit, and as the plain vertices they stand for. The two
// images must be the same.

#include "SceneView/Gizmos/GizmoOverlayPass.h"

#include "GizmoTestView.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Core/ReverseZ.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Editor::SceneTools;
using Editor::TestStubs::MakeGizmoTestView;
using Mathematics::Vector3;
using Mathematics::WorldPosition;
namespace RG = GameEngine::Rendering::RenderGraph;

namespace
{

constexpr Rendering::ViewId kView = 9321;
constexpr std::uint32_t kSize = 256;
constexpr std::size_t kPixelCount = static_cast<std::size_t>(kSize) * kSize;
const Color kWhite(1.0f, 1.0f, 1.0f, 1.0f);
const WorldPosition kEye{3.0, 2.0, -6.0};
const Vector3 kForward = Vector3(-0.3f, -0.1f, 1.0f).NormalizeOrZero();

using Image = std::vector<std::uint8_t>;
using RecordGizmos = std::function<void(GizmoRenderContext&)>;

// Draws gizmos through the production upload and record into a cleared target, and reads the pixels back.
class GizmoRig
{
public:
    explicit GizmoRig(std::unique_ptr<Rendering::IDevice> device)
        : m_Device(std::move(device))
        , m_Persistent(m_Device.get())
        , m_Transient(m_Device.get())
        , m_Ring(m_Device.get(), 2, 1024 * 1024)
        , m_Frame(m_Device.get(), &m_Persistent, &m_Transient, &m_Ring)
        , m_Readback(m_Device->CreateReadbackBuffer(kPixelCount * 4u, "GizmoRig.Readback"))
    {
    }

    ~GizmoRig()
    {
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(m_Readback);
        ReleaseGizmoGroups(kView);
    }

    // `orthoHeight` over 0 gives the context an orthographic line width; the projection stays the same.
    Image Draw(const RecordGizmos& record, float orthoHeight = 0.0f)
    {
        ResetGizmoLineGroups(kView);
        ResetGizmoTriangleGroups(kView);
        const Rendering::CameraData camera = MakeGizmoTestView(kEye, kForward);
        GizmoRenderContext context(kView, kView, camera, &kEye);
        if (orthoHeight > 0.0f)
            context.SetOrthoHeight(orthoHeight);
        record(context);

        m_Frame.BeginFrame(m_FrameIndex++);
        const GizmoOverlayGeometry geometry = UploadGizmoGeometry(m_Frame, context, camera.viewRel);
        EXPECT_TRUE(EnsureGizmoGeometryPipelines(*m_Device, m_Pipelines)) << "a gizmo shader package did not load";
        auto cameraBlock = m_Frame.AllocUpload<Rendering::CameraData>();
        *cameraBlock.Ptr = camera;
        const RG::RGTexture color = CreateTarget("GizmoRig.Color", Rendering::TextureFormat::RGBA8_UNORM,
                                                 Rendering::TextureUsage::RenderTarget |
                                                     Rendering::TextureUsage::TransferSrc);
        const RG::RGTexture depth =
            CreateTarget("GizmoRig.Depth", Rendering::TextureFormat::D32_FLOAT, Rendering::TextureUsage::DepthStencil);
        m_Frame.AddPass(
            "GizmoRig.Draw", Rendering::PassPhase::kOverlay,
            [&](RG::RGPassBuilder& pass)
            {
                RG::RGAttachmentOps clear{};
                clear.Load = RG::RGLoadOp::Clear;
                pass.AttachColor(0, color, clear);
                pass.AttachDepth(depth, clear);
            },
            [ids = m_Pipelines, block = GizmoCameraBlock{cameraBlock.Buffer, cameraBlock.Offset},
             geometry](RG::RGContext& context)
            {
                context.Cmd->SetViewport(0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize));
                context.Cmd->SetScissor(0, 0, static_cast<int>(kSize), static_cast<int>(kSize));
                RecordGizmoGeometry(context, ids, block, geometry);
            });
        m_Frame.AddPass(
            "GizmoRig.Readback", Rendering::PassPhase::kFinalize,
            [&](RG::RGPassBuilder& pass)
            {
                pass.Read(color, RG::RGTextureRead::CopySrc);
                pass.PreventCulling();
            },
            [color, readback = m_Readback](RG::RGContext& context) {
                context.Cmd->CopyTextureSubresourceToBuffer(context.GetTexture(color), 0, 0, readback, kSize, kSize);
            });
        m_Frame.Execute();
        m_Device->WaitForIdle();
        const auto* mapped = static_cast<const std::uint8_t*>(m_Device->MapBuffer(m_Readback));
        Image image(mapped, mapped + kPixelCount * 4u);
        m_Device->UnmapBuffer(m_Readback);
        return image;
    }

private:
    RG::RGTexture CreateTarget(const char* name, Rendering::TextureFormat format, Rendering::TextureUsage usage)
    {
        Rendering::TextureDesc desc{};
        desc.width = kSize;
        desc.height = kSize;
        desc.format = static_cast<std::uint32_t>(format);
        desc.usage = static_cast<std::uint32_t>(usage);
        desc.debugName = name;
        return m_Frame.CreateTexture(name, desc);
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    RG::RGResourcePool m_Persistent;
    RG::RGTransientPool m_Transient;
    RG::RGUploadRing m_Ring;
    RG::RGFrame m_Frame;
    Rendering::BufferHandle m_Readback;
    GizmoPipelineIdCache::Ids m_Pipelines;
    std::uint64_t m_FrameIndex = 0;
};

std::unique_ptr<GizmoRig> MakeRig()
{
    Rendering::Utils::SetShaderPathResolver(
        +[](const std::filesystem::path& relative) -> std::filesystem::path
        { return std::filesystem::path(GIZMO_TEST_SHADER_OUTPUT_DIR).parent_path() / relative; });
    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Auto;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    auto device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    return std::make_unique<GizmoRig>(std::move(device));
}

std::size_t CoveredPixels(const Image& image)
{
    std::size_t count = 0;
    for (std::size_t i = 0; i < kPixelCount; ++i)
        count += image[i * 4u + 3u] != 0u ? 1u : 0u;
    return count;
}

std::size_t DifferentPixels(const Image& a, const Image& b)
{
    std::size_t count = 0;
    for (std::size_t i = 0; i < kPixelCount; ++i)
    {
        for (std::size_t channel = 0; channel < 4u; ++channel)
        {
            if (std::abs(static_cast<int>(a[i * 4u + channel]) - static_cast<int>(b[i * 4u + channel])) > 1)
            {
                ++count;
                break;
            }
        }
    }
    return count;
}

// The images agree but for the edge pixels that a rounded vertex can move across a sample.
void ExpectSameImage(const Image& instanced, const Image& plain, std::size_t fewestPixels, const char* what)
{
    EXPECT_GE(CoveredPixels(plain), fewestPixels) << what << ": positive control, the plain vertices cover pixels";
    EXPECT_LE(DifferentPixels(instanced, plain), CoveredPixels(plain) / 200u) << what;
}

GizmoPoint At(const GizmoRenderContext& context, const Vector3& position)
{
    return context.ToDrawFrame(WorldPosition::FromVector3(position));
}

// The quad that a thick line stands for: offset across the line and the line of sight by the half width at its middle.
std::array<GizmoPoint, 6> ThickLineQuad(const GizmoRenderContext& context, const Vector3& from, const Vector3& to,
                                        float halfWidth)
{
    const GizmoPoint a = At(context, from);
    const GizmoPoint b = At(context, to);
    const Vector3 view = GizmoPoint::Midpoint(a, b) - context.ToDrawFrame(kEye);
    const Vector3 offset = Vector3::Cross(b - a, view).NormalizeOrZero() * halfWidth;
    return {a - offset, a + offset, b + offset, a - offset, b + offset, b - offset};
}

const std::vector<std::array<Vector3, 2>> kLines = {{{Vector3(-3.0f, 0.0f, 2.0f), Vector3(4.0f, 1.0f, 3.0f)}},
                                                    {{Vector3(0.0f, -3.0f, 4.0f), Vector3(0.5f, 5.0f, 1.0f)}},
                                                    {{Vector3(-4.0f, 4.0f, 12.0f), Vector3(2.0f, -2.0f, 1.0f)}}};

} // namespace

// In each width mode a thick line covers the pixels of the camera-facing quad with the same half width: a width in the
// world, a width that grows with the distance, one that grows with its square root, and an orthographic width.
TEST(GizmoInstanceShaderTests, AThickLineCoversItsCameraFacingQuad)
{
    const auto rig = MakeRig();
    if (!rig)
        GTEST_SKIP() << "no graphics device";
    struct WidthCase
    {
        const char* Name;
        float Thickness;
        bool ConstantScreen;
        bool Smart;
        float OrthoHeight;
        float (*HalfWidth)(float thickness, float distance);
    };
    const WidthCase cases[] = {
        {"world", 6.0f, false, false, 0.0f, [](float thickness, float) { return thickness * 0.01f; }},
        {"screen", 6.0f, true, false, 0.0f,
         [](float thickness, float distance) { return thickness * 0.0011f * distance; }},
        {"smart", 6.0f, true, true, 0.0f,
         [](float thickness, float distance)
         { return thickness * 0.0011f * std::sqrt(distance * kGizmoSmartDistanceReference); }},
        {"orthographic", 6.0f, true, false, 12.0f,
         [](float thickness, float) { return thickness * 0.0011f * 12.0f * kOrthoEffectiveDistanceFactor; }}};
    for (const WidthCase& width : cases)
    {
        const Image instanced = rig->Draw(
            [&width](GizmoRenderContext& context)
            {
                for (const auto& line : kLines)
                    DrawThickLine(context, At(context, line[0]), At(context, line[1]), kWhite, width.Thickness,
                                  width.ConstantScreen, width.Smart);
            },
            width.OrthoHeight);
        const Image plain = rig->Draw(
            [&width](GizmoRenderContext& context)
            {
                for (const auto& line : kLines)
                {
                    const float distance = ((line[0] + line[1]) * 0.5f - (kEye - WorldPosition{})).Length();
                    const auto quad =
                        ThickLineQuad(context, line[0], line[1], width.HalfWidth(width.Thickness, distance));
                    context.DrawTriangles(quad.data(), quad.size(), kWhite);
                }
            },
            width.OrthoHeight);
        ExpectSameImage(instanced, plain, 200u, width.Name);
    }
}

// A cube and a sphere marker cover the pixels of the solid box and sphere primitives of the same size.
TEST(GizmoInstanceShaderTests, AMarkerCoversItsSolid)
{
    const auto rig = MakeRig();
    if (!rig)
        GTEST_SKIP() << "no graphics device";
    const Vector3 centers[] = {Vector3(-1.0f, 0.0f, 1.0f), Vector3(2.0f, 1.5f, 4.0f), Vector3(-2.5f, -1.0f, 6.0f)};
    constexpr float kHalfExtent = 0.6f;
    const Vector3 halfExtents(kHalfExtent, kHalfExtent, kHalfExtent);
    const std::array<Vector3, 3> worldAxes = {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                                              Vector3(0.0f, 0.0f, 1.0f)};
    for (const GizmoMarkerShape shape : {GizmoMarkerShape::Cube, GizmoMarkerShape::Sphere})
    {
        const Image instanced = rig->Draw(
            [&](GizmoRenderContext& context)
            {
                for (const Vector3& center : centers)
                {
                    const GizmoMarker marker{At(context, center).FromRenderOrigin(), kHalfExtent};
                    context.DrawMarkers(shape, {&marker, 1u}, kWhite);
                }
            });
        const Image plain = rig->Draw(
            [&](GizmoRenderContext& context)
            {
                for (const Vector3& center : centers)
                {
                    if (shape == GizmoMarkerShape::Cube)
                        context.DrawSolidOrientedBox(At(context, center), halfExtents, worldAxes, kWhite);
                    else
                        context.DrawSolidSphere(At(context, center), kHalfExtent, kWhite);
                }
            });
        ExpectSameImage(instanced, plain, 200u, shape == GizmoMarkerShape::Cube ? "cube" : "sphere");
    }
}

// An instance of a line shape covers the pixels of its lines placed by the three axes, in the instance's own color.
TEST(GizmoInstanceShaderTests, ALineShapeCoversItsPlacedLines)
{
    const auto rig = MakeRig();
    if (!rig)
        GTEST_SKIP() << "no graphics device";
    static const GizmoLineShape shape({Vector3(-1.0f, 0.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, -1.0f, 0.5f),
                                       Vector3(0.0f, 1.0f, -0.5f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.3f, 0.4f, 1.0f)});
    const Vector3 axisX(1.5f, 0.2f, 0.0f);
    const Vector3 axisY(-0.3f, 2.0f, 0.4f);
    const Vector3 axisZ(0.0f, 0.5f, 3.0f);
    struct Placement
    {
        Vector3 Center;
        Color InstanceColor;
    };
    const Placement placements[] = {{Vector3(-1.0f, 0.0f, 1.0f), Color(1.0f, 0.2f, 0.1f, 1.0f)},
                                    {Vector3(2.0f, 1.0f, 3.0f), Color(0.1f, 0.9f, 0.4f, 0.5f)}};
    const Image instanced = rig->Draw(
        [&](GizmoRenderContext& context)
        {
            for (const Placement& placement : placements)
                context.DrawLineShape(shape, At(context, placement.Center), axisX, axisY, axisZ, placement.InstanceColor);
        });
    const Image plain = rig->Draw(
        [&](GizmoRenderContext& context)
        {
            for (const Placement& placement : placements)
            {
                std::vector<Vector3> lines;
                for (const Vector3& point : shape.GetLines())
                    lines.push_back(axisX * point.x + axisY * point.y + axisZ * point.z);
                context.DrawColoredLines(At(context, placement.Center), lines.data(), lines.size() / 2u,
                                         placement.InstanceColor);
            }
        });
    ExpectSameImage(instanced, plain, 200u, "line shape");
}
