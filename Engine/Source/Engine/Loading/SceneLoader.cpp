#include "Engine/Loading/SceneLoader.h"

#include "Assets/AssetManager.h"
#include "Components/Animation/Animator.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Loading/SceneLoadInstantiated.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Rendering/Core/Device.h"
#include "Scene/SceneEngineEmbedMaterializer.h"
#include "SceneLoadState.h"
#include "SplineRecipes/SplineRecipeSystem.h"
#include "TerrainECS/TerrainService.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::microseconds;
using Renderer = Engine::Renderer::RenderingLoop;
using Engine::Renderer::WorldDrawingHold;

double SecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// What a load in `step` waits for while the world is paused for its content; empty for a step
// that does not wait for content.
std::string_view WaitingFor(SceneLoadState::Step step)
{
    switch (step)
    {
        case SceneLoadState::Step::WaitingForScan: return "the asset scan";
        case SceneLoadState::Step::Reading: return "the scene read";
        case SceneLoadState::Step::WaitingForReady: return "the content";
        default: return {};
    }
}

// The entities of `world` with an Animator, the disabled ones too, in the order of their handles.
std::vector<ECS::EntityHandle> EntitiesWithAnimator(ECS::World& world)
{
    std::vector<ECS::EntityHandle> entities;
    world.Query<ECS::Read<Components::Animator>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::Animator&) { entities.push_back(entity); });
    std::ranges::sort(entities);
    return entities;
}

// An Additive load: the Animators that came since its instantiate began are its own.
std::vector<ECS::EntityHandle> AnimatorsAddedTo(ECS::World& world, const std::vector<ECS::EntityHandle>& shown)
{
    std::vector<ECS::EntityHandle> added;
    std::ranges::set_difference(EntitiesWithAnimator(world), shown, std::back_inserter(added));
    return added;
}

// The entities that the end of a load considers for a start; null for every one of the world. An Additive load leaves
// the running world's Animators as they are, playing or stopped.
const std::vector<ECS::EntityHandle>* AnimatorsOf(const PlacedScene& scene)
{
    return scene.AddedAnimators ? &*scene.AddedAnimators : nullptr;
}

// The skeleton binder bound the scene's skinned entities before the reveal, so the starts find their skeletons.
void StartAnimators(const PlacedScene& scene)
{
    auto& engine = EngineCore::GetInstance();
    if (ECS::World* world = engine.GetPrimaryWorld())
        Engine::Renderer::BootstrapSceneAnimators(*world, engine.GetAssetManager(), AnimatorsOf(scene));
}

// Null on a headless engine.
Rendering::IDevice* RenderDevice()
{
    Engine::Renderer::RenderServices* renderServices = EngineCore::GetInstance().GetRenderServices();
    return renderServices ? renderServices->GetDevice() : nullptr;
}

// The counts of the render device's disk pipeline cache; zeros with no render device.
Rendering::IPipelineCache::Statistics DiskPipelineCacheStatistics()
{
    const Rendering::IDevice* device = RenderDevice();
    return device ? device->GetDiskPipelineCacheStatistics() : Rendering::IPipelineCache::Statistics{};
}

// With no render services, nothing draws the world.
void HoldWorldDrawing(uint64 worldId, WorldDrawingHold hold)
{
    if (Engine::Renderer::RenderServices* renderServices = EngineCore::GetInstance().GetRenderServices())
        renderServices->Views().HoldActiveCameraViewsWorld(worldId, hold);
}

std::string DescribeError(const Scene::SceneIOError& error)
{
    std::string text = PathToUtf8(error.file);
    if (error.line > 0)
        text += ":" + std::to_string(error.line);
    if (!text.empty())
        text += ": ";
    return text + error.message;
}

// Runs on a job worker: the read uses no world, and the resolver's registry calls lock. An
// "alias:path" reads the AssetManager's source list, which has no lock: mount no source during a read. The
// include bound reads the source roots that Begin held on the main thread.
// The loader keeps the state until it sees ReadDone, so the job holds no reference to it.
void ReadOnWorker(SceneLoadState& state)
{
    state.ReadTicket.Start();
    state.Read = Scene::ReadSceneDocument(state.SceneFile, state.ReadOptions);
    if (state.Read)
        state.ReadTicket.Complete();
    else
        state.ReadTicket = {}; // WorkTicket has no Fail: an abandoned ticket counts as failed
    state.ReadDone.store(true, std::memory_order_release);
}

// Main thread. After ReadDone the read job does not write the document, so this empties it: a held
// operation of a cancelled load keeps no parsed scene. Returns whether the read has ended.
bool ReleaseDocumentIfReadEnded(SceneLoadState& state)
{
    if (!state.ReadDone.load(std::memory_order_acquire))
        return false;
    state.Read.Document = {};
    return true;
}

// The outgoing scene's generated spline content is released against the world it was
// generated in, before the clear (SplineRecipeSystem). The sculpts of its planets go with it.
void ReleaseSceneScopedContent(ECS::World& world)
{
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    auto* systems = loop ? loop->GetSystemManager() : nullptr;
    if (auto* recipes = systems ? systems->GetSystem<SplineRecipes::SplineRecipeSystem>() : nullptr)
        recipes->ReleaseSceneScoped(world);
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
        terrain->ResetPlanetSculpt();
}

// A CancelAll() noted in the loader's world work, with the loads that were queued at the call.
using NotedCancel = std::optional<std::vector<std::shared_ptr<SceneLoadState>>>;

// Marks the loader's world work, in which component hooks run. End() returns the noted CancelAll(). On a
// throw out of the work, the destructor moves the note to the loader's next tick: it cannot apply the
// cancel, because a Cancelled handler can throw too.
class WorldWorkScope
{
  public:
    WorldWorkScope(bool& inWorldWork, NotedCancel& noted, NotedCancel& atNextTick)
        : m_InWorldWork(inWorldWork), m_Noted(noted), m_AtNextTick(atNextTick)
    {
        m_InWorldWork = true;
    }
    ~WorldWorkScope()
    {
        if (!m_InWorldWork)
            return;
        m_InWorldWork = false;
        if (!m_Noted)
            return;
        auto& next = m_AtNextTick ? *m_AtNextTick : m_AtNextTick.emplace();
        std::ranges::move(*m_Noted, std::back_inserter(next));
        m_Noted.reset();
    }
    WorldWorkScope(const WorldWorkScope&) = delete;
    WorldWorkScope& operator=(const WorldWorkScope&) = delete;

    NotedCancel End()
    {
        m_InWorldWork = false;
        return std::exchange(m_Noted, std::nullopt);
    }

  private:
    bool& m_InWorldWork;
    NotedCancel& m_Noted;
    NotedCancel& m_AtNextTick;
};

bool IsSingle(const std::shared_ptr<SceneLoadState>& state)
{
    return state->Request.Mode == SceneLoadMode::Single;
}

constexpr std::string_view kCancelledByANewerLoad = "a newer load";
constexpr std::string_view kCancelledByCancelAll = "CancelAll()";
constexpr std::string_view kCancelledByTheClear = "the clear of the world";

// The contents of `world`; those of no world when it is null.
WorldContents ContentsOf(const ECS::World* world)
{
    return world ? WorldContents{world->GetWorldId(), world->GetLifecycleResetGeneration()} : WorldContents{};
}

// Takes the first `count` loads out of `queue`.
std::vector<std::shared_ptr<SceneLoadState>> TakeFirst(std::vector<std::shared_ptr<SceneLoadState>>& queue,
                                                       std::ptrdiff_t count)
{
    const auto end = queue.begin() + count;
    std::vector<std::shared_ptr<SceneLoadState>> taken(std::make_move_iterator(queue.begin()),
                                                       std::make_move_iterator(end));
    queue.erase(queue.begin(), end);
    return taken;
}
} // namespace

SceneLoader::SceneLoader(SceneLoadTracker& tracker)
    : m_Tracker(tracker),
      m_ReadCategory(tracker.RegisterCategory(
          {.Id = "scene.read", .Label = "Reading the scene", .Unit = SceneLoadTracker::CostUnit::Files})),
      m_InstantiateCategory(tracker.RegisterCategory(
          {.Id = "scene.instantiate", .Label = "Building the scene", .Unit = SceneLoadTracker::CostUnit::Files}))
{
}

SceneLoader::~SceneLoader()
{
    Shutdown();
}

SceneLoadOperation SceneLoader::Load(SceneLoadRequest request)
{
    auto state = std::make_shared<SceneLoadState>();
    state->Request = std::move(request);
    state->RequestedFor = ContentsOf(EngineCore::GetInstance().GetPrimaryWorld());
    state->Started = Clock::now();
    m_Queued.push_back(state);
    return SceneLoadOperation(std::move(state));
}

bool SceneLoader::IsLoading() const
{
    return m_Current != nullptr || !m_Queued.empty();
}

void SceneLoader::CancelAll()
{
    // The loads of a cancel that a throw left for the next tick were queued first.
    std::vector<std::shared_ptr<SceneLoadState>> queued =
        std::exchange(m_CancelAllAtNextTick, std::nullopt).value_or(std::vector<std::shared_ptr<SceneLoadState>>{});
    std::ranges::move(m_Queued, std::back_inserter(queued));
    m_Queued.clear();
    if (!m_InWorldWork)
    {
        CancelCurrentAnd(std::move(queued));
        return;
    }
    // A component hook calls it while the world is cleared or built: a cancel then would write the world
    // under the hook's lock and empty the document that the instantiate reads. Instantiate applies it.
    auto& noted = m_CancelAllAfterWorldWork ? *m_CancelAllAfterWorldWork : m_CancelAllAfterWorldWork.emplace();
    std::ranges::move(queued, std::back_inserter(noted));
}

void SceneLoader::CancelCurrentAnd(std::vector<std::shared_ptr<SceneLoadState>> queued)
{
    // A load that a Cancelled handler requests is queued after these and starts as usual.
    std::vector<std::shared_ptr<SceneLoadState>> cancelled = std::move(queued);
    if (m_Current)
        cancelled.insert(cancelled.begin(), EndCurrent());
    for (const std::shared_ptr<SceneLoadState>& state : cancelled)
        Cancel(state, kCancelledByCancelAll);
}

void SceneLoader::Tick(Clock::time_point now, Microseconds gpuWait)
{
    const Clock::time_point tickStart = Clock::now();
    // A CancelAll() that a throw out of the world work left applies before a queued load starts.
    if (NotedCancel noted = std::exchange(m_CancelAllAtNextTick, std::nullopt))
        CancelCurrentAnd(std::move(*noted));
    // A cancelled load is released here, on the main thread, once its read has ended.
    std::erase_if(m_Draining,
                  [](const std::shared_ptr<SceneLoadState>& state) { return ReleaseDocumentIfReadEnded(*state); });
    if (!m_Queued.empty())
        StartQueued(now);
    StartAnimatorsOfCancelledLoads();
    // The tracker's snapshot of this frame knows the scene's work only if an earlier tick instantiated it.
    const bool sceneInWorld = m_Current && m_Current->Current != SceneLoadState::Step::WaitingForScan &&
                              m_Current->Current != SceneLoadState::Step::Reading;
    if (m_Current)
        Advance(now);
    // One branch in a frame with no paused load.
    if (m_Current && m_Current->Request.PauseWorldDrawing)
        if (const std::string_view waitingFor = WaitingFor(m_Current->Current); !waitingFor.empty())
            m_Current->PauseReport.Tick(now, m_Current->Request.Scene, waitingFor, m_Tracker);
    if (m_Current)
        UpdateProgress(now, sceneInWorld);
    if (m_Current && m_Current->ReadyToShow)
        UpdateReveal();
    UpdateBudget(now, std::chrono::duration_cast<Microseconds>(Clock::now() - tickStart), gpuWait);
}

void SceneLoader::Shutdown()
{
    m_Queued.clear();
    m_CancelledInWorld.clear();
    m_CancelAllAtNextTick.reset();
    if (const std::shared_ptr<SceneLoadState> current = EndCurrent(); current && IsReadInFlight(*current))
        m_Draining.push_back(current);
    for (const std::shared_ptr<SceneLoadState>& state : m_Draining)
    {
        state->ReadTask.Wait();
        state->Read.Document = {}; // the read has ended: a held operation keeps no parsed scene
    }
    m_Draining.clear();
}

bool SceneLoader::IsReadInFlight(const SceneLoadState& state)
{
    return state.Current == SceneLoadState::Step::Reading && !state.ReadDone.load(std::memory_order_acquire);
}

void SceneLoader::StartQueued(Clock::time_point now)
{
    const auto afterNewestSingle = std::find_if(m_Queued.rbegin(), m_Queued.rend(), IsSingle).base();
    const bool hasSingle = afterNewestSingle != m_Queued.begin();
    if (!hasSingle && m_Current)
        return;
    std::vector<std::shared_ptr<SceneLoadState>> replaced =
        TakeFirst(m_Queued, hasSingle ? afterNewestSingle - m_Queued.begin() : 1);
    const std::shared_ptr<SceneLoadState> next = std::move(replaced.back());
    replaced.pop_back();
    // The load that starts is current before the others raise Cancelled, so IsLoading() is true in their handlers.
    if (std::shared_ptr<SceneLoadState> previous = EndCurrent())
        replaced.insert(replaced.begin(), std::move(previous));
    Begin(next, now);
    for (const std::shared_ptr<SceneLoadState>& older : replaced)
        Cancel(older, kCancelledByANewerLoad);
}

void SceneLoader::Begin(const std::shared_ptr<SceneLoadState>& state, Clock::time_point now)
{
    // The bar counts from here: the time that the load waited behind another one is no work of its own.
    state->Progress = SceneLoadProgress(now);
    auto& engine = EngineCore::GetInstance();
    const std::filesystem::path& assetRoot = engine.GetResolvedAssetRoot();
    state->SceneFile = assetRoot / state->Request.Scene;
    state->Resolver = std::make_unique<Scene::AssetManagerSceneResolver>(
        engine.GetAssetManager(), assetRoot, Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    state->Resolver->HoldSourceRoots();
    state->ReadOptions = {.AssetResolver = state->Resolver.get(),
                          .AssetRootOverride = assetRoot,
                          .ProjectRoot = engine.GetWorkspaceRoot()};
    state->ReadTicket =
        m_ReadCategory.BeginWork(m_Tracker.Intern(PathToUtf8(state->SceneFile)), 1.0);
    state->Current = SceneLoadState::Step::WaitingForScan;
    m_Current = state;
    // EndCurrent showed the world of a load that this one replaces, in this same tick: between two loads
    // with the switch, no frame shows it.
    if (state->Request.PauseWorldDrawing)
        PauseWorldDrawing();
    Logger::Log::Info("SceneLoad: loading '{}'", PathToUtf8(state->Request.Scene));
}

std::shared_ptr<SceneLoadState> SceneLoader::EndCurrent()
{
    ShowWorld();
    return std::exchange(m_Current, nullptr);
}

void SceneLoader::Advance(Clock::time_point now)
{
    SceneLoadState& state = *m_Current;
    switch (state.Current)
    {
        case SceneLoadState::Step::WaitingForScan:
            // The read looks up asset GUIDs, so it starts once the project's startup scan
            // has registered every file. The main thread never waits for the scan.
            if (EngineCore::GetInstance().GetAssetManager().GetRegistry().IsStartupScanRunning(
                    kAssetSourceAliasProject))
                return;
            StartRead(m_Current);
            return;
        case SceneLoadState::Step::Reading:
            if (!state.ReadDone.load(std::memory_order_acquire))
                return;
            if (!state.Read)
            {
                Fail(DescribeError(*state.Read.Error));
                return;
            }
            Instantiate();
            return;
        case SceneLoadState::Step::WaitingForReady:
            // The tracker's snapshot of this frame was taken after the frame that
            // instantiated, so it holds the resolve work that the instantiate began.
            if (!m_Tracker.IsReadyToShow())
                return;
            if (!state.Request.PauseWorldDrawing)
            {
                state.ReadyToShow = true;
                return;
            }
            // This snapshot covers a paused frame. The count starts with the snapshot of the next frame.
            // The live frames draw the world, but the player sees it only from Revealed.
            HideWorldUntilRevealed();
            state.Resumed = now;
            state.LastWorkMove = now;
            state.WorkMovesSeen = m_Tracker.GetStatus().WorkMoves;
            state.Current = SceneLoadState::Step::WaitingForReadyFramesAfterResume;
            // The log lines are the last step: where the sinks run on this thread, a sink can end the load,
            // so the lines read only locals.
            {
                const std::string summary = state.PauseReport.Summarize(now, state.Request.Scene, m_Tracker);
                const std::string scene = PathToUtf8(state.Request.Scene);
                const double seconds = SecondsSince(state.Started);
                const uint32_t pipelinesToBuild = m_Tracker.GetStatus().PipelinesToBuild;
                const auto [compilesQueued, compilesRunning] =
                    QueuedAndRunning(m_Tracker.GetStatus(), SceneLoadTracker::CostUnit::Variants);
                const Rendering::IPipelineCache::Statistics pipelines = DiskPipelineCacheStatistics();
                Logger::Log::Info("{}", summary);
                Logger::Log::Info("SceneLoad: '{}' resumed world drawing {:.2f} s after Load, hidden until revealed; "
                                  "{} pipeline(s) to build, {} shader compile(s) queued or running (each asks for a "
                                  "build when it ends); the device created {} pipeline(s) so far, {} of them served "
                                  "by the pipeline cache",
                                  scene, seconds, pipelinesToBuild, compilesQueued + compilesRunning,
                                  pipelines.TotalPipelines,
                                  pipelines.CacheHits);
            }
            return;
        case SceneLoadState::Step::WaitingForReadyFramesAfterResume:
            CountReadyFramesAfterResume(now);
            return;
        default:
            return;
    }
}

void SceneLoader::StartRead(const std::shared_ptr<SceneLoadState>& state)
{
    state->Current = SceneLoadState::Step::Reading;
    state->ReadTask = EngineCore::GetInstance().GetJobSystem().Submit([raw = state.get()] { ReadOnWorker(*raw); });
    if (!state->ReadTask.IsValid())
    {
        // The job system refused the job, so the read never runs.
        state->ReadTicket = {};
        state->ReadDone.store(true, std::memory_order_release);
        Fail("the job system did not accept the scene read");
    }
}

void SceneLoader::Instantiate()
{
    // OnInstantiated and a user system's OnStart can end the load with CancelAll(): the hold keeps its
    // state alive, and the loader then takes none of the load's later steps. It only runs what the
    // OnInstantiated of an Additive load queued.
    const std::shared_ptr<SceneLoadState> current = m_Current;
    SceneLoadState& state = *current;
    auto& engine = EngineCore::GetInstance();
    ECS::World* world = engine.EnsurePrimaryWorld();
    if (!world)
    {
        Fail("the engine has no primary world");
        return;
    }

    SceneLoadTracker::WorkTicket ticket =
        m_InstantiateCategory.BeginWork(m_Tracker.Intern(PathToUtf8(state.SceneFile)), 1.0);
    ticket.Start();
    // An Additive load keeps the world, its tick and the generated content of the scene it shows.
    const bool additive = state.Request.Mode == SceneLoadMode::Additive;
    Scene::SceneInstantiateResult result;
    NotedCancel cancelAll;
    std::vector<ECS::EntityHandle> shownAnimators; // of the running world, for an Additive load
    {
        // Component hooks run in this work. A CancelAll() from one applies when the work returns.
        WorldWorkScope worldWork(m_InWorldWork, m_CancelAllAfterWorldWork, m_CancelAllAtNextTick);
        if (additive)
        {
            // What the game queued before the load is not the load's.
            world->ProcessCommands();
            shownAnimators = EntitiesWithAnimator(*world);
        }
        // The materializer makes each material that the scene embeds a loaded asset.
        Scene::SceneEngineEmbedMaterializer materializer(engine.GetAssetManager());
        result = Scene::InstantiateSceneDocument(*world, state.Read.Document,
                                                 {.ClearWorldFirst = !additive,
                                                  .BeforeClear = [world] { ReleaseSceneScopedContent(*world); },
                                                  .EmbedMaterializer = &materializer});
        if (result)
        {
            state.Placed = std::make_shared<PlacedScene>();
            state.Placed->In = ContentsOf(world);
            if (additive)
                state.Placed->AddedAnimators = AnimatorsAddedTo(*world, shownAnimators);
        }
        cancelAll = worldWork.End();
    }
    // The world keeps no reference into the document. Release it, so that a held operation does
    // not keep the parsed scene. Read.Timings stay for the log.
    state.Read.Document = {};
    if (cancelAll)
        CancelCurrentAnd(std::move(*cancelAll));
    if (!additive)
        CancelLoadsForClearedContents(*world, state.Request.Scene);
    if (m_Current != current)
        return;
    if (!result)
    {
        ticket = {}; // WorkTicket has no Fail: an abandoned ticket counts as failed
        Fail(DescribeError(*result.Error));
        return;
    }
    // At the start of the first load the engine can have no primary world to pause.
    if (state.Request.PauseWorldDrawing)
        PauseWorldDrawing();

    // Each entity binds on the frame its model has landed; the scene.resolve gate holds
    // the reveal until the batch is bound. The batch takes every entity of the world that waits
    // for its model, so an Additive load also waits for the running world's held entities.
    auto* loop = engine.GetRenderingLoop();
    if (loop)
        state.PauseReport.SetResolveBatch(
            loop->GetSceneResolveService().EnqueueWorld(*world, engine.GetRenderServices()));

    SceneLoadInstantiated instantiated(*world, result.Degradation);
    if (state.Request.OnInstantiated)
        state.Request.OnInstantiated(instantiated);
    if (m_Current == current && instantiated.m_FailureReason)
    {
        ticket = {};
        Fail(*instantiated.m_FailureReason);
        return;
    }
    if (additive)
    {
        // What OnInstantiated queued is the load's too, also when it cancelled the load.
        WorldWorkScope worldWork(m_InWorldWork, m_CancelAllAfterWorldWork, m_CancelAllAtNextTick);
        world->ProcessCommands();
        state.Placed->AddedAnimators = AnimatorsAddedTo(*world, shownAnimators);
        cancelAll = worldWork.End();
    }
    if (cancelAll)
        CancelCurrentAnd(std::move(*cancelAll));
    // A cancelled load abandons its ticket, which the tracker counts as failed.
    if (m_Current != current)
        return;
    ticket.Complete();

    // A later load keeps the user systems that run: OnStart runs once per session.
    if (!NativeScripting::AreUserSystemsStarted(*world))
        NativeScripting::StartUserSystems(*world);
    if (m_Current != current)
        return;

    state.Current = SceneLoadState::Step::WaitingForReady;
    Logger::Log::Info("SceneLoad: '{}' instantiated, the world holds {} entities (read {:.1f} ms, clear {:.1f} ms, "
                      "instantiate {:.1f} ms)",
                      PathToUtf8(state.Request.Scene), world->GetEntityCount(),
                      state.Read.Timings.ReadMs + state.Read.Timings.ParseMs + state.Read.Timings.ValidateMs +
                          state.Read.Timings.SourcesMs,
                      result.Timings.ClearMs, result.Timings.InstantiateMs);
}

void SceneLoader::PauseWorldDrawing()
{
    const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return;
    m_HeldWorld = world->GetWorldId();
    HoldWorldDrawing(*m_HeldWorld, WorldDrawingHold::Paused);
}

void SceneLoader::HideWorldUntilRevealed()
{
    assert(m_HeldWorld && "the instantiate pauses the world of a load with PauseWorldDrawing");
    HoldWorldDrawing(*m_HeldWorld, WorldDrawingHold::Hidden);
}

void SceneLoader::ShowWorld()
{
    // Shutdown runs from the destructor too: with no world held, the engine is not read.
    if (!m_HeldWorld)
        return;
    HoldWorldDrawing(*m_HeldWorld, WorldDrawingHold::None);
    m_HeldWorld.reset();
}

void SceneLoader::CountReadyFramesAfterResume(Clock::time_point now)
{
    SceneLoadState& state = *m_Current;
    state.ReadyFramesInARow = m_Tracker.IsReadyToShow() ? state.ReadyFramesInARow + 1 : 0;
    if (state.ReadyFramesInARow >= kReadyFramesAfterResume)
    {
        state.ReadyToShow = true;
        return;
    }
    // The first limit counts the time in which no held work moved: builds that finish keep the world hidden.
    // The second counts from the resume: work that moves each frame and never ends still lets the world show.
    // A ready frame holds nothing.
    const SceneLoadTracker::LoadStatus& status = m_Tracker.GetStatus();
    if (status.ReadyToShow)
        return;
    if (status.WorkMoves != state.WorkMovesSeen)
    {
        state.WorkMovesSeen = status.WorkMoves;
        state.LastWorkMove = now;
    }
    const double secondsWithoutMove = std::chrono::duration<double>(now - state.LastWorkMove).count();
    const double secondsHidden = std::chrono::duration<double>(now - state.Resumed).count();
    const bool noProgress = secondsWithoutMove >= kMaxSecondsWithoutProgressAfterResume;
    if (!noProgress && secondsHidden < kMaxSecondsHiddenAfterResume)
        return;
    // The log line is the last step, as in Advance.
    state.ReadyToShow = true;
    const std::string limit =
        noProgress ? std::format("no held work moved in the last {:.1f} s", secondsWithoutMove)
                   : std::format("the world was hidden for {:.1f} s after the resume, the longest a load hides it",
                                 secondsHidden);
    Logger::Log::Error("SceneLoad: '{}' shows the world though the load is not ready: {}; holding: {}. Each holder "
                       "must complete or fail its tickets, and clear its gates when its work is done; work that "
                       "never ends must not hold the load.",
                       PathToUtf8(state.Request.Scene), limit, m_Tracker.Describe());
}

void SceneLoader::UpdateProgress(Clock::time_point now, bool sceneInWorld)
{
    SceneLoadState& state = *m_Current;
    // From the resume, the content is ready, and the work that the live frames ask for has no estimate:
    // the estimate stays 0, and the bar moves to its last value before ready at the speed limit.
    const bool contentReady =
        state.ReadyToShow || state.Current == SceneLoadState::Step::WaitingForReadyFramesAfterResume;
    state.SecondsRemaining = contentReady ? 0.0 : m_Tracker.GetStatus().SecondsRemaining;
    const SceneLoadProgress::Stage stage = state.ReadyToShow ? SceneLoadProgress::Stage::Ready
                                           : sceneInWorld    ? SceneLoadProgress::Stage::Resolving
                                                             : SceneLoadProgress::Stage::Reading;
    state.Progress.Update(now, state.SecondsRemaining, stage);
}

void SceneLoader::UpdateReveal()
{
    // A Ready handler can end the load with CancelAll(): the hold keeps its state alive until the check.
    const std::shared_ptr<SceneLoadState> current = m_Current;
    SceneLoadState& state = *current;
    if (state.Current != SceneLoadState::Step::WaitingForReveal)
    {
        // A Ready handler can call Reveal(): the check below sees it in this frame.
        state.Current = SceneLoadState::Step::WaitingForReveal;
        state.Ready.Invoke();
        if (m_Current != current)
            return;
    }
    if (state.Request.Reveal == SceneRevealPolicy::AtReady || state.RevealRequested)
        Reveal();
}

void SceneLoader::Reveal()
{
    // The Revealed handlers see the world shown and its Animators started.
    const std::shared_ptr<SceneLoadState> state = EndCurrent();
    state->Current = SceneLoadState::Step::Revealed;
    StartAnimators(*state->Placed);
    Logger::Log::Info("SceneLoad: '{}' revealed {:.2f} s after Load", PathToUtf8(state->Request.Scene),
                      SecondsSince(state->Started));
    // A game that ends without a clean exit keeps the pipelines of this scene. A running game can add many scenes,
    // so an Additive load leaves its new pipelines to the next save.
    if (Rendering::IDevice* device = RenderDevice(); device && IsSingle(state))
        device->RequestDiskPipelineCacheSave();
    state->Revealed.Invoke();
}

void SceneLoader::Fail(std::string_view reason)
{
    const std::shared_ptr<SceneLoadState> state = EndCurrent();
    state->Current = SceneLoadState::Step::Failed;
    const std::string text(reason);
    Logger::Log::Error("SceneLoad: cannot load '{}': {}", PathToUtf8(state->Request.Scene), text);
    state->Failed.Invoke(text);
}

void SceneLoader::Cancel(const std::shared_ptr<SceneLoadState>& state, std::string_view cause)
{
    // A submitted read, queued or running, ends on its worker, and the loader keeps the state
    // until then. Otherwise no read job writes the state, and the load gives up its document and its
    // read ticket now. The tracker counts the ticket of a load that waits for the scan as failed.
    if (IsReadInFlight(*state))
        m_Draining.push_back(state);
    else
    {
        state->ReadTicket = {};
        state->Read.Document = {};
    }
    if (state->Placed)
        m_CancelledInWorld.push_back(state->Placed);
    state->Current = SceneLoadState::Step::Cancelled;
    Logger::Log::Info("SceneLoad: '{}' cancelled by {}", PathToUtf8(state->Request.Scene), cause);
    state->Cancelled.Invoke();
}

void SceneLoader::CancelLoadsForClearedContents(const ECS::World& world, const std::filesystem::path& scene)
{
    const auto isForClearedContents = [now = ContentsOf(&world)](const std::shared_ptr<SceneLoadState>& state)
    { return !IsSingle(state) && state->RequestedFor != now; };
    std::vector<std::shared_ptr<SceneLoadState>> tooLate;
    std::ranges::copy_if(m_Queued, std::back_inserter(tooLate), isForClearedContents);
    std::erase_if(m_Queued, isForClearedContents);
    const std::string newScene = PathToUtf8(scene);
    for (const std::shared_ptr<SceneLoadState>& state : tooLate)
    {
        Logger::Log::Warning("SceneLoad: '{}' does not go into '{}': it was requested before that scene was in the "
                             "world. Request the parts of a scene in OnInstantiated, in its own systems, or in the "
                             "Ready handler of a load with WhenGameReleases.",
                             PathToUtf8(state->Request.Scene), newScene);
        Cancel(state, kCancelledByTheClear);
    }
}

void SceneLoader::StartAnimatorsOfCancelledLoads()
{
    if (m_CancelledInWorld.empty() || IsReplacingScene())
        return;
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    for (const std::shared_ptr<PlacedScene>& scene : std::exchange(m_CancelledInWorld, {}))
    {
        if (world && scene->In == ContentsOf(world))
            Engine::Renderer::QueueSceneAnimatorStarts(*world, AnimatorsOf(*scene));
    }
}

bool SceneLoader::IsReplacingScene() const
{
    return (m_Current && IsSingle(m_Current)) || std::ranges::any_of(m_Queued, IsSingle);
}

void SceneLoader::UpdateBudget(Clock::time_point now, Microseconds tickWork, Microseconds gpuWait)
{
    // While a Single load runs, the resolve slice takes what the frame bound leaves after the frame's
    // own main-thread work and this tick's load work. The frame's own work is the last frame's
    // period minus its load work and minus its GPU wait: the slice can use that wait.
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    if (!loop)
        return;
    if (!IsReplacingScene())
    {
        if (m_BudgetActive)
            loop->SetResolveSlice(Renderer::kResolveFrameSlice);
        m_BudgetActive = false;
        return;
    }
    if (m_BudgetActive)
    {
        const Microseconds period = std::chrono::duration_cast<Microseconds>(now - m_LastTick);
        const Microseconds loadWork = m_LastTickWork + loop->LastResolveStepTime();
        const Microseconds frameCost = std::max(Microseconds{0}, period - loadWork - gpuWait);
        loop->SetResolveSlice(
            std::clamp(kFrameBound - frameCost - tickWork, Renderer::kResolveFrameSlice, kFrameBound));
    }
    m_BudgetActive = true;
    m_LastTick = now;
    m_LastTickWork = tickWork;
}
} // namespace GameEngine
