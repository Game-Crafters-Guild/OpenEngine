#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/CameraAspectRatio.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraDerivation.h"
#include "Rendering/Passes/PixelPerfectUpscalePass.h"
#include <gtest/gtest.h>
#include <array>
#include <bit>
#include <cmath>
#include <limits>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

TEST(PixelPerfectCamera, OrthoDisplayGridTracksCompensatedRasterAcrossPanning)
{
    CameraData camera{};
    camera.view = camera.proj = Mathematics::Matrix4x4::Identity();
    camera.proj[0][0] = camera.proj[1][1] = 0.02f;
    constexpr uint32_t width = 161, height = 91;
    for (float pan : {-1.25f, -0.35f, 0.0f, 0.25f, 0.4f, 1.75f})
    {
        camera.view[3][0] = pan;
        camera.view[3][1] = -pan;
        // The view has no turn, so its eye is the negated translation.
        SetCameraEye(camera, Mathematics::WorldPosition{-pan, pan, 0.0});
        Mathematics::Vector4 uv;
        const auto snapped = StabilizeCameraToPixelGrid(camera, width, height, 10, uv);
        const Mathematics::Vector4 grid{1.0f / width, 1.0f / height, -uv[2] / uv[0], -uv[3] / uv[1]};
        for (int axis = 0; axis < 2; ++axis)
        {
            const float size = float(axis == 0 ? width : height);
            // The texel is a sum of order-one float terms scaled by (size + 2), so its rounding error is a
            // few float epsilons of that scale (at most 1.6 measured at 161 px, constant across widths).
            const float tolerance = 4.0f * std::numeric_limits<float>::epsilon() * (size + 2);
            for (float screen : {0.0f, 0.001f, 0.37f, 0.999f, 1.0f})
            {
                const float cell = std::floor((screen - grid[axis + 2]) / grid[axis]);
                const float center = (cell + 0.5f) * grid[axis] + grid[axis + 2];
                const float texel = (center * uv[axis] + 0.5f * (1 - uv[axis]) + uv[axis + 2]) * (size + 2);
                EXPECT_NEAR(texel, cell + 1.5f, tolerance);
            }
        }
        const float rasterU = snapped.viewProj[3][0] * 0.5f + 0.5f;
        const float displayU = (rasterU - 0.5f * (1 - uv[0]) - uv[2]) / uv[0];
        const float cell = std::floor((displayU - grid[2]) / grid[0]);
        const float displayCenter = (cell + 0.5f) * grid[0] + grid[2];
        const float worldSample = ((displayCenter - 0.5f) * 2.0f) / camera.proj[0][0] - camera.view[3][0];
        EXPECT_NEAR(worldSample, 0.0f, 2e-5f);
    }
}

TEST(PixelPerfectCamera, ActiveCameraSnapsInScreenAxesAndPreservesTransform)
{
    RenderServices services;
    const auto cameraId = services.Views().AllocateCamera("PixelPerfect.Test");
    const auto viewId = services.Views().AllocateView("PixelPerfect.Test", cameraId);
    Engine::Renderer::Camera camera;
    camera.params.Perspective = false;
    camera.params.PixelPerfect = true;
    camera.params.PixelPerfectPixelSnap = true;
    camera.params.PixelPerfectPixelsPerUnit = 10;
    camera.params.PixelPerfectReferenceWidth = 161;
    camera.params.PixelPerfectReferenceHeight = 91;
    for (float angle : {0.0f, 0.7f, 1.5707963f})
    {
        Mathematics::Matrix4x4 basis;
        float* rotation = basis.Data();
        rotation[0] = rotation[5] = std::cos(angle);
        rotation[1] = std::sin(angle);
        rotation[4] = -std::sin(angle);
        for (float pan : {-0.17f, -0.04f, 0.0f, 0.04f, 0.17f})
        {
            camera.SetPose(basis, Mathematics::WorldPosition{pan, -pan, 0.0});
            const float* matrix = camera.WorldTransform().Data();
            ApplyActiveCameraAspect(services, viewId, cameraId, camera, 483, 273);
            const auto* actual = services.Views().FindCameraData(cameraId);
            ASSERT_NE(actual, nullptr);
            const auto state = services.Views().GetViewPixelPerfect(viewId);
            ASSERT_TRUE(state.Active);
            const auto view = camera.ComputeViewMatrix();
            for (int axis = 0; axis < 2; ++axis)
            {
                const float original = view.Data()[12 + axis];
                const float snapped = std::round(original * 10.0f) / 10.0f;
                EXPECT_NEAR(actual->viewProj[3][axis], snapped * actual->proj[axis][axis], 1e-5f);
                const float fraction = axis == 0 ? state.FracX : state.FracY;
                EXPECT_NEAR(fraction, (snapped - original) * 10.0f, 1e-5f);
            }
            EXPECT_FLOAT_EQ(matrix[12], pan);
            EXPECT_FLOAT_EQ(matrix[13], -pan);
        }
    }
}

// The snap moves the raster to the texel grid and the upscale window moves back by the remainder.
// So the world point at the window center is the true eye at every sub-texel pan, not the snapped eye.
TEST(PixelPerfectCamera, SampleWindowCenterFollowsTheEyeBetweenSnaps)
{
    RenderServices services;
    const auto cameraId = services.Views().AllocateCamera("PixelPerfect.Window");
    const auto viewId = services.Views().AllocateView("PixelPerfect.Window", cameraId);
    Engine::Renderer::Camera camera;
    camera.params.Perspective = false;
    camera.params.PixelPerfect = true;
    camera.params.PixelPerfectPixelSnap = true;
    camera.params.PixelPerfectPixelsPerUnit = 10;
    camera.params.PixelPerfectReferenceWidth = 161;
    camera.params.PixelPerfectReferenceHeight = 91;
    // Pan steps in meters: 0.13 and 0.07 texels at 10 pixels per unit, so each axis crosses snaps.
    constexpr double kStepX = 0.013;
    constexpr double kStepY = -0.007;
    constexpr int kSteps = 25;
    // A thousandth of a texel; a window that moves the wrong way is off by up to one texel.
    constexpr float kToleranceMeters = 1e-4f;
    for (int step = 0; step < kSteps; ++step)
    {
        const double eyeX = kStepX * step;
        const double eyeY = kStepY * step;
        camera.SetPose(Mathematics::Matrix4x4{}, Mathematics::WorldPosition{eyeX, eyeY, 0.0});
        ApplyActiveCameraAspect(services, viewId, cameraId, camera, 483, 273);
        const auto* data = services.Views().FindCameraData(cameraId);
        ASSERT_NE(data, nullptr);
        const auto state = services.Views().GetViewPixelPerfect(viewId);
        ASSERT_TRUE(state.Active);
        const Mathematics::Vector2 origin = Passes::PixelPerfectSampleWindowOrigin(state.FracX, state.FracY);
        // Window center in source texels; columns grow with NDC X, rows grow against NDC Y.
        const float centerX = origin.x + 0.5f * static_cast<float>(state.ReferenceWidth);
        const float centerY = origin.y + 0.5f * static_cast<float>(state.ReferenceHeight);
        const float ndcX = 2.0f * centerX / static_cast<float>(state.PaddedWidth) - 1.0f;
        const float ndcY = 1.0f - 2.0f * centerY / static_cast<float>(state.PaddedHeight);
        const float worldX = (ndcX - data->viewProj[3][0]) / data->viewProj[0][0];
        const float worldY = (ndcY - data->viewProj[3][1]) / data->viewProj[1][1];
        EXPECT_NEAR(worldX, eyeX, kToleranceMeters) << "step " << step << ", FracX " << state.FracX;
        EXPECT_NEAR(worldY, eyeY, kToleranceMeters) << "step " << step << ", FracY " << state.FracY;
    }
}

TEST(PixelPerfectCamera, DisabledPixelSnapPreservesProjectionAndZeroCompensation)
{
    RenderServices services;
    const auto cameraId = services.Views().AllocateCamera("PixelPerfect.Disabled");
    const auto viewId = services.Views().AllocateView("PixelPerfect.Disabled", cameraId);
    Engine::Renderer::Camera camera;
    camera.params.Perspective = false;
    camera.params.PixelPerfect = true;
    camera.params.PixelPerfectPixelSnap = false;
    camera.params.PixelPerfectPixelsPerUnit = 10;
    camera.SetPose(Mathematics::Matrix4x4{}, Mathematics::WorldPosition{0.037f, 0.0, 0.0});
    ApplyActiveCameraAspect(services, viewId, cameraId, camera, 640, 360);
    const auto state = services.Views().GetViewPixelPerfect(viewId);
    const auto expected = camera.ToCameraData(float(state.PaddedWidth) / state.PaddedHeight,
                                               float(state.PaddedHeight) / 10.0f);
    const auto* actual = services.Views().FindCameraData(cameraId);
    ASSERT_NE(actual, nullptr);
    EXPECT_FLOAT_EQ(state.FracX, 0.0f);
    EXPECT_FLOAT_EQ(state.FracY, 0.0f);
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_FLOAT_EQ(actual->viewProj[column][row], expected.viewProj[column][row]);
}

namespace
{
// A pixel-perfect camera with the snap on, 10 pixels per unit, on a 161 x 91 reference raster.
Engine::Renderer::Camera SnappingCamera()
{
    Engine::Renderer::Camera camera;
    camera.params.Perspective = false;
    camera.params.PixelPerfect = true;
    camera.params.PixelPerfectPixelSnap = true;
    camera.params.PixelPerfectPixelsPerUnit = 10;
    camera.params.PixelPerfectReferenceWidth = 161;
    camera.params.PixelPerfectReferenceHeight = 91;
    return camera;
}

// A camera basis turned by `radians` in the view plane, about the camera's forward (+Z).
Mathematics::Matrix4x4 RollBasis(float radians)
{
    Mathematics::Matrix4x4 basis;
    float* rotation = basis.Data();
    rotation[0] = rotation[5] = std::cos(radians);
    rotation[1] = std::sin(radians);
    rotation[4] = -std::sin(radians);
    return basis;
}

// The position of a world point on the raster, in texels from the raster's lower corner, through the camera's
// snapped viewProjRel: the projection the vertex stage uses.
Mathematics::Vector2 RasterTexelOf(const CameraData& camera, const Mathematics::WorldPosition& point, uint32_t width,
                                   uint32_t height)
{
    const Mathematics::Vector3 relative = ViewRelativePoint(camera, point);
    const Mathematics::Matrix4x4& viewProj = camera.viewProjRel;
    const double clipX = double(viewProj[0][0]) * relative.x + double(viewProj[1][0]) * relative.y +
                         double(viewProj[2][0]) * relative.z + viewProj[3][0];
    const double clipY = double(viewProj[0][1]) * relative.x + double(viewProj[1][1]) * relative.y +
                         double(viewProj[2][1]) * relative.z + viewProj[3][1];
    return Mathematics::Vector2{static_cast<float>((clipX * 0.5 + 0.5) * width),
                                static_cast<float>((clipY * 0.5 + 0.5) * height)};
}

// The distance from `a` to `b` on a circle of one texel: 0 when both fall at the same place in their texels.
double TexelPhaseDistance(double a, double b)
{
    const double difference = (a - std::floor(a)) - (b - std::floor(b));
    return std::abs(difference - std::round(difference));
}
} // namespace

// 300 km out the snap keeps a world point at one place in its texel while the camera pans, as near the origin. A
// 32-bit view translation steps by 31.25 mm there, 0.3 of a 0.1 m texel, so a snap that reads it moves the point.
// A view turned in its plane pans across the sector edge at x = 300544 m: a grid anchored to the sector's origin
// in place of the world's jumps there by a fraction of a texel.
TEST(PixelPerfectCamera, FarFromTheOriginTheSnapHoldsAWorldPointInItsTexel)
{
    RenderServices services;
    const auto cameraId = services.Views().AllocateCamera("PixelPerfect.FarPan");
    const auto viewId = services.Views().AllocateView("PixelPerfect.FarPan", cameraId);
    Engine::Renderer::Camera camera = SnappingCamera();
    constexpr double kStepX = 0.013;
    constexpr double kStepY = -0.007;
    constexpr int kSteps = 25;
    // A thousandth of a texel. A snap that reads a 32-bit translation moves the point by up to 0.29 texel on X and
    // 0.24 on Y.
    constexpr double kToleranceTexels = 1e-3;
    struct PanStart
    {
        Mathematics::WorldPosition Eye;
        float RollRadians = 0.0f;
    };
    const std::array<PanStart, 3> starts{PanStart{{300000.17, 299999.71, 0.0}, 0.0f},
                                         PanStart{{0.17, -0.29, 0.0}, 0.0f},
                                         PanStart{{300543.9, 299999.71, 0.0}, 0.7f}};
    for (const PanStart& pan : starts)
    {
        const Mathematics::WorldPosition& start = pan.Eye;
        const Mathematics::WorldPosition point{start.X + 1.3, start.Y - 0.6, 5.0};
        const Mathematics::Matrix4x4 basis = RollBasis(pan.RollRadians);
        Mathematics::Vector2 first;
        for (int step = 0; step < kSteps; ++step)
        {
            camera.SetPose(basis,
                           Mathematics::WorldPosition{start.X + kStepX * step, start.Y + kStepY * step, 0.0});
            ApplyActiveCameraAspect(services, viewId, cameraId, camera, 483, 273);
            const auto* data = services.Views().FindCameraData(cameraId);
            ASSERT_NE(data, nullptr);
            const auto state = services.Views().GetViewPixelPerfect(viewId);
            ASSERT_TRUE(state.Active);
            const Mathematics::Vector2 texel = RasterTexelOf(*data, point, state.PaddedWidth, state.PaddedHeight);
            if (step == 0)
                first = texel;
            EXPECT_LT(TexelPhaseDistance(texel.x, first.x), kToleranceTexels)
                << "start x " << start.X << ", roll " << pan.RollRadians << ", step " << step;
            EXPECT_LT(TexelPhaseDistance(texel.y, first.y), kToleranceTexels)
                << "start x " << start.X << ", roll " << pan.RollRadians << ", step " << step;
        }
    }
}

// In render origin sector (0,0,0) the snap reads the full-world view translation: the snapped projection is the one
// that translation gives, bit for bit, at turned poses whose eyes no fp32 value holds.
TEST(PixelPerfectCamera, NearTheOriginTheSnapKeepsTheBitsOfTheFullWorldTranslation)
{
    RenderServices services;
    const auto cameraId = services.Views().AllocateCamera("PixelPerfect.NearBits");
    const auto viewId = services.Views().AllocateView("PixelPerfect.NearBits", cameraId);
    Engine::Renderer::Camera camera = SnappingCamera();
    for (float angle : {0.0f, 0.7f})
    {
        const Mathematics::Matrix4x4 basis = RollBasis(angle);
        for (const Mathematics::WorldPosition& eye :
             {Mathematics::WorldPosition{0.0137, -3.21, 0.0}, Mathematics::WorldPosition{401.73, 12.0371, 0.0}})
        {
            camera.SetPose(basis, eye);
            ApplyActiveCameraAspect(services, viewId, cameraId, camera, 483, 273);
            const auto* actual = services.Views().FindCameraData(cameraId);
            ASSERT_NE(actual, nullptr);
            ASSERT_EQ(actual->renderOriginSector[0], 0);
            const auto state = services.Views().GetViewPixelPerfect(viewId);
            const CameraData unsnapped = camera.ToCameraData(float(state.PaddedWidth) / state.PaddedHeight,
                                                             float(state.PaddedHeight) / 10.0f);
            // The snap of the full-world translation, as StabilizeCameraToPixelGrid computes it from double terms.
            const double pixelX = 2.0 / (std::abs(unsnapped.proj[0][0]) * state.PaddedWidth);
            const double pixelY = 2.0 / (std::abs(unsnapped.proj[1][1]) * state.PaddedHeight);
            const double x = unsnapped.view[3][0] / pixelX;
            const double y = unsnapped.view[3][1] / pixelY;
            const float shiftX = static_cast<float>(2.0 * (std::round(x) - x) / state.PaddedWidth);
            const float shiftY = static_cast<float>(2.0 * (std::round(y) - y) / state.PaddedHeight);
            for (int column = 0; column < 4; ++column)
            {
                const float expectedX = unsnapped.proj[column][0] + shiftX * unsnapped.proj[column][3];
                const float expectedY = unsnapped.proj[column][1] + shiftY * unsnapped.proj[column][3];
                EXPECT_EQ(std::bit_cast<uint32_t>(actual->proj[column][0]), std::bit_cast<uint32_t>(expectedX))
                    << "angle " << angle << ", eye x " << eye.X << ", column " << column;
                EXPECT_EQ(std::bit_cast<uint32_t>(actual->proj[column][1]), std::bit_cast<uint32_t>(expectedY))
                    << "angle " << angle << ", eye x " << eye.X << ", column " << column;
            }
        }
    }
}

// Past 512 m the vertex stage projects through viewProjRel, so it must carry the snap of viewProj.
TEST(PixelPerfectCamera, RebasedViewProjectionCarriesTheSnapPastTheFirstSector)
{
    RenderServices services;
    const auto cameraId = services.Views().AllocateCamera("PixelPerfect.Far");
    const auto viewId = services.Views().AllocateView("PixelPerfect.Far", cameraId);
    Engine::Renderer::Camera camera;
    camera.params.Perspective = false;
    camera.params.PixelPerfect = true;
    camera.params.PixelPerfectPixelSnap = true;
    camera.params.PixelPerfectPixelsPerUnit = 10;
    constexpr float kEyeX = 2000.17f; // sector 2, 0.3 px off the pixel grid
    camera.SetPose(Mathematics::Matrix4x4{}, Mathematics::WorldPosition{kEyeX, 0.0, 0.0});
    ApplyActiveCameraAspect(services, viewId, cameraId, camera, 483, 273);
    const auto* actual = services.Views().FindCameraData(cameraId);
    ASSERT_NE(actual, nullptr);
    ASSERT_EQ(actual->renderOriginSector[0], 2);
    const Mathematics::Matrix4x4 expected = actual->proj * actual->viewRel;
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_NEAR(actual->viewProjRel[column][row], expected[column][row], 1e-5f);
}
