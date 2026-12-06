// The sky light's irradiance table (Rendering/Sky/SkyIrradianceTable.h), shared by its bake
// (sky_irradiance_table.comp) and its reader (env_data_ubo.glsl, ibl.glsl).

#ifndef GE_SKY_IRRADIANCE_TABLE_LAYOUT_GLSL
#define GE_SKY_IRRADIANCE_TABLE_LAYOUT_GLSL

// Sun cosine entries per height row, height rows, and cells (entries times heights).
#define GE_SKY_IRRADIANCE_TABLE_ENTRIES 32
#define GE_SKY_IRRADIANCE_TABLE_HEIGHTS 8
#define GE_SKY_IRRADIANCE_TABLE_CELLS 256

// sqrt(sin(20 degrees)): entry i holds the sun cosine s * |s|, s even over [-this, 1].
#define GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT 0.58480234

// Meters: each row's eye sits this far over the row's height, so the march starts in air.
#define GE_SKY_IRRADIANCE_TABLE_LIFT 1.0

#endif
