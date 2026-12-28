#pragma once

namespace GameEngine::ECS
{
class SystemScheduleBuilder;
} // namespace GameEngine::ECS

namespace GameEngine::Engine::Renderer
{
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline
{
class RenderPipelineNodeRegistry;
} // namespace GameEngine::Engine::Renderer::Pipeline

namespace GameEngine::Ocean
{

class OceanRenderFeature;

// Add the ocean ECS systems to a schedule builder (Extraction phase).
// A host with render services passes a null `headlessFeature`. A headless host (`renderServices == nullptr`) passes the
// engine-owned one: with both null, the world has no ocean.
void AddOceanSystemsToSchedule(ECS::SystemScheduleBuilder& builder,
                               Engine::Renderer::RenderServices* renderServices,
                               OceanRenderFeature* headlessFeature);

// Registers the "OceanRender" pipeline node type.
void RegisterOceanPipelineNodes(Engine::Renderer::Pipeline::RenderPipelineNodeRegistry& registry);

} // namespace GameEngine::Ocean
