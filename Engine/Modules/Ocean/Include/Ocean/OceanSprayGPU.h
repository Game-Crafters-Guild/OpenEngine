#pragma once
#include "Components/Rendering/Ocean.h"
#include "Ocean/OceanFrameStamp.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"
#include <string>
namespace GameEngine::Engine::Renderer
{
class ViewRegistry;
}
namespace GameEngine::Engine::Renderer::Pipeline
{
struct ViewDeclare;
}
namespace GameEngine::Ocean
{
class OceanRenderFeature;
class OceanSprayGPU
{
  public:
    ~OceanSprayGPU();
    void SetSettings(const Components::OceanSurface &surface, float windSpeed, float windDegrees);
    bool Enabled() const
    {
        return m_Surface.Spray;
    }
    bool DeclareForView(Engine::Renderer::Pipeline::ViewDeclare &d, OceanRenderFeature &ocean);

  private:
    friend struct OceanSprayGPUTestAccess;
    bool Initialize(Rendering::IDevice *device);
    struct History
    {
        float Time = 0;
        // Ocean time of the last frame that could emit; once every droplet
        // born by then has landed, a calm view schedules no spray passes.
        float LastEmissionTime = 0;
        // Persistent render-graph buffer names, built on the view's first frame.
        std::string StateName, VisibleName, ArgsName;
        bool Active = false;
        OceanFrameStamp Declared;
    };
    // The view's history, made on first use. The first history registers ReleaseView with `views`.
    History &HistoryForView(Engine::Renderer::ViewRegistry &views, Rendering::ViewId view);
    // Frees the released view's history (ViewRegistry::RegisterViewReleased).
    void ReleaseView(Rendering::ViewId view);
    Rendering::IDevice *m_Device = nullptr;
    Components::OceanSurface m_Surface{};
    float m_WindSpeed = 0, m_WindDegrees = 0;
    Rendering::SamplerHandle m_Sampler{};
    bool m_LoadFailed = false;
    Rendering::ComputePipelineId m_Simulate{}, m_Cull{};
    Rendering::GraphicsPipelineId m_Draw{};
    Rendering::DescriptorSetLayoutDesc m_SimLayout{}, m_CullLayout{}, m_DrawLayout{}, m_OceanLayout{};
    FlatMap<Rendering::ViewId, History> m_History;
    // Erases a view's history when the view is released; made at the first history.
    ScopedSubscription m_ViewReleased;
};
} // namespace GameEngine::Ocean
