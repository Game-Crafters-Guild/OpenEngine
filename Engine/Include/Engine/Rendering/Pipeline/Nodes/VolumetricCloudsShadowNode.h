#pragma once

#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{

/// Draws the shadow map that the volumetric clouds cast (volumetric_clouds_shadow.comp) and publishes it to
/// ShadowMapRenderFeature. Declare it after the bakes of the two noise volumes and before the passes that shade.
/// JSON: { "id": ..., "type": "VolumetricCloudsShadow", "shapeNoise": "CloudShapeNoise", "detailNoise": "CloudDetailNoise" }
class VolumetricCloudsShadowNode final : public IRenderPipelineNode
{
  public:
    const char* GetTypeName() const override { return "VolumetricCloudsShadow"; }
    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void DeclareForView(ViewDeclare& d) override;

  private:
    bool EnsureKernel(Rendering::IDevice& device);

    std::string m_Id;
    std::string m_ShapeNoiseRef = "CloudShapeNoise";
    std::string m_DetailNoiseRef = "CloudDetailNoise";

    Rendering::ComputePipelineId m_PipelineId{};
    Rendering::DescriptorSetLayoutDesc m_Set0Layout{};
    static constexpr size_t kBindingCount = 5;
    /// The shader's binding numbers: the two noise volumes, ViewParams, CloudParams, the map.
    std::array<uint32_t, kBindingCount> m_Bindings{};
    bool m_LoadAttempted = false;
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
