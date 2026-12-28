#pragma once

#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RecomputeElision.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Types/Types.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <array>

namespace GameEngine::Engine::Renderer { class RenderServices; struct PostProcessSettings; }
#include <unordered_map>
#include <vector>

namespace GameEngine::Rendering
{
class IDevice;
struct PipelineDesc;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
// Minimal compute node (MVP): dispatches a compute shader with optional output texture/buffer targets.
// JSON shape (schemaVersion 2):
// {
//   "id": "MyCompute",
//   "type": "ComputeShader",
//   "shaderPkg": "my_compute.shaderpkg",
//   "shaderPkgFallbacks": ["my_compute_t16.shaderpkg"], // optional: the same kernel at smaller
//                                // workgroups, largest first, for devices whose limit shaderPkg exceeds
//   "dispatch": { "x": 8, "y": 8, "z": 1 }, // also supports string expressions for x/y/z, of
//                                // renderWidth, renderHeight and the target texture's targetWidth, targetHeight
//   "inputs": { "uSrc": "SomeTexture" },
//   "optionalInputs": [ "uSrc" ], // inputs whose ref may not resolve: such a binding samples the engine's
//                                 // black texture and the dispatch still runs
//   "buffers": { "MySsbo": "SomeBufferRef" },
//   "bufferUsages": { "MySsbo": "StorageRead" }, // optional; StorageRead (default), StorageWrite,
//                                                // or StorageReadWrite (a read-modify-write)
    //   "uniformWrites": { "MyUbo": { "u32x4": [1,2,3,4] } },
    //   "postProcessUniformBuffers": ["PostFxParams"], // fill reflected UBO members from PostProcessSettings
//   "targetTexture": "SomeTexture",
//   "targetBuffer": "SomeBuffer",
//   "runOnce": true // optional: dispatch until it succeeds once, then keep the persistent target
// }
class ComputeShaderNode final : public IRenderPipelineNode
{
  public:
    ~ComputeShaderNode() override;
    const char* GetTypeName() const override { return "ComputeShader"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void DeclareForView(ViewDeclare& d) override;
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override;

  private:
    void EnsureCachedPipeline(GameEngine::Rendering::IDevice* device);
    // True when requiresLights is set and the view's world has no light this frame.
    bool LacksRequiredLights(const RenderServices& services, GameEngine::Rendering::ViewId viewId) const;
    // True when every skipWhen field reads its skip value in `settings`, with the fields derived from
    // the view's `renderHeight`. A field that the settings do not know runs the node.
    bool IsSkippedBy(const PostProcessSettings& settings, uint32_t renderHeight) const;

    std::string m_Id;
    std::string m_Json;

    std::string m_ShaderPkg;
    // "shaderPkgFallbacks": the same kernel at smaller workgroups, largest first. The node runs
    // the first package of shaderPkg and these whose workgroup the device can run; the last one
    // is run regardless, and a device that cannot run it refuses it by name.
    std::vector<std::string> m_ShaderPkgFallbacks;
    // The package the pipeline was built from: shaderPkg or one of its fallbacks.
    std::string m_ActiveShaderPkg;
    std::string m_TargetTextureRef;
    // Blueprint "targetTextureReadWrite": the dispatch imageLoads its target
    // before storing (read-modify-write), so the graph must give the pass
    // ShaderRead visibility of the previous writer, not just write ordering.
    bool m_TargetTextureReadWrite = false;
    std::string m_TargetBufferRef;

    uint32_t m_DispatchX = 1;
    uint32_t m_DispatchY = 1;
    uint32_t m_DispatchZ = 1;
    std::string m_DispatchXExpr;
    std::string m_DispatchYExpr;
    std::string m_DispatchZExpr;
    // Blueprint "asyncCompute": false keeps the dispatch on the graphics queue. When true, a dispatch of more than
    // one workgroup asks for the compute queue.
    bool m_AsyncCompute = true;
    // Effect gate, same contract as FullscreenShaderNode's: when every listed
    // resolved-settings field matches its target value the dispatch is not
    // declared at all, so a disabled effect costs no dispatch AND never
    // materializes this node's target resources. Parsed from JSON
    // "skipWhen": { "fieldName": targetValue, ... }.
    struct SkipWhenField
    {
        std::string Name;
        float Value;
    };
    std::vector<SkipWhenField> m_SkipWhenFields;

    bool m_RunOnce = false;
    bool m_RunOnceDispatched = false;
    uint64_t m_RunOnceDeclaredFrame = UINT64_MAX;
    // Physical texture the completed runOnce dispatch wrote. The done flag is
    // only honored while this texture is still alive: a pool recreation
    // (device rebuild, pipeline reload, project switch) discards the baked
    // content, so a changed handle re-arms the dispatch.
    Rendering::TextureHandle m_RunOnceTargetTex{};
    // Idle recompute elision (blueprint "idleElide": true — DepthMinMax,
    // ClusteredLightCull). Per-view gates over the node's complete dispatch
    // input set: unjittered logic-domain camera bytes + extent + engine
    // content/light/depth-dynamic epochs + persistent-binding physical
    // identities + UBO/push-constant content + dispatch dims. Upload-ring
    // binding OFFSETS are deliberately excluded (fresh alloc every frame);
    // their CONTENT rides the epochs or is appended directly.
    bool m_IdleElide = false;
    struct ViewElisionGate
    {
        GameEngine::Rendering::RecomputeElisionGate Gate;
        bool LogState = false;
        // The input record of each declare. Evaluate copies it and does not take it, so it keeps its storage.
        GameEngine::Rendering::ElisionInputBlob Inputs;
    };
    // Keyed by ViewId. An insert moves the records: a declare holds its record from its one lookup to its Evaluate.
    FastHashMap<uint32_t, ViewElisionGate> m_ElisionGates;

    // Named resource bindings (bindingName -> resourceRef).
    // Bound via shaderdesc metadata (set0) when available.
    FastHashMap<std::string, std::string> m_Inputs;   // textures (bindingName -> textureRef)
    // Inputs whose ref may not resolve this frame: such a binding samples the engine's black texture.
    std::vector<std::string> m_OptionalInputs;
    FastHashMap<std::string, std::string> m_Samplers; // samplers (bindingName -> sampler name/preset)
    FastHashMap<std::string, std::string> m_InputUsageStrings;
    FastHashMap<std::string, std::string> m_BufferBindings;
    FastHashMap<std::string, std::string> m_BufferUsageStrings;
    FastHashMap<std::string, std::array<uint32_t, 4>> m_UniformWritesU32x4;
    std::vector<std::string> m_PostProcessUniformBuffers;

    struct PushConstantEntry
    {
        std::string Name;
        enum class Type : uint8_t { Float, Int } ValueType;
        union { float F; int32_t I; } Value;
    };
    std::vector<PushConstantEntry> m_PushConstantDefaults;
    bool m_PPOverrides = false;

    // Cached GPU resources
    GameEngine::Rendering::IDevice* m_Device = nullptr;
    GameEngine::Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    GameEngine::Rendering::SamplerHandle m_LinearClampSampler{};
    std::unique_ptr<GameEngine::Rendering::ShaderMeta> m_ShaderMeta;
    GameEngine::Rendering::ComputePipelineId m_PipelineId{};
    // The set-0 description of each dispatch. The pipeline build sets its layout; a dispatch uses it without a copy.
    GameEngine::Rendering::DescriptorSetDesc m_Set0Desc{.debugName = "Pipeline.ComputeShader.Set0", .transient = true};
    // The named set-0 bindings of m_ShaderMeta, filled by the pipeline build.
    Detail::Set0Slots m_Set0Slots;
    std::vector<uint8_t> m_CsBytes;
    std::string m_PipelineDebugName;

    bool m_RequiresLights = false;

    std::unordered_map<std::string, double> m_DispatchVars;

    // One-time validation logging to avoid per-frame spam.
    bool m_LoggedShaderPkgIssues = false;
    bool m_LoggedShaderPkgLoadFailure = false;
    bool m_LoggedWorkgroupFallback = false;
    bool m_LoggedDispatchExprFailure = false;
    bool m_LoggedBindingsMissingFromMeta = false;
    bool m_LoggedMissingTextureBindings = false;
    bool m_LoggedMissingSamplerBindings = false;
    bool m_LoggedMultisampledInput = false;
    bool m_LoggedDefaultedBindings = false;
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
