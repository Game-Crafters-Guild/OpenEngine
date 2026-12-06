#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Materials/MaterialDocument.h"

#include <string>

namespace GameEngine::Testing
{

// A StandardPBR material document named `name`, on the standard surface.
inline MaterialDocument StandardDocument(const std::string& name)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    return doc;
}

// One HDR color target over a D32 depth.
inline Rendering::PipelineFormatKey HdrTargetFormats()
{
    Rendering::PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = Rendering::TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = Rendering::TextureFormat::D32_FLOAT;
    return formats;
}

} // namespace GameEngine::Testing
