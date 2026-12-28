#include "ECSModules/Rendering/RenderingLoop.h"
#include "Assets/AssetManager.h"
#include "Core/CpuProfiler.h"
#include "Core/Time.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Engine/Rendering/DeviceLostEcsRecovery.h"
#include "Engine/Rendering/MeshReloadBoundsRefresh.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Rendering/Core/Device.h"

#include "Logger/Logger.h"

namespace GameEngine { namespace Engine::Renderer {

bool RenderingLoop::Initialize(RenderServices* renderServices) {
    if (m_Initialized) return true;
    auto& js = EngineCore::GetInstance().GetJobSystem();
    m_Systems = std::make_unique<ECS::SystemManager>(&js);
    // Each system update gets a CPU profiler scope with the system's name, on the thread that runs it.
    m_Systems->SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);

    // Rendering systems can make GPU objects in their update: a feature that initializes on first use, a pipeline
    // compiled on demand. On a device that keeps GPU objects on the thread that made them, such a call from a worker
    // crashes, so the waves run on the update thread. Only this function has both the schedule and the device.
    if (renderServices != nullptr)
    {
        const Rendering::IDevice* device = renderServices->GetDevice();
        if (device != nullptr && !device->GetCapabilities().supportsMultithreadedResourceCreation)
        {
            m_Systems->SetParallelWavesEnabled(false);
            Logger::Log::Info("RenderingLoop: ECS waves pinned to the update thread — this "
                              "device confines GPU objects to their creating thread");
        }
    }

    m_Schedule = std::make_unique<ECS::SystemScheduleBuilder>();
    AddRenderingSystemsToSchedule(*m_Schedule, renderServices);
    m_ScheduleBuilt = false;

    m_RenderServices = renderServices;
    if (AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager())
        m_FilesChanged = assets->FilesChanged.Subscribe(
            [this](std::span<const GUID> changed) { m_SceneResolves.NoteChangedFiles(changed); });
    m_Initialized = true;
    return true;
}

void RenderingLoop::BuildSchedule()
{
    if (m_ScheduleBuilt)
        return;
    if (!m_Systems)
        return;

    if (m_Schedule)
    {
        m_Schedule->BuildAndRegisterWithWaves(*m_Systems);
        // The builder stays alive as the schedule model: package DLLs loaded
        // at project open / player init contribute systems after this point,
        // and IntegrateLateSystems() re-solves the plan with them included.
    }
    m_ScheduleBuilt = true;
}

void RenderingLoop::IntegrateLateSystems()
{
    if (!m_Schedule || !m_Systems || !m_ScheduleBuilt)
        return;
    m_Schedule->BuildAndRegisterWithWaves(*m_Systems);
}

void RenderingLoop::Update(ECS::World& world, float32 deltaTime) {
    if (!m_Initialized || !m_Systems) return;
    // Reclaim slots retired between frames before binders allocate new ones.
    SkeletonStore::Instance().ReclaimRetiredRuntimes();
    if (!m_ScheduleBuilt)
    {
        // If the Engine didn’t explicitly build the schedule, do it now with
        // whatever has been added so far.
        BuildSchedule();
    }
    // A RenderServices with no device is not initialized: the render-services work below needs its device, texture
    // service, frame spine and material system, so its frame runs only the systems.
    Rendering::IDevice* const device = m_RenderServices ? m_RenderServices->GetDevice() : nullptr;

    // Once per in-place device rebuild, and before the suppression gate below: clear the GPU handles that ECS
    // components cache (morph runtime meshes) and mark their render columns dirty. A poll of the rebuild generation
    // keeps this on the thread that owns the world; the device's rebuild callback cannot reach ECS components.
    if (device)
    {
        const uint64 rebuildGeneration = device->GetDeviceRebuildGeneration();
        if (rebuildGeneration != m_LastDeviceRebuildGeneration)
        {
            m_LastDeviceRebuildGeneration = rebuildGeneration;
            if (rebuildGeneration != 0)
                RecoverEcsComponentHandlesAfterDeviceRebuild(world, *m_RenderServices);
        }
    }

    // While the device is lost, rebuilding or waiting for re-provision, its GPU resources (palette atlas, per-frame
    // write pool, animation stores) are freed or replaced, and the window's BeginFrame gate does not stop this path:
    // skip the frame until the device is Healthy again. A Hung device keeps running, because nothing was torn down.
    if (device)
    {
        const Rendering::DeviceHealth health = device->GetDeviceHealth();
        if (health != Rendering::DeviceHealth::Healthy && health != Rendering::DeviceHealth::Hung)
        {
            // Record the time of the first suppressed tick, so that the resume path can report the recovery time.
            if (!m_RenderSuppressed)
            {
                m_RenderSuppressed = true;
                m_SuppressionStart = std::chrono::steady_clock::now();
            }
            return;
        }
        // The first tick after a suppression: the frame resumes, and extraction rebuilds each record that the
        // recovery above marked dirty. Report the wall time from the first suppressed tick.
        if (m_RenderSuppressed)
        {
            const double resumeMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - m_SuppressionStart).count();
            Logger::Log::Warning(
                "Q6 slice 4: render-services frame RESUMED after {:.1f}ms suppressed (device recovery); "
                "first full-lane extraction rebuilds all records this tick.",
                resumeMs);
            m_RenderSuppressed = false;
        }
    }

    // Per-frame reset of world draw builder state. This must happen BEFORE any
    // extraction system runs (terrain, render, particles, etc.) because multiple
    // systems submit draws independently.
    if (device)
    {
        m_RenderServices->Textures().ObserveCpuTextureWorld(
            {world.GetWorldId(), world.GetLifecycleResetGeneration()});
        m_RenderServices->BeginWorldDrawFrame();

        // Reset per-frame GPU buffer pools BEFORE systems run. AnimationSystem
        // and SkinningUploadSystem allocate from PerFrameWritePool via
        // SkinPaletteAtlas (Reserve / Upload) — those must see the fresh slot.
        const uint32_t frameIndex = device->GetFrameIndex();
        m_RenderServices->GetPerFrameWritePool().BeginFrame(frameIndex);
        m_RenderServices->GetSkinPaletteAtlas().BeginFrame(
            m_RenderServices->GetPerFrameWritePool(), SkeletonStore::Instance().GetLivePaletteBoneCount());
        // Age each runtime's palette offset into its previous-frame field, after the atlas's new frame and
        // before the producers below: here AtlasPaletteOffsetBones still names last frame's atlas slot,
        // the slot that the TAA skinned motion-vector pass pairs with the previous-frame palette buffer.
        SkeletonStore::Instance().RollPaletteOffsets();
        // Clear previous frame's animation instances. Instances added during
        // this frame's AnimationSystem update survive until the compute
        // pass executes (end of frame). The next frame's BeginFrame clears.
        m_RenderServices->GetGPUAnimationDataStore().BeginFrame(frameIndex);
        // Same contract for the GPU retarget data store: BeginFrame resets m_DispatchScheduledThisFrame
        // and ends the last frame's handled runtimes, so the per-frame collectors start clean before
        // HumanoidRetargetSystem fills them.
        if (auto* retargetFeature = m_RenderServices->GetFeature<RetargetRenderFeature>())
        {
            if (retargetFeature->IsInitialized())
                retargetFeature->BeginFrame(frameIndex);
        }

        // An in-place model reload, drained in BeginWorldDrawFrame above, leaves each LocalBounds of its meshes stale.
        // Re-derive them here, before any wave: the readers of this column are in many modules and packages, and a
        // scheduled writer would need a dependency edge from each of them, also from a package that a game adds later.
        const std::vector<GUID> reloadedModels = m_RenderServices->TakeModelsReloadedInPlace();
        if (!reloadedModels.empty())
        {
            m_SkeletonResolveState = {};
            const MeshReloadBoundsRefreshReport boundsReport =
                RefreshLocalBoundsAfterMeshReload(world, *m_RenderServices, reloadedModels);
            if (boundsReport.ChangedAnything())
            {
                Logger::Log::Info(
                    "[AssetReload] LocalBounds re-derived after in-place mesh reload: "
                    "{} of {} renderable(s) updated ({} unresolved handle(s))",
                    boundsReport.BoundsRefreshed, boundsReport.EntitiesVisited,
                    boundsReport.HandlesUnresolved);
            }
        }

        // A model the drain reloaded or released invalidates the registration
        // the resolve service keeps for its later spawns.
        m_SceneResolves.EvictModels(m_RenderServices, m_RenderServices->TakeModelsInvalidated());
        // A material that left memory loads again while an entity still draws it.
        m_SceneResolves.EvictMaterials(world, m_RenderServices, m_RenderServices->TakeMaterialsUnregistered());
    }
    else if (!m_RenderServices)
    {
        const std::vector<GUID> invalidatedModels = EngineCore::GetInstance().TakeHeadlessModelsInvalidated();
        if (!invalidatedModels.empty())
        {
            if (Rendering::MeshGPURegistry* headlessRegistry = EngineCore::GetInstance().GetMeshRegistry())
            {
                for (const GUID& modelGuid : invalidatedModels)
                    headlessRegistry->UnregisterModel(modelGuid);
            }
            m_SkeletonResolveState = {};
            m_SceneResolves.EvictModels(nullptr, invalidatedModels);
        }
    }

    // Main thread before any wave: bind MeshRenderers, step resolves, and bind skeletons.
    // Null RenderServices runs CPU-only; a RenderServices without a device skips GPU resolve.
    if (device != nullptr || m_RenderServices == nullptr)
    {
        BindChangedMeshRenderers(world, m_RenderServices, m_MeshBindGate, m_SceneResolves);
        const auto resolveStart = std::chrono::steady_clock::now();
        m_SceneResolves.Step(world, m_RenderServices, m_ResolveSlice);
        m_LastResolveStepTime =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - resolveStart);
        BindChangedSkinnedMeshAnimation(world, m_SkeletonResolveState, m_SceneResolves);
    }

    // The world of this loop is the shown world: its rate, and no other world's, sets the pace of the animation clock.
    // Before the systems run, because the wind reads the clock in this frame.
    Time::Detail::AdvanceAnimationClock(world.GetSimulationClock().GetRate());
    {
        const SkeletonStore::SystemTickScope systemTick(SkeletonStore::Instance());
        const Profiling::ScopedCpuProfile systemsScope(Profiling::kEcsSystemsScopeName);
        m_Systems->Update(world, deltaTime);
    }
    if (device)
        m_RenderServices->GetSkinPaletteAtlas().EndFrame();
    // All system waves have joined, so no lock-free reader holds a retired slot.
    SkeletonStore::Instance().ReclaimRetiredRuntimes();
}

const RenderExtractionStats* RenderingLoop::GetExtractionStats() const
{
    // A walk over the loop's systems on each call; the system keeps its address while the loop lives.
    const auto* extraction = m_Systems ? m_Systems->GetSystem<RenderExtractionSystem>() : nullptr;
    return extraction ? &extraction->GetStats() : nullptr;
}

bool RenderingLoop::SetEveryNFramesByName(const std::string& systemName, uint32 n) {
    if (!m_Systems) return false;
    return m_Systems->SetSystemEveryNFramesByName(systemName, n);
}

} } // namespace GameEngine::Engine::Renderer
