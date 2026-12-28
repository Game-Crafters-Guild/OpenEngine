#pragma once

// The fields of its sun light that a sky drives: one table that the sky system writes through and that the sky's
// driven field lister reads (Scene/DrivenFields.h), so the two cannot name different fields.

#include "ECS/ECS.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Vector3.h"
#include "Scene/DrivenFields.h"
#include "Types/Color.h"
#include "Types/Types.h"

#include <span>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{

// What one frame of the sky's drive writes into its sun light, and what the light holds after the writes.
struct SkySunDriveWrite
{
    Mathematics::Vector3 TowardSun{0.0f, 1.0f, 0.0f}; // The direction toward the sun, in world space.
    ColorLinear Color{1.0f, 1.0f, 1.0f};              // The color the light delivers, its own tint not divided out.
    float32 Intensity = 0.0f;                          // In the light's own unit.
    // False on the first frame of a drive: the direction is written even when it is right.
    bool HoldDirection = true;
    // The target and the light's basis after the last direction write: a frame whose target and basis equal them,
    // bit for bit, writes no direction.
    Mathematics::Vector3 PreviousTowardSun{0.0f, 0.0f, 0.0f};
    Mathematics::Matrix3x3 PreviousBasis{};
    ColorLinear WrittenColor{1.0f, 1.0f, 1.0f};             // The color the light holds after the write.
    float32 WrittenIntensity = 0.0f;                       // The Intensity the light holds after the write.
    Mathematics::Vector3 WrittenTowardSun{0.0f, 0.0f, 0.0f}; // The target of the last direction write.
    Mathematics::Matrix3x3 WrittenBasis{};                   // The light's basis after the last direction write.
};

// One field of the sun light that the sky drives: its bit of SkySunIlluminance::FieldsSkyDrives, its component and
// the scene schema's key, and the write of the field.
struct SkySunDrivenFieldRow
{
    uint8 Field = 0;
    ECS::ComponentTypeId TargetType = 0;
    std::string_view Property;
    void (*Write)(ECS::World& world, ECS::EntityHandle light, SkySunDriveWrite& write) = nullptr;
};

// The direction (Transform.rotation), the color (Light.color) and the Intensity (Light.intensity), in the order the
// sky writes them.
std::span<const SkySunDrivenFieldRow> SkySunDrivenFieldRows();

// The driven field lister of SkyEnvironment: the fields of the light that the rendered sky drives now, from the rows
// of SkySunDrivenFieldRows. Registered with the built-in scene schemas.
void ListSkyDrivenFields(ECS::World& world, std::vector<Scene::DrivenField>& out);

} // namespace GameEngine::Engine::Renderer
