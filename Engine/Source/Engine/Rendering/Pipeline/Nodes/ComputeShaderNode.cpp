#include "Engine/Rendering/Pipeline/Nodes/ComputeShaderNode.h"

#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Pipeline/ExpressionEvaluator.h"
#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Engine/Rendering/Pipeline/PipelineEnumTables.h"
#include "Types/InlineVector.h"
#include "Types/StringUtils.h"

#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Materials/Shader/ShaderMetaValidation.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Core/NamedPushConstantWriter.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <array>
#include <cstring>
#include <span>
#include <string_view>
#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer { using namespace ::GameEngine::Rendering; }

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;
namespace
{
// Writes `value` at `list[count]` and advances `count`. The caller sizes `list` for the most writes of its loop.
template <class T>
void Append(std::span<T> list, size_t& count, const T& value)
{
    assert(count < list.size() && "ComputeShaderNode: a binding list is shorter than the writes of its loop");
    list[count] = value;
    ++count;
}

static std::string_view BindingLeafName(std::string_view ref)
{
    if (ref.empty())
        return {};
    const size_t dot = ref.find_last_of('.');
    if (dot == std::string_view::npos)
        return ref;
    return ref.substr(dot + 1);
}

static bool WritePostProcessUniformMember(
    uint8_t* dst,
    size_t dstSize,
    const GameEngine::Rendering::Member& member,
    float value)
{
    if (!dst || member.Type.Kind != GameEngine::Rendering::TypeKind::Scalar ||
        member.Offset + sizeof(float) > dstSize)
    {
        return false;
    }

    switch (member.Type.Base)
    {
    case GameEngine::Rendering::BaseType::Float:
        std::memcpy(dst + member.Offset, &value, sizeof(value));
        return true;
    case GameEngine::Rendering::BaseType::Int:
    {
        const int32_t v = static_cast<int32_t>(value);
        std::memcpy(dst + member.Offset, &v, sizeof(v));
        return true;
    }
    case GameEngine::Rendering::BaseType::UInt:
    case GameEngine::Rendering::BaseType::Bool:
    {
        const uint32_t v = static_cast<uint32_t>(std::max(value, 0.0f));
        std::memcpy(dst + member.Offset, &v, sizeof(v));
        return true;
    }
    default:
        return false;
    }
}
} // namespace

ComputeShaderNode::~ComputeShaderNode()
{
    if (m_Device && m_LinearClampSampler.IsValid())
    {
        m_Device->DestroySampler(m_LinearClampSampler);
        m_LinearClampSampler = {};
    }
    m_PipelineId = {};
    m_Set0Desc.layout = {};
    m_ShaderMeta.reset();
    m_Set0Slots.Clear();
    m_Device = nullptr;
}

bool ComputeShaderNode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    m_ShaderPkg.clear();
    m_ShaderPkgFallbacks.clear();
    m_ActiveShaderPkg.clear();
    m_TargetTextureRef.clear();
    m_TargetTextureReadWrite = false;
    m_TargetBufferRef.clear();
    m_DispatchX = 1;
    m_DispatchY = 1;
    m_DispatchZ = 1;
    m_DispatchXExpr.clear();
    m_DispatchYExpr.clear();
    m_DispatchZExpr.clear();
    m_AsyncCompute = true;
    m_RunOnce = false;
    m_RunOnceDispatched = false;
    m_RunOnceDeclaredFrame = UINT64_MAX;
    m_IdleElide = false;
    m_ElisionGates.clear();
    m_Inputs.clear();
    m_OptionalInputs.clear();
    m_Samplers.clear();
    m_InputUsageStrings.clear();
    m_BufferBindings.clear();
    m_BufferUsageStrings.clear();
    m_UniformWritesU32x4.clear();
    m_PostProcessUniformBuffers.clear();
    m_PushConstantDefaults.clear();
    m_PPOverrides = false;
    m_RequiresLights = false;
    m_CsBytes.clear();
    m_PipelineId = {};
    m_Set0Desc.layout = {};
    m_ShaderMeta.reset();
    m_Set0Slots.Clear();
    m_PipelineDebugName.clear();
    m_LoggedShaderPkgIssues = false;
    m_LoggedShaderPkgLoadFailure = false;
    m_LoggedWorkgroupFallback = false;
    m_LoggedDispatchExprFailure = false;
    m_LoggedBindingsMissingFromMeta = false;
    m_LoggedMissingTextureBindings = false;
    m_LoggedMissingSamplerBindings = false;
    m_LoggedMultisampledInput = false;
    if (m_Device && m_LinearClampSampler.IsValid())
    {
        m_Device->DestroySampler(m_LinearClampSampler);
        m_LinearClampSampler = {};
    }
    m_Device = nullptr;

    try
    {
        const auto j = nlohmann::json::parse(m_Json);
        if (!j.is_object())
        {
            if (outError)
                *outError = "node JSON is not an object";
            return false;
        }

        if (j.contains("shaderPkg") && j["shaderPkg"].is_string())
            m_ShaderPkg = j["shaderPkg"].get<std::string>();
        if (m_ShaderPkg.empty())
        {
            if (outError)
                *outError = "ComputeShader node requires 'shaderPkg' (.shaderpkg path/name).";
            return false;
        }
        if (j.contains("shaderPkgFallbacks") && j["shaderPkgFallbacks"].is_array())
        {
            for (const auto& fallback : j["shaderPkgFallbacks"])
            {
                if (!fallback.is_string() || fallback.get<std::string>().empty())
                {
                    if (outError)
                        *outError = "ComputeShader node's 'shaderPkgFallbacks' must list .shaderpkg paths.";
                    return false;
                }
                m_ShaderPkgFallbacks.push_back(fallback.get<std::string>());
            }
        }

        if (j.contains("targetTexture") && j["targetTexture"].is_string())
            m_TargetTextureRef = j["targetTexture"].get<std::string>();
        if (j.contains("targetTextureReadWrite") && j["targetTextureReadWrite"].is_boolean())
            m_TargetTextureReadWrite = j["targetTextureReadWrite"].get<bool>();
        if (j.contains("targetBuffer") && j["targetBuffer"].is_string())
            m_TargetBufferRef = j["targetBuffer"].get<std::string>();

        if (j.contains("dispatch") && j["dispatch"].is_object())
        {
            const auto& d = j["dispatch"];
            if (d.contains("x") && d["x"].is_number_integer())
                m_DispatchX = (uint32_t)std::max<int>(1, d["x"].get<int>());
            else if (d.contains("x") && d["x"].is_string())
                m_DispatchXExpr = d["x"].get<std::string>();
            if (d.contains("y") && d["y"].is_number_integer())
                m_DispatchY = (uint32_t)std::max<int>(1, d["y"].get<int>());
            else if (d.contains("y") && d["y"].is_string())
                m_DispatchYExpr = d["y"].get<std::string>();
            if (d.contains("z") && d["z"].is_number_integer())
                m_DispatchZ = (uint32_t)std::max<int>(1, d["z"].get<int>());
            else if (d.contains("z") && d["z"].is_string())
                m_DispatchZExpr = d["z"].get<std::string>();
        }
        if (j.contains("asyncCompute"))
        {
            if (!j["asyncCompute"].is_boolean())
            {
                if (outError)
                    *outError = "ComputeShader node's 'asyncCompute' must be true or false.";
                return false;
            }
            m_AsyncCompute = j["asyncCompute"].get<bool>();
        }

        if (j.contains("buffers") && j["buffers"].is_object())
        {
            for (auto it = j["buffers"].begin(); it != j["buffers"].end(); ++it)
            {
                if (!it.value().is_string())
                    continue;
                m_BufferBindings[it.key()] = it.value().get<std::string>();
            }
        }
        if (j.contains("inputs") && j["inputs"].is_object())
        {
            for (auto it = j["inputs"].begin(); it != j["inputs"].end(); ++it)
            {
                if (!it.value().is_string())
                    continue;
                m_Inputs[it.key()] = it.value().get<std::string>();
            }
        }
        if (j.contains("optionalInputs") && j["optionalInputs"].is_array())
        {
            for (const auto& name : j["optionalInputs"])
            {
                if (name.is_string())
                    m_OptionalInputs.push_back(name.get<std::string>());
            }
        }
        if (j.contains("samplers") && j["samplers"].is_object())
        {
            for (auto it = j["samplers"].begin(); it != j["samplers"].end(); ++it)
            {
                if (!it.value().is_string())
                    continue;
                m_Samplers[it.key()] = it.value().get<std::string>();
            }
        }
        if (j.contains("bufferUsages") && j["bufferUsages"].is_object())
        {
            for (auto it = j["bufferUsages"].begin(); it != j["bufferUsages"].end(); ++it)
            {
                if (!it.value().is_string())
                    continue;
                m_BufferUsageStrings[it.key()] = it.value().get<std::string>();
            }
        }
        if (j.contains("inputUsages") && j["inputUsages"].is_object())
        {
            for (auto it = j["inputUsages"].begin(); it != j["inputUsages"].end(); ++it)
            {
                if (!it.value().is_string())
                    continue;
                m_InputUsageStrings[it.key()] = it.value().get<std::string>();
            }
        }
        else if (j.contains("textureUsages") && j["textureUsages"].is_object())
        {
            // Alias for consistency with other nodes.
            for (auto it = j["textureUsages"].begin(); it != j["textureUsages"].end(); ++it)
            {
                if (!it.value().is_string())
                    continue;
                m_InputUsageStrings[it.key()] = it.value().get<std::string>();
            }
        }

        if (j.contains("requiresLights") && j["requiresLights"].is_boolean())
            m_RequiresLights = j["requiresLights"].get<bool>();
        if (j.contains("skipWhen") && j["skipWhen"].is_object())
        {
            for (auto it = j["skipWhen"].begin(); it != j["skipWhen"].end(); ++it)
            {
                if (!it.value().is_number())
                    continue;
                SkipWhenField entry{};
                entry.Name = it.key();
                entry.Value = it.value().get<float>();
                m_SkipWhenFields.push_back(std::move(entry));
            }
        }

        if (j.contains("runOnce") && j["runOnce"].is_boolean())
            m_RunOnce = j["runOnce"].get<bool>();
        if (j.contains("idleElide") && j["idleElide"].is_boolean())
            m_IdleElide = j["idleElide"].get<bool>();
        if (j.contains("ppOverrides") && j["ppOverrides"].is_boolean())
            m_PPOverrides = j["ppOverrides"].get<bool>();
        if (j.contains("pushConstants") && j["pushConstants"].is_object())
        {
            for (auto it = j["pushConstants"].begin(); it != j["pushConstants"].end(); ++it)
            {
                PushConstantEntry entry{};
                entry.Name = it.key();
                if (it.value().is_number_float())
                {
                    entry.ValueType = PushConstantEntry::Type::Float;
                    entry.Value.F = it.value().get<float>();
                }
                else if (it.value().is_number_integer())
                {
                    entry.ValueType = PushConstantEntry::Type::Int;
                    entry.Value.I = it.value().get<int32_t>();
                }
                else
                {
                    continue;
                }
                m_PushConstantDefaults.push_back(entry);
            }
        }

        if (j.contains("uniformWrites") && j["uniformWrites"].is_object())
        {
            for (auto it = j["uniformWrites"].begin(); it != j["uniformWrites"].end(); ++it)
            {
                if (!it.value().is_object())
                    continue;
                const auto& o = it.value();
                if (o.contains("u32x4") && o["u32x4"].is_array() && o["u32x4"].size() == 4)
                {
                    std::array<uint32_t, 4> v{};
                    bool ok = true;
                    for (size_t i = 0; i < 4; ++i)
                    {
                        if (!o["u32x4"][i].is_number_integer())
                        {
                            ok = false;
                            break;
                        }
                        v[i] = (uint32_t)o["u32x4"][i].get<int64_t>();
                    }
                    if (ok)
                    {
                        m_UniformWritesU32x4[it.key()] = v;
                    }
                }
            }
        }
        if (j.contains("postProcessUniformBuffers"))
        {
            const auto& ppBuffers = j["postProcessUniformBuffers"];
            if (ppBuffers.is_array())
            {
                for (const auto& entry : ppBuffers)
                {
                    if (entry.is_string())
                        m_PostProcessUniformBuffers.push_back(entry.get<std::string>());
                }
            }
            else if (ppBuffers.is_object())
            {
                for (auto it = ppBuffers.begin(); it != ppBuffers.end(); ++it)
                {
                    if (it.value().is_boolean() && !it.value().get<bool>())
                        continue;
                    m_PostProcessUniformBuffers.push_back(it.key());
                }
            }
        }
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("JSON parse failed: ") + e.what();
        return false;
    }

    return true;
}

// True when the device can run the compute workgroup `meta` declares: a package without a
// declared size, or a device that reports no limit, counts as fitting.
static bool WorkgroupFitsDevice(const GameEngine::Rendering::ShaderMeta& meta,
                                const GameEngine::Rendering::RenderingDeviceCapabilities& caps)
{
    const auto stage = meta.Stages.find("cs");
    if (stage == meta.Stages.end() || !stage->second.ComputeLocalSize || caps.maxComputeWorkGroupSize == 0)
        return true;
    const auto& size = *stage->second.ComputeLocalSize;
    return uint64_t{size.X} * size.Y * size.Z <= caps.maxComputeWorkGroupSize;
}

void ComputeShaderNode::EnsureCachedPipeline(GameEngine::Rendering::IDevice* device)
{
    if (!device)
        return;

    if (m_Device && m_Device != device)
    {
        if (m_LinearClampSampler.IsValid())
        {
            m_Device->DestroySampler(m_LinearClampSampler);
            m_LinearClampSampler = {};
        }
        m_CsBytes.clear();
        m_PipelineId = {};
        m_Set0Desc.layout = {};
        m_ShaderMeta.reset();
        m_Set0Slots.Clear();
        m_RunOnceDispatched = false;
        m_RunOnceDeclaredFrame = UINT64_MAX;
        m_LoggedWorkgroupFallback = false;
    }
    m_Device = device;

    if (!m_LinearClampSampler.IsValid())
    {
        auto sd = GameEngine::Rendering::SamplerDesc::MaterialLinearClamp("Pipeline.Compute.LinearClamp");
        m_LinearClampSampler = m_Device->CreateSampler(sd);
    }

    // The node's package, or the first of its fallbacks whose workgroup the device can run.
    const bool selecting = m_CsBytes.empty() || !m_ShaderMeta;
    for (size_t candidate = 0; (m_CsBytes.empty() || !m_ShaderMeta) && candidate <= m_ShaderPkgFallbacks.size();
         ++candidate)
    {
        const std::string& candidatePkg = candidate == 0 ? m_ShaderPkg : m_ShaderPkgFallbacks[candidate - 1];
        const bool lastCandidate = candidate == m_ShaderPkgFallbacks.size();
        GameEngine::Rendering::ShaderPackage pkg{};
        std::string loadErr;
        bool loaded = candidate == 0 && m_RenderServices
            ? m_RenderServices->Spine().TryConsumePreLoadedShaderPackage(m_ShaderPkg, pkg)
            : false;
        // Any failure to produce the package — no resolver installed yet, the resolver
        // finding nothing, or a bad file — is treated as load-failed: the node declares
        // nothing until a retry succeeds (the same contract GPUDrawStreamBuilder's loader
        // uses). The catch is a belt for an allocation failure inside the load, not for
        // resolution, which reports a miss by returning empty.
        bool loadCallFailed = false;
        if (!loaded)
        {
            try
            {
                loadCallFailed = !GameEngine::Rendering::LoadShaderPkg(
                    candidatePkg, device->PreferredShaderSource(), pkg, &loadErr);
            }
            catch (const std::exception& e)
            {
                loadCallFailed = true;
                loadErr = e.what();
            }
        }
        if (!loaded && loadCallFailed)
        {
            if (!m_LoggedShaderPkgLoadFailure)
            {
                m_LoggedShaderPkgLoadFailure = true;
                Logger::Log::Warning("RenderPipeline ComputeShader '{}': failed to load shaderpkg '{}': {}", m_Id, candidatePkg, loadErr);
            }
            m_CsBytes.clear();
            m_ShaderMeta.reset();
            m_Set0Slots.Clear();
            break;
        }
        else
        {
            auto it = pkg.stageBytes.find("cs");
            if (it == pkg.stageBytes.end() || it->second.empty())
            {
                if (!m_LoggedShaderPkgLoadFailure)
                {
                    m_LoggedShaderPkgLoadFailure = true;
                    Logger::Log::Warning("RenderPipeline ComputeShader '{}': shaderpkg '{}' missing 'cs' stage bytes", m_Id, candidatePkg);
                }
                m_CsBytes.clear();
                m_ShaderMeta.reset();
                m_Set0Slots.Clear();
                break;
            }
            if (!lastCandidate && !WorkgroupFitsDevice(pkg.meta, device->GetCapabilities()))
            {
                // Reported on the node's first selection only: a package that fails to load
                // makes the selection run again every frame.
                if (!m_LoggedWorkgroupFallback)
                {
                    Logger::Log::Info("RenderPipeline ComputeShader '{}': '{}' needs more invocations per "
                                      "workgroup than this device's {}; trying '{}'",
                                      m_Id, candidatePkg, device->GetCapabilities().maxComputeWorkGroupSize,
                                      m_ShaderPkgFallbacks[candidate]);
                }
                continue;
            }
            m_CsBytes = std::move(it->second);
            m_ShaderMeta = std::make_unique<GameEngine::Rendering::ShaderMeta>(std::move(pkg.meta));
            m_ActiveShaderPkg = candidatePkg;
        }
    }
    if (selecting)
        m_LoggedWorkgroupFallback = true;

    if (!m_PipelineId.IsValid() && !m_CsBytes.empty())
    {
        m_PipelineDebugName = std::string("Pipeline.ComputeShader.") + m_Id;

        GameEngine::Rendering::ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(m_CsBytes);
        cd.DebugName = m_PipelineDebugName;

        if (m_ShaderMeta)
        {
            const auto report = GameEngine::Rendering::ValidateShaderMeta(*m_ShaderMeta, 64);
            if (!report.Issues.empty() && !m_LoggedShaderPkgIssues)
            {
                m_LoggedShaderPkgIssues = true;
                for (const auto& iss : report.Issues)
                {
                    const auto sev = static_cast<uint32_t>(iss.Severity);
                    if (iss.Severity == GameEngine::Rendering::IssueSeverity::Error)
                        Logger::Log::Error("RenderPipeline ComputeShader '{}' meta [{}:{}]: {}", m_Id, sev, iss.Code, iss.Message);
                    else if (iss.Severity == GameEngine::Rendering::IssueSeverity::Warning)
                        Logger::Log::Warning("RenderPipeline ComputeShader '{}' meta [{}:{}]: {}", m_Id, sev, iss.Code, iss.Message);
                    else
                        Logger::Log::Info("RenderPipeline ComputeShader '{}' meta [{}:{}]: {}", m_Id, sev, iss.Code, iss.Message);
                }
            }

            // The patch callback keeps the set-0 layout for each dispatch. The Vulkan backend decides
            // descriptor-buffer use when it creates a layout, so this node sets no flag.
            m_Set0Desc.layout = {};
            auto patchLayout = [this](uint32_t setIndex, GameEngine::Rendering::DescriptorSetLayoutDesc& dsl) {
                if (setIndex == 0)
                    m_Set0Desc.layout = dsl;
            };

            std::string err;
            if (!GameEngine::Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
                    *device, *m_ShaderMeta, cd,
                    GameEngine::Rendering::MaterialBuilder::MergeMode::Auto,
                    {true, 128}, patchLayout, &err))
            {
                Logger::Log::Warning("RenderPipeline ComputeShader '{}': failed to apply shader meta from shaderpkg '{}': {}", m_Id, m_ActiveShaderPkg, err);
            }
            Detail::ResolveSet0Slots(*m_ShaderMeta, m_Set0Desc.layout, m_Set0Slots);
        }

        m_PipelineId = device->InternComputePipeline(std::move(cd));
    }
}

void ComputeShaderNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gates of DeclareForView that read no frame resource. A runOnce node that dispatched bound
    // its pipeline, so the pipeline is built.
    GameEngine::Rendering::IDevice* device = ahead.Services.GetDevice();
    EnsureCachedPipeline(device);
    if (!device || !m_PipelineId.IsValid() || (m_RunOnce && m_RunOnceDispatched))
        return;
    if (LacksRequiredLights(ahead.Services, ahead.View.id) ||
        IsSkippedBy(ahead.Services.GetEffectivePostProcessSettings(ahead.View.id, ahead.View.worldId),
                    ahead.RenderHeight))
        return;
    device->RequestComputePipeline(m_PipelineId);
}

bool ComputeShaderNode::LacksRequiredLights(const RenderServices& services, GameEngine::Rendering::ViewId viewId) const
{
    if (!m_RequiresLights)
        return false;
    const auto* vd = services.Views().FindViewDesc(viewId);
    return services.GetWorldLights(vd ? vd->worldId : 0u).empty();
}

bool ComputeShaderNode::IsSkippedBy(const PostProcessSettings& settings, uint32_t renderHeight) const
{
    if (m_SkipWhenFields.empty())
        return false;
    // A copy, so the settings that ppOverrides push stay as they are for every node.
    PostProcessSettings gateSettings = settings;
    gateSettings.ResolveDerivedForRenderHeight(renderHeight);
    // Tolerance mirrors FullscreenShaderNode: below any user-visible slider step, above
    // PostProcessVolume float-blend noise.
    constexpr float kSkipEpsilon = 1.0f / 1024.0f;
    for (const auto& f : m_SkipWhenFields)
    {
        float v = 0.0f;
        if (!gateSettings.TryReadField(f.Name, v) || std::abs(v - f.Value) > kSkipEpsilon)
            return false;
    }
    return true;
}

void ComputeShaderNode::DeclareForView(ViewDeclare& d)
{
    EnsureCachedPipeline(d.Services.GetDevice());
    if (!m_PipelineId.IsValid())
        return;
    if (m_RunOnce && m_RunOnceDispatched)
    {
        // Trust the done flag only while the baked artifact is still alive:
        // if the pool recreated the persistent target since the dispatch, the
        // content is gone and the bake must run again.
        bool targetAlive = true;
        if (!m_TargetTextureRef.empty())
        {
            const RenderGraph::RGTexture t = d.ResolveTexture(m_TargetTextureRef);
            targetAlive = t.IsValid() && d.Frame.PhysicalTexture(t) == m_RunOnceTargetTex;
        }
        if (targetAlive)
            return;
        m_RunOnceDispatched = false;
        m_RunOnceDeclaredFrame = UINT64_MAX;
    }

    // The activation predicate is evaluated at declaration; the spine's node loop already mask-gates the view.
    if (LacksRequiredLights(d.Services, d.View.id))
        return;
    const PostProcessSettings settings =
        d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);

    // Effect gate (blueprint skipWhen): a disabled effect declares no dispatch
    // — and, because target resources materialize on first resolve, allocates
    // none of this node's outputs either.
    if (IsSkippedBy(settings, d.RenderHeight))
        return;

    // Idle recompute elision (blueprint idleElide): the view's gate record collects the dispatch's
    // content inputs as they are resolved below; the gate decides just before the pass would be
    // declared. A node without idle elision takes no record.
    ViewElisionGate* elisionGate = m_IdleElide ? &m_ElisionGates[static_cast<uint32_t>(d.View.id)] : nullptr;
    if (elisionGate)
        elisionGate->Inputs.Clear();

    // Resolve every binding at declaration. A missing required ref means the
    // producer didn't declare this frame: skip the whole dispatch.
    struct TexBind
    {
        std::string_view Name;
        Rendering::TextureHandle Tex;
    };
    struct BufBind
    {
        std::string_view Name;
        Rendering::BufferHandle Buf;
        uint64_t Offset = 0;
        uint64_t Size = 0;
        // A range of the frame's upload ring: it moves every frame, so a set that binds it is made for one frame.
        bool PerFrame = false;
    };
    struct TextureEdge
    {
        RenderGraph::RGTexture Texture{};
        bool IsWrite = false;
    };
    struct BufferEdge
    {
        RenderGraph::RGBuffer Buffer{};
        PipelineBindingAccess Access = PipelineBindingAccess::Read;
    };
    // The lists live in the frame's arena, as long as the execute closure that reads them: a warm declare asks the
    // heap for nothing. A name views a key of the node: only Initialize writes the keys, on a node the factory has
    // just made, so a key lives as long as the node that the closure reads.
    std::span<TexBind> texBinds = d.Frame.AllocateArrayForOverwrite<TexBind>(m_Inputs.size());
    std::span<TextureEdge> texEdges = d.Frame.AllocateArrayForOverwrite<TextureEdge>(m_Inputs.size());
    size_t texCount = 0;
    size_t texEdgeCount = 0;
    for (const auto& kv : m_Inputs)
    {
        const RenderGraph::RGTexture t = d.ResolveTexture(kv.second);
        if (!t.IsValid() &&
            std::find(m_OptionalInputs.begin(), m_OptionalInputs.end(), kv.first) != m_OptionalInputs.end())
        {
            Append(texBinds, texCount, {kv.first, d.Services.Textures().GetDefaultBlackTexture()});
            continue;
        }
        if (!t.IsValid())
        {
            if (!m_LoggedMissingTextureBindings)
            {
                m_LoggedMissingTextureBindings = true;
                Logger::Log::Warning(
                    "RenderPipeline ComputeShader '{}': input '{}' ref '{}' did not resolve — "
                    "dispatch skipped this frame",
                    m_Id, kv.first, kv.second);
            }
            return;
        }
        // A StorageReadWrite image is declared as a sampled read.
        bool isWrite = false;
        if (auto itU = m_InputUsageStrings.find(kv.first); itU != m_InputUsageStrings.end())
            isWrite = ParsePipelineBindingAccess(itU->second) == PipelineBindingAccess::Write;
        // A declined dispatch writes no target and publishes no uniformWrites buffer this frame.
        if (Detail::DeclinesSampledInputOfOtherSampleClass(
                d.Frame.Graph().ResourceDesc(t.Id).SampleCount, Detail::IsMultisampledBinding(m_ShaderMeta.get(), kv.first),
                isWrite, m_LoggedMultisampledInput, "ComputeShader", m_Id, kv.first, "the dispatch is skipped"))
            return;
        Append(texEdges, texEdgeCount, {t, isWrite});
        Append(texBinds, texCount, {kv.first, d.Frame.PhysicalTexture(t)});
    }
    texEdges = texEdges.first(texEdgeCount);
    texBinds = texBinds.first(texCount);

    std::span<BufBind> bufBinds =
        d.Frame.AllocateArrayForOverwrite<BufBind>(m_BufferBindings.size() + m_PostProcessUniformBuffers.size());
    size_t bufCount = 0;
    // A ReadWrite buffer is a read-modify-write: the pass declares the read too, so the previous
    // writer's contents are visible to it, not only ordered before it.
    std::span<BufferEdge> bufEdges = d.Frame.AllocateArrayForOverwrite<BufferEdge>(m_BufferBindings.size());
    size_t edgeCount = 0;
    for (const auto& bindingName : m_PostProcessUniformBuffers)
    {
        const auto* bindingMeta = m_ShaderMeta ? Detail::FindSet0Binding(*m_ShaderMeta, bindingName) : nullptr;
        if (!bindingMeta || bindingMeta->Type != GameEngine::Rendering::ShaderMetaBindingType::kUniformBuffer ||
            !bindingMeta->Block.has_value())
        {
            if (!m_LoggedBindingsMissingFromMeta)
            {
                m_LoggedBindingsMissingFromMeta = true;
                Logger::Log::Warning(
                    "RenderPipeline ComputeShader '{}': post-process uniform buffer '{}' was not found as a set-0 UBO in shader meta — dispatch skipped this frame",
                    m_Id, bindingName);
            }
            return;
        }

        const uint64_t bytes = std::max<uint32_t>(bindingMeta->Block->Size, 1u);
        auto alloc = d.Frame.AllocUpload(bytes, 256);
        if (!alloc.Ptr)
            return;
        std::memset(alloc.Ptr, 0, static_cast<size_t>(bytes));
        for (const auto& member : bindingMeta->Block->Members)
        {
            float value = 0.0f;
            if (settings.TryReadField(member.Name, value))
            {
                (void)WritePostProcessUniformMember(
                    static_cast<uint8_t*>(alloc.Ptr),
                    static_cast<size_t>(bytes),
                    member,
                    value);
            }
        }
        // Ring alloc: the OFFSET is fresh every frame (excluded), the CONTENT
        // is the input — append the just-written bytes.
        if (elisionGate)
            elisionGate->Inputs.AppendBytes(alloc.Ptr, static_cast<size_t>(bytes));

        Append(bufBinds, bufCount, {bindingName, alloc.Buffer, alloc.Offset, bytes, true});
    }
    for (const auto& kv : m_BufferBindings)
    {
        // A uniformWrites target (ClusterParams) gets its own ring allocation, written here.
        if (auto itW = m_UniformWritesU32x4.find(kv.first); itW != m_UniformWritesU32x4.end())
        {
            auto alloc = d.Frame.AllocUpload(sizeof(uint32_t) * 4, 256);
            if (!alloc.Ptr)
                return;
            std::memcpy(alloc.Ptr, itW->second.data(), sizeof(uint32_t) * 4);
            if (elisionGate)
                elisionGate->Inputs.AppendBytes(itW->second.data(), sizeof(uint32_t) * 4);
            const PipelineBufferBindingRG binding{alloc.Buffer, alloc.Offset,
                                                  sizeof(uint32_t) * 4, {}};
            d.PublishBuffer(kv.second, binding);
            Append(bufBinds, bufCount, {kv.first, binding.Buffer, binding.Offset, binding.Size, true});
            continue;
        }

        const PipelineBufferBindingRG b = d.ResolveBuffer(kv.second);
        if (!b.IsValid())
        {
            if (!m_LoggedBindingsMissingFromMeta)
            {
                m_LoggedBindingsMissingFromMeta = true;
                Logger::Log::Warning(
                    "RenderPipeline ComputeShader '{}': buffer '{}' ref '{}' did not resolve — "
                    "dispatch skipped this frame",
                    m_Id, kv.first, kv.second);
            }
            return;
        }
        if (b.Graph.IsValid())
        {
            PipelineBindingAccess access = PipelineBindingAccess::Read;
            if (auto itU = m_BufferUsageStrings.find(kv.first); itU != m_BufferUsageStrings.end())
                access = ParsePipelineBindingAccess(itU->second);
            Append(bufEdges, edgeCount, {b.Graph, access});
        }
        Append(bufBinds, bufCount, {kv.first, b.Buffer, b.Offset, b.Size, !b.Graph.IsValid()});
    }
    bufBinds = bufBinds.first(bufCount);
    bufEdges = bufEdges.first(edgeCount);

    // Compute-target refs: resolve through the blackboard; bound by leaf
    // name / "TargetBuffer"/"TargetTexture" convention at exec.
    Rendering::TextureHandle targetTex{};
    RenderGraph::RGTexture targetTexRG{};
    if (!m_TargetTextureRef.empty())
    {
        targetTexRG = d.ResolveTexture(m_TargetTextureRef);
        if (targetTexRG.IsValid())
            targetTex = d.Frame.PhysicalTexture(targetTexRG);
    }
    Rendering::BufferHandle targetBuf{};
    RenderGraph::RGBuffer targetBufRG{};
    if (!m_TargetBufferRef.empty())
    {
        const PipelineBufferBindingRG b = d.ResolveBuffer(m_TargetBufferRef);
        if (b.IsValid())
        {
            targetBuf = b.Buffer;
            targetBufRG = b.Graph;
        }
    }

    if (m_RunOnce)
    {
        const uint64_t frameIndex = d.Frame.FrameIndex();
        if (m_RunOnceDeclaredFrame == frameIndex)
            return;
        m_RunOnceDeclaredFrame = frameIndex;
    }

    // Dispatch counts at DECLARATION against the view extent — the same
    // numbers the buffer-size expressions used (cluster-grid agreement).
    uint32_t dx = m_DispatchX;
    uint32_t dy = m_DispatchY;
    uint32_t dz = m_DispatchZ;
    if (!m_DispatchXExpr.empty() || !m_DispatchYExpr.empty() || !m_DispatchZExpr.empty())
    {
        m_DispatchVars["renderWidth"] = (double)std::max(d.RenderWidth, 1u);
        m_DispatchVars["renderHeight"] = (double)std::max(d.RenderHeight, 1u);
        // targetWidth and targetHeight: the extent of the target texture. When the target does not resolve for
        // this view, neither name is set, so an expression that reads one fails.
        const bool targetResolved = targetTexRG.IsValid();
        if (targetResolved)
        {
            const RenderGraph::RGResourceDesc& targetDesc = d.Frame.Graph().ResourceDesc(targetTexRG.Id);
            m_DispatchVars["targetWidth"] = (double)std::max(targetDesc.Width, 1u);
            m_DispatchVars["targetHeight"] = (double)std::max(targetDesc.Height, 1u);
        }
        else
        {
            m_DispatchVars.erase("targetWidth");
            m_DispatchVars.erase("targetHeight");
        }
        auto evalU32 = [this, targetResolved](const std::string& e, uint32_t fallback) -> uint32_t
        {
            if (e.empty())
                return fallback;
            double v = 0.0;
            std::string err;
            if (!Pipeline::Expr::EvalExpression(e, m_DispatchVars, v, &err))
            {
                if (!m_LoggedDispatchExprFailure)
                {
                    m_LoggedDispatchExprFailure = true;
                    Logger::Log::Warning(
                        "RenderPipeline ComputeShader '{}': dispatch expression failed: '{}': {}{}", m_Id, e, err,
                        targetResolved ? "" : " (targetWidth and targetHeight need a resolved targetTexture)");
                }
                return fallback;
            }
            const double c = std::ceil(v);
            if (!(c > 0.0))
                return 1;
            const uint64_t u = (uint64_t)c;
            return u > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)u;
        };
        dx = evalU32(m_DispatchXExpr, dx);
        dy = evalU32(m_DispatchYExpr, dy);
        dz = evalU32(m_DispatchZExpr, dz);
    }

    // Safe placeholders for any reflected set0 binding the rendergraph leaves
    // unwired (captured at declaration; handles are cheap PODs).
    const Rendering::BufferHandle defaultBuffer = d.Services.GetDefaultPlaceholderBuffer();
    const TextureService& textures = d.Services.Textures();
    const Detail::Set0BlackImages blackImages{textures.GetDefaultBlackTexture(), textures.GetDefaultBlackArrayTexture(),
                                              textures.GetDefaultBlackCubeTexture(),
                                              textures.GetDefaultBlackVolumeTexture()};

    // ── Idle recompute elision (lever #2, blueprint idleElide — DepthMinMax /
    // ClusteredLightCull). The dispatch's output lives in persistent per-view
    // pool buffers; when its complete input set is byte-identical for
    // settleFrames consecutive frames, skipping reproduces it exactly.
    // Camera bytes are the UNJITTERED logic-domain CameraData (ViewRegistry
    // two-domain rule): under TAA the raster-domain depth wobbles sub-pixel
    // per jitter phase, and the always-on pipeline re-derives tile depth
    // bounds from it every frame — the elided path freezes one phase of that
    // sub-pixel wobble instead (same class of approximation, fail-soft in
    // shading only; geometry/draws are untouched by these passes).
    if (elisionGate)
    {
        ElisionInputBlob& elisionBlob = elisionGate->Inputs;
        const auto& idle = d.Services.GetIdleElisionFrameState();
        const Rendering::CameraData cam = d.Services.Views().ResolveCameraData(d.View.id);
        static_assert(sizeof(Rendering::CameraData) == offsetof(Rendering::CameraData, Eye) + sizeof(Mathematics::WorldPosition),
                      "CameraData layout changed — padding-free memcmp assumption needs re-verify");
        elisionBlob.AppendBytes(&cam, sizeof(cam));
        elisionBlob.Append(d.RenderWidth);
        elisionBlob.Append(d.RenderHeight);
        elisionBlob.Append(idle.ContentEpoch);
        elisionBlob.Append(idle.LightEpoch);
        elisionBlob.Append(idle.DepthDynamicEpoch);
        elisionBlob.Append(dx);
        elisionBlob.Append(dy);
        elisionBlob.Append(dz);
        elisionBlob.Append(defaultBuffer.id);
        elisionBlob.Append(blackImages.View2D.id);
        elisionBlob.Append(blackImages.View2DArray.id);
        elisionBlob.Append(blackImages.Cube.id);
        elisionBlob.Append(blackImages.View3D.id);
        elisionBlob.Append(targetTex.id);
        elisionBlob.Append(targetBuf.id);
        for (const TexBind& t : texBinds)
            elisionBlob.Append(t.Tex.id);
        for (const BufBind& bb : bufBinds)
        {
            // Persistent pool bindings carry identity (a pool recreate means
            // the retained output is gone); ring allocs already appended
            // their CONTENT above and their offsets are excluded by design.
            elisionBlob.Append(static_cast<uint64_t>(bb.Size));
        }
        for (const auto& [g, access] : bufEdges)
        {
            (void)g;
            elisionBlob.Append(static_cast<uint8_t>(access));
        }
        // Persistent (graph-tracked) buffer identities: Graph-valid bindings
        // resolve to pool physicals whose handle bits must break equality on
        // recreate. (Ring allocs publish with an invalid Graph id.)
        for (const auto& kv : m_BufferBindings)
        {
            const PipelineBufferBindingRG b = d.ResolveBuffer(kv.second);
            if (b.Graph.IsValid())
            {
                elisionBlob.Append(b.Buffer.id);
                elisionBlob.Append(b.Offset);
                elisionBlob.Append(b.Size);
            }
        }

        constexpr uint32_t kSettleFrames = 3;
        ViewElisionGate& gate = *elisionGate;
        const Rendering::RecomputeElisionGate::Decision decision = gate.Gate.Evaluate(
            d.Frame.FrameIndex(), elisionBlob,
            idle.AllowCluster, kSettleFrames);
        // Settle/unsettle edges are the same opt-in instrument as the window below.
        if (Rendering::IdleElisionLoggingEnabled() && decision.Skip != gate.LogState)
        {
            if (decision.Skip)
                Logger::Log::Info("[IdleElision] Compute '{}' view {} engaged", m_Id,
                                  static_cast<uint32_t>(d.View.id));
            else
                Logger::Log::Info("[IdleElision] Compute '{}' view {} disengaged: {}", m_Id,
                                  static_cast<uint32_t>(d.View.id),
                                  Rendering::ElisionDisengageReason(decision.Cause,
                                                                    decision.Skip));
            gate.LogState = decision.Skip;
        }
        if (gate.Gate.ShouldReportWindow(600) && Rendering::IdleElisionLoggingEnabled())
        {
            using Rendering::ElisionCause;
            const auto& st = gate.Gate.GetStats();
            Logger::Log::Info(
                "[IdleElision] Compute '{}' view {} window: eval {} skip {} | first {} forced {} "
                "gap {} changed {} unsettled {}",
                m_Id, static_cast<uint32_t>(d.View.id), st.Evaluated, st.Skipped,
                st.CauseCounts[static_cast<size_t>(ElisionCause::FirstEvaluate)],
                st.CauseCounts[static_cast<size_t>(ElisionCause::Forced)],
                st.CauseCounts[static_cast<size_t>(ElisionCause::EvaluationGap)],
                st.CauseCounts[static_cast<size_t>(ElisionCause::InputsChanged)],
                st.CauseCounts[static_cast<size_t>(ElisionCause::NotSettled)]);
        }
        if (decision.Skip)
            return; // retained pool outputs are exact for these inputs
    }

    d.Frame.AddComputePass(
        d.PassName().c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            for (const auto& [t, isWrite] : texEdges)
            {
                if (isWrite)
                    p.Write(t, RenderGraph::RGTextureWrite::Storage);
                else
                    p.Read(t, RenderGraph::RGTextureRead::Sampled);
            }
            for (const auto& [b, access] : bufEdges)
            {
                if (access != PipelineBindingAccess::Write)
                    p.Read(b, RenderGraph::RGBufferRead::Storage);
                if (access != PipelineBindingAccess::Read)
                    p.Write(b, RenderGraph::RGBufferWrite::Storage);
            }
            if (targetTexRG.IsValid())
            {
                // Read-modify-write targets (imageLoad + imageStore) also
                // declare a storage read so the previous writer's texels are
                // made visible, not merely ordered (write->write alone carries
                // no read visibility).
                if (m_TargetTextureReadWrite)
                    p.Read(targetTexRG, RenderGraph::RGTextureRead::Storage);
                p.Write(targetTexRG, RenderGraph::RGTextureWrite::Storage);
            }
            if (targetBufRG.IsValid())
                p.Write(targetBufRG, RenderGraph::RGBufferWrite::Storage);
            // A dispatch of one workgroup is too small to gain from a queue split.
            if (m_AsyncCompute && dx * dy * dz > 1)
                p.RequestAsyncCompute();
        },
        [this, texBinds, bufBinds, targetTex,
         targetBuf, dx, dy, dz, settings, defaultBuffer, blackImages](RenderGraph::RGContext& ctx)
        {
            auto* cl = ctx.Cmd;
            auto* device = ctx.GetDevice();
            if (!cl || !device || !m_PipelineId.IsValid())
                return;
            const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_PipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetPipeline(pipe);

            // The block is pushed whenever the shader declares one: a member that gets no value is zero.
            if (m_ShaderMeta && !m_ShaderMeta->PushConstants.empty())
            {
                Rendering::NamedPushConstantWriter pcw(*m_ShaderMeta,
                                                       m_ShaderMeta->PushConstants[0].Name);
                if (pcw.IsValid())
                {
                    for (const auto& entry : m_PushConstantDefaults)
                    {
                        switch (entry.ValueType)
                        {
                        case PushConstantEntry::Type::Float:
                            pcw.Add(entry.Name, entry.Value.F);
                            break;
                        case PushConstantEntry::Type::Int:
                            pcw.Add(entry.Name, entry.Value.I);
                            break;
                        }
                    }

                    if (m_PPOverrides)
                    {
                        const auto& range = m_ShaderMeta->PushConstants[0];
                        for (const auto& member : range.Block.Members)
                            (void)settings.TryWriteField(member.Name, pcw);
                    }

                    pcw.Flush(cl);
                }
            }

            if (m_ShaderMeta && !m_Set0Desc.layout.bindings.empty())
            {
                // Up to kSet0InlineBindings writes stay on the stack. The device keeps the set while they stay the
                // same, so a steady dispatch makes and writes no set.
                Detail::Set0Writes writes;
                bool perFrame = false;

                for (const auto& bb : bufBinds)
                {
                    const Detail::Set0Slot* slot = bb.Buf.IsValid() ? m_Set0Slots.Find(bb.Name) : nullptr;
                    if (!slot || (slot->Type != Rendering::DescriptorType::StorageBuffer &&
                                  slot->Type != Rendering::DescriptorType::UniformBuffer))
                        continue;
                    // Ring-backed bindings live at a nonzero offset
                    // inside the shared upload buffer.
                    writes.PushBack({.Binding = slot->Binding,
                                     .Type = slot->Type,
                                     .Buffer = bb.Buf,
                                     .Offset = bb.Offset,
                                     .Range = bb.Size});
                    perFrame = perFrame || bb.PerFrame;
                }
                for (const auto& tb : texBinds)
                {
                    const Detail::Set0Slot* slot = tb.Tex.IsValid() ? m_Set0Slots.Find(tb.Name) : nullptr;
                    if (!slot)
                        continue;
                    Rendering::DescriptorWrite write{.Binding = slot->Binding, .Type = slot->Type, .Texture = tb.Tex};
                    if (slot->Type == Rendering::DescriptorType::CombinedImageSampler && m_LinearClampSampler.IsValid())
                        write.Sampler = m_LinearClampSampler;
                    writes.PushBack(write);
                }
                for (const auto& kv : m_Samplers)
                {
                    const Detail::Set0Slot* slot = m_Set0Slots.Find(kv.first);
                    if (slot && slot->Type == Rendering::DescriptorType::Sampler && m_LinearClampSampler.IsValid())
                    {
                        writes.PushBack({.Binding = slot->Binding,
                                         .Type = Rendering::DescriptorType::Sampler,
                                         .Sampler = m_LinearClampSampler});
                    }
                }
                if (targetBuf.IsValid())
                {
                    const Detail::Set0Slot* slot = m_Set0Slots.Find(BindingLeafName(m_TargetBufferRef));
                    if (!slot)
                        slot = m_Set0Slots.Find("TargetBuffer");
                    if (slot && slot->Type == Rendering::DescriptorType::StorageBuffer)
                    {
                        writes.PushBack({.Binding = slot->Binding,
                                         .Type = Rendering::DescriptorType::StorageBuffer,
                                         .Buffer = targetBuf});
                    }
                }
                if (targetTex.IsValid())
                {
                    const Detail::Set0Slot* slot = m_Set0Slots.Find(BindingLeafName(m_TargetTextureRef));
                    if (!slot)
                        slot = m_Set0Slots.Find("TargetTexture");
                    if (slot && slot->Type == Rendering::DescriptorType::StorageImage)
                    {
                        writes.PushBack({.Binding = slot->Binding,
                                         .Type = Rendering::DescriptorType::StorageImage,
                                         .Texture = targetTex});
                    }
                }

                // Any reflected set0 binding the rendergraph didn't wire is left
                // unbound by the writes above — on a device without
                // nullDescriptor that is a VUID + undefined read. Default-fill
                // the remainder with safe placeholders (real binds above win).
                Detail::CompleteSet0Writes(m_Set0Desc.layout, *m_ShaderMeta, writes, defaultBuffer, blackImages,
                                           m_LinearClampSampler, m_Id, m_LoggedDefaultedBindings);

                cl->BindDescriptorSet(0, Detail::Set0ForPass(*device, m_Set0Desc, writes, perFrame), pipe);
            }

            cl->Dispatch(dx, dy, dz);
            if (m_RunOnce)
            {
                m_RunOnceDispatched = true;
                m_RunOnceTargetTex = targetTex;
            }
        });
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
