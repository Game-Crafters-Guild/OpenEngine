#pragma once

#include "Types/Color.h"

#include <array>
#include <cstdint>

namespace GameEngine {
namespace Rendering {

// The sky's irradiance on a level face, per unit white sun radiance, against the sun's zenith cosine
// (entry i: mu = s * |s|, s even over [-sqrt(sin 20 degrees), 1]) and the face's height (row j: the
// atmosphere's thickness times (j / 7)^2). Row 0 is the ground. sky_irradiance_table.comp computes it.

/// The number of sun cosine entries in one height row of the sky irradiance table.
inline constexpr uint32_t kSkyIrradianceTableEntries = 32u;

/// The number of height rows in the sky irradiance table.
inline constexpr uint32_t kSkyIrradianceTableHeights = 8u;

/// The number of cells in the sky irradiance table, row after row.
inline constexpr uint32_t kSkyIrradianceTableCells = kSkyIrradianceTableEntries * kSkyIrradianceTableHeights;

/// sqrt(sin(20 degrees)): the table's lowest sun cosine entry is the sun 20 degrees under the horizon.
/// The shaders read it as GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT (sky_irradiance_table_layout.glsl),
/// and the IblShaderContract test keeps the two equal.
inline constexpr float kSkyIrradianceSunCosineFloorRoot = 0.58480234f;

/// The lighting cubes' own sky irradiance at their +Y, as a fraction of the zenith entry's luminance,
/// under which their sky is night: it holds the moon's light, not the sun's sky, so ibl.glsl takes the
/// table's flat term in place of the cubes' direction shape.
inline constexpr float kSkyLightCubeFloor = 1.0e-3f;

/// The bound on a scaled cube read over the point's own irradiance. ibl.glsl holds the same literal,
/// and the IblShaderContract test keeps the two equal. No engine code reads it.
inline constexpr float kSkyLightShapeMax = 8.0f;

/// The table: one irradiance per cell (row * kSkyIrradianceTableEntries + entry), scene-linear RGB per
/// unit white sun radiance.
using SkyIrradianceTable = std::array<ColorLinear, kSkyIrradianceTableCells>;

/// The table in the lighting cubes' units: each entry times `sunRadiance` (the sky-view LUT's sun
/// radiance times the capture's exposure scale) over pi, since the irradiance cube stores E / pi.
SkyIrradianceTable SkyLightIrradianceTable(const SkyIrradianceTable& table, const ColorLinear& sunRadiance);

/// The table at one sun cosine: one irradiance per height row.
using SkyIrradianceColumn = std::array<ColorLinear, kSkyIrradianceTableHeights>;

/// Each height row of `table` at `sunCosine`, between its two nearest entries as sky_light.glsl reads a
/// row (GE_SkyLightSunEntries, GE_SkyLightTableRow). The environment block holds it at the bake eye's sun cosine.
SkyIrradianceColumn SkyIrradianceColumnAt(const SkyIrradianceTable& table, float sunCosine);

/// The luminance under which the cubes' irradiance at the bake eye's up reads as night, in the units of `irradiance`
/// (a SkyLightIrradianceTable): kSkyLightCubeFloor times its ground row's zenith entry's luminance.
float SkyLightCubeFloorLuminance(const SkyIrradianceTable& irradiance);

} // namespace Rendering
} // namespace GameEngine
