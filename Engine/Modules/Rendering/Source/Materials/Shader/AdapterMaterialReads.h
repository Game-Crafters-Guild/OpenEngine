#pragma once

// The forward adapter's own `@property` reads (Adapters/adapter_forward.glsl), private to Rendering:
// the material validation gates its ignored-key rule on them and the composer seeds SurfaceOutput from them.

#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <array>
#include <string_view>

namespace GameEngine::Rendering
{

// One `@property` read of the forward adapter: the keyword a variant must have before the adapter
// reads the key, and whether DefaultSurfaceOutput() starts from the declared value, because the key
// is also a SurfaceOutput field.
struct AdapterMaterialRead
{
    std::string_view Name;
    MaterialKeyword ReadUnder = MaterialKeyword::None;
    bool SeedsSurfaceOutput = false;
};

// The adapter's reads in its declaration order. A test keeps the names equal to the adapter's lines,
// each seed flag equal to SurfaceOutput's fields, and each unseeded read's keyword equal to its #if block.
inline constexpr std::array<AdapterMaterialRead, 4> kAdapterMaterialReads{{
    {"alphaCutoff", MaterialKeyword::AlphaTest, false},
    {"specularIor", MaterialKeyword::None, true},
    {"transmissionColor", MaterialKeyword::Transmission, true},
    {"transmissionWeight", MaterialKeyword::Transmission, true},
}};

} // namespace GameEngine::Rendering
