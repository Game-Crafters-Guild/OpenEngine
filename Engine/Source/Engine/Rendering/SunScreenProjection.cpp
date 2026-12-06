#include "Engine/Rendering/SunScreenProjection.h"

#include "Engine/Rendering/RenderOrigin.h"

namespace GameEngine::Engine::Renderer
{

using namespace ::GameEngine::Rendering;

namespace
{

// A position through a column-major view-projection to NDC; empty at or behind the camera.
std::optional<Mathematics::Vector3> ProjectThroughToNdc(const Mathematics::Matrix4x4& viewProj,
                                                        const Mathematics::Vector3& position)
{
    const float x = position.x;
    const float y = position.y;
    const float z = position.z;
    const float cx = viewProj[0][0] * x + viewProj[1][0] * y + viewProj[2][0] * z + viewProj[3][0];
    const float cy = viewProj[0][1] * x + viewProj[1][1] * y + viewProj[2][1] * z + viewProj[3][1];
    const float cz = viewProj[0][2] * x + viewProj[1][2] * y + viewProj[2][2] * z + viewProj[3][2];
    const float cw = viewProj[0][3] * x + viewProj[1][3] * y + viewProj[2][3] * z + viewProj[3][3];
    if (cw <= 1e-5f)
        return std::nullopt;
    return Mathematics::Vector3(cx / cw, cy / cw, cz / cw);
}

} // namespace

std::optional<Mathematics::Vector3> ProjectToNdc(const CameraData& camera, const Mathematics::WorldPosition& position)
{
    return ProjectThroughToNdc(camera.viewProjRel, ViewRelativePoint(camera, position));
}

std::optional<Mathematics::Vector3> ProjectSunDirectionToNdc(const CameraData& camera, const Mathematics::Vector3& direction)
{
    if (camera.cameraPos.w < 0.5f)
    {
        const float cx = camera.viewProj[0][0] * direction.x + camera.viewProj[1][0] * direction.y +
                         camera.viewProj[2][0] * direction.z;
        const float cy = camera.viewProj[0][1] * direction.x + camera.viewProj[1][1] * direction.y +
                         camera.viewProj[2][1] * direction.z;
        const float cw = camera.viewProj[0][3] * direction.x + camera.viewProj[1][3] * direction.y +
                         camera.viewProj[2][3] * direction.z;
        if (cw <= 1e-5f)
            return std::nullopt;
        return Mathematics::Vector3(cx / cw, cy / cw, 0.0f);
    }

    // The point relative to the camera's render origin, from the exact eye, through the rebased view-projection.
    constexpr float kOrthoSunDistance = 1000.0f;
    const std::optional<Mathematics::Vector3> ndc =
        ProjectThroughToNdc(camera.viewProjRel, CameraEyeRelativeToOrigin(camera) + direction * kOrthoSunDistance);
    if (!ndc)
        return std::nullopt;
    return Mathematics::Vector3(ndc->x, ndc->y, 0.0f);
}

} // namespace GameEngine::Engine::Renderer
