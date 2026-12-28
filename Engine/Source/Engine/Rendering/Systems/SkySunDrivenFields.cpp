#include "Engine/Rendering/Systems/SkySunDrivenFields.h"

#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunIlluminance.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Quaternion.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>

namespace GameEngine::Engine::Renderer
{
namespace
{
// A sky direction of zero length gives the zenith.
constexpr Mathematics::Vector3 kZenith(0.0f, 1.0f, 0.0f);

// Smallest-arc rotation taking unit `from` to unit `to`.
Mathematics::Quaternion RotationFromTo(const Mathematics::Vector3& from,
                                       const Mathematics::Vector3& to)
{
    const float d = std::clamp(Mathematics::Vector3::Dot(from, to), -1.0f, 1.0f);
    if (d >= 0.999999f)
        return Mathematics::Quaternion(1.0f, 0.0f, 0.0f, 0.0f);
    if (d <= -0.999999f)
    {
        Mathematics::Vector3 axis =
            Mathematics::Vector3::Cross(Mathematics::Vector3(1.0f, 0.0f, 0.0f), from);
        if (axis.Length() < 1e-4f)
            axis = Mathematics::Vector3::Cross(Mathematics::Vector3(0.0f, 1.0f, 0.0f), from);
        return Mathematics::Quaternion::FromAxisAngle(axis.Normalize(), std::numbers::pi_v<float>);
    }
    Mathematics::Vector3 axis = Mathematics::Vector3::Cross(from, to).Normalize();
    return Mathematics::Quaternion::FromAxisAngle(axis, std::acos(d));
}

// Orients the light to shine from the sun toward the scene: directionWS = -sunDir, and extraction reads directionWS as
// +col2 = q.Rotate(+Z). It writes the LOCAL Transform: WriteLinkedSunDirection drives only unparented lights, so local
// equals world after the hierarchy runs.
void WriteLightSunDir(Components::Transform& xf, const Mathematics::Vector3& sunDir)
{
    Mathematics::Vector3 shine(-sunDir[0], -sunDir[1], -sunDir[2]);
    const Mathematics::Quaternion q =
        RotationFromTo(Mathematics::Vector3(0.0f, 0.0f, 1.0f), shine.Normalize());
    xf = Components::Transform::FromTRS(xf.GetPosition(), q, xf.GetScale());
}

// Writes the drive's color to the light and reports the color the light now holds.
void WriteLinkedSunColor(ECS::World& world, ECS::EntityHandle lightEntity, const ColorLinear& targetColor,
                         ColorLinear& writtenColor)
{
    const auto* light = world.GetComponent<Components::Light>(lightEntity);

    const ColorLinear tint =
        light->UseColorTemperature ? Components::KelvinToLinearRGB(light->ColorTemperature) : ColorLinear(1.0f, 1.0f, 1.0f);

    writtenColor = ColorLinear(targetColor.r / std::max(tint.r, 1e-4f), targetColor.g / std::max(tint.g, 1e-4f),
                               targetColor.b / std::max(tint.b, 1e-4f));

    // Value-gated write: this runs every frame while the sky drives the sun, so it takes the write grant only when
    // the color changes. An idle frame must not stamp (the IdleEditorStampCount gate).
    if (writtenColor.r == light->Color[0] && writtenColor.g == light->Color[1] && writtenColor.b == light->Color[2])
        return;

    if (auto* lightW = world.GetComponentForWrite<Components::Light>(lightEntity))
    {
        lightW->Color[0] = writtenColor.r;
        lightW->Color[1] = writtenColor.g;
        lightW->Color[2] = writtenColor.b;
    }
}

// Writes the drive's Intensity to the light and reports the value the light now holds.
void WriteLinkedSunIntensity(ECS::World& world, ECS::EntityHandle lightEntity, float intensity, float& writtenIntensity)
{
    writtenIntensity = intensity;
    // Value-gated, as the color: idle frames must not stamp (IdleEditorStampCount gate).
    if (world.GetComponent<Components::Light>(lightEntity)->Intensity == intensity)
        return;
    if (auto* lightW = world.GetComponentForWrite<Components::Light>(lightEntity))
        lightW->Intensity = intensity;
}

// Turns `lightEntity`, which the drive has already checked is drivable, to shine from `write.TowardSun`. It writes
// when the target or the light's basis differs, bit for bit, from the last write; with `write.HoldDirection` false
// (the first frame of a drive) it writes always, so the light holds a rotation times a scale and never a sheared basis.
void WriteLinkedSunDirection(ECS::World& world, ECS::EntityHandle lightEntity, SkySunDriveWrite& write)
{
    const auto* localXf = world.GetComponent<Components::Transform>(lightEntity);
    // A standing hour gives the same target bits every frame and takes no write grant (the IdleEditorStampCount
    // gate); any change of the hour turns the light. The target is compared, not the light's direction: a written
    // basis does not give its direction back bit for bit. A basis that another writer changed is written back.
    const bool sameTarget = std::memcmp(&write.TowardSun, &write.PreviousTowardSun, sizeof(write.TowardSun)) == 0;
    const bool sameBasis = std::memcmp(&localXf->Basis, &write.PreviousBasis, sizeof(localXf->Basis)) == 0;
    if (write.HoldDirection && sameTarget && sameBasis)
    {
        write.WrittenTowardSun = write.PreviousTowardSun;
        write.WrittenBasis = write.PreviousBasis;
        return;
    }
    Components::Transform updatedXf = *localXf;
    WriteLightSunDir(updatedXf, write.TowardSun);
    if (auto* xfW = world.GetComponentForWrite<Components::Transform>(lightEntity))
        *xfW = updatedXf;
    write.WrittenTowardSun = write.TowardSun;
    write.WrittenBasis = updatedXf.Basis;
}

void WriteSunDirection(ECS::World& world, ECS::EntityHandle light, SkySunDriveWrite& write)
{
    WriteLinkedSunDirection(world, light, write);
}

void WriteSunColor(ECS::World& world, ECS::EntityHandle light, SkySunDriveWrite& write)
{
    WriteLinkedSunColor(world, light, write.Color, write.WrittenColor);
}

void WriteSunIntensity(ECS::World& world, ECS::EntityHandle light, SkySunDriveWrite& write)
{
    WriteLinkedSunIntensity(world, light, write.Intensity, write.WrittenIntensity);
}

constexpr std::array<SkySunDrivenFieldRow, 3> kSkySunDrivenFieldRows = {{
    {Components::SkySunIlluminance::kDrivesDirection, ECS::GetComponentTypeId<Components::Transform>(), "rotation",
     &WriteSunDirection},
    {Components::SkySunIlluminance::kDrivesColor, ECS::GetComponentTypeId<Components::Light>(), "color", &WriteSunColor},
    {Components::SkySunIlluminance::kDrivesIntensity, ECS::GetComponentTypeId<Components::Light>(), "intensity",
     &WriteSunIntensity},
}};
} // namespace

std::span<const SkySunDrivenFieldRow> SkySunDrivenFieldRows()
{
    return kSkySunDrivenFieldRows;
}

void ListSkyDrivenFields(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    const ECS::EntityHandle sky = Components::SkySunIlluminance::RenderedSky(world);
    const auto* comp = sky.IsValid() ? world.GetComponent<Components::SkyEnvironment>(sky) : nullptr;
    const ECS::EntityHandle light =
        comp ? Components::SkySunIlluminance::LightSkyWouldDrive(world, *comp) : ECS::EntityHandle{};
    if (!light.IsValid())
        return;
    const uint8 fields = Components::SkySunIlluminance::FieldsSkyDrives(*comp);
    for (const SkySunDrivenFieldRow& row : kSkySunDrivenFieldRows)
    {
        if (fields & row.Field)
            out.push_back({light, row.TargetType, row.Property, sky});
    }
}

} // namespace GameEngine::Engine::Renderer
