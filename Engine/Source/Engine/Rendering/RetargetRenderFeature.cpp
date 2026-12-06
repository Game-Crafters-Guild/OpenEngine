#include "Engine/Rendering/RetargetRenderFeature.h"

#include "Core/ApplicationPaths.h"
#include "Engine/Rendering/RetargetFullPass.h"
#include "Engine/Rendering/RetargetSubmission.h"
#include "Logger/Logger.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"

#include <filesystem>
#include <memory>

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{
// The build stages retarget kernels to <install assets root>/Shaders for the Editor, the
// Player and RetargetGPUParityTests alike, so that is the only correct candidate. Relative
// spellings would resolve against the process working directory, which the engine pins to
// the open project root — never a directory containing engine shaders.
std::vector<uint8_t> LoadRetargetSpv(const char* name)
{
    const std::filesystem::path installRoot = ApplicationPaths::GetInstallAssetsRoot();
    if (installRoot.empty())
        return {};

    return ::GameEngine::Rendering::Utils::ReadFile((installRoot / "Shaders" / name).string());
}

} // namespace

RetargetRenderFeature::~RetargetRenderFeature()
{
    if (m_Initialized)
        m_DataStore.Shutdown();
    // m_Pass dtor runs here. RG holds raw lambda captures of m_Pass.get();
    // any pass that fires after this destructor would UAF. Acceptable because
    // feature destruction happens at engine teardown, after the RG is torn
    // down too.
}

bool RetargetRenderFeature::Initialize(::GameEngine::Rendering::IDevice* device)
{
    if (m_Initialized)
        return true;
    if (!device)
        return false;
    if (m_InitializeAttempted.exchange(true))
        return false;

    m_Device = device;

    if (!m_DataStore.Initialize(device))
    {
        Logger::Log::Warning("[RetargetRenderFeature] RetargetGPUDataStore::Initialize failed; GPU path unavailable.");
        return false;
    }

    // Load the fused retarget compute SPIR-V. Loaded once at engine init.
    m_FullSpv = LoadRetargetSpv("retarget_full.comp.spv");
    if (m_FullSpv.empty())
    {
        Logger::Log::Warning("[RetargetRenderFeature] retarget_full.comp.spv not found; GPU path disabled.");
        m_DataStore.Shutdown();
        return false;
    }

    // Persistent pass instance. RG's CreatePass version-token short-circuit
    // keeps the existing lambda capture across frames; the pointer must stay
    // stable for the lifetime of the feature or executes will UAF.
    m_Pass = std::make_unique<RetargetFullPass>();
    m_Pass->SetComputeShader(m_FullSpv);
    m_Pass->SetDataStore(&m_DataStore);

    m_Initialized = true;
    // The same cached flag that HumanoidRetargetSystem reads, so the two cannot disagree.
    m_GpuEnabled  = !IsRetargetCPUOnly();
    Logger::Log::Info("[RetargetRenderFeature] Initialized. GPU dispatch={} "
                      "(set GE_RETARGET_CPU=1 to force the legacy CPU path).",
                      m_GpuEnabled ? "ENABLED (default)" : "disabled (CPU forced)");
    return true;
}

void RetargetRenderFeature::BeginFrame(uint32_t frameIndex)
{
    if (!m_Initialized) return;
    m_FrameIndex = frameIndex;
    m_DataStore.BeginFrame(frameIndex);
}

void RetargetRenderFeature::EndFrame()
{
    // Reserved.
}

void RetargetRenderFeature::BuildPasses(::GameEngine::Rendering::RenderGraph::RGFrame& frame,
                                        ::GameEngine::Rendering::RenderGraph::RGBuffer skinPaletteAtlas,
                                        float deltaTime)
{
    (void)deltaTime;
    if (!m_Initialized || !m_GpuEnabled || !m_Pass) return;
    if (m_DataStore.GetActiveCharacterCount() == 0) return;
    if (m_DataStore.IsDispatchScheduledThisFrame()) return;
    if (!skinPaletteAtlas.IsValid()) return;

    // Same RGBuffer value the skinning pass writes - one resource id, so RenderGraph
    // orders the two atlas writers; no rebind dance, no phase pinning.
    m_Pass->Declare(frame, skinPaletteAtlas);
    m_DataStore.MarkDispatchScheduledThisFrame();
}

} // namespace Engine::Renderer
} // namespace GameEngine
