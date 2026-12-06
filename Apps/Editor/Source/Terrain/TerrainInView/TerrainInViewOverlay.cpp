#include "Terrain/TerrainInView/TerrainInViewOverlay.h"

#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorContext.h"
#include "PlayMode/PlayModeManager.h"
#include "SceneView/SceneViewController.h"
#include "Terrain/TerrainInView/NewPlanetFrame.h"
#include "Terrain/TerrainInView/TerrainGroundWatch.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

using Clock = std::chrono::steady_clock;

// A step waits this long: a new planet's selection reaches the view in a frame or two, and a new ground's
// height pages and a Function base's height function arrive well inside it. A step still waiting then does
// nothing.
constexpr std::chrono::seconds kWaitForTerrain{10};

// A Scene View viewport the overlay host published: its camera is valid while its layer lives.
struct SceneView
{
    UIElement::WeakRef<UIElement> Layer;
    ViewOverlayCamera Camera;
};

// The world a step acts in. A scene change starts a new handle run, after which a stored handle can name
// another entity, so the step is dropped.
struct WorldStamp
{
    ECS::World* World = nullptr;
    ECS::EntityHandleRun Run;
};

struct FrameRequest
{
    WorldStamp Stamp;
    SceneView View;
    NewPlanetFrame Frame;
    Clock::time_point Until;
};

struct LiftRequest
{
    WorldStamp Stamp;
    SceneView View;
    TerrainGroundWatch Watch;
    Clock::time_point Until;
};

struct InViewState
{
    std::vector<SceneView> Views;
    // One per Scene View, from the last create only.
    std::vector<FrameRequest> Frames;
    std::vector<LiftRequest> Lifts;
};

InViewState& State()
{
    static InViewState state;
    return state;
}

WorldStamp StampOf(ECS::World& world)
{
    return {&world, world.GetEntityHandleRun()};
}

bool IsLive(const WorldStamp& stamp)
{
    return stamp.World != nullptr && ECS::World::IsEntityHandleRunLive(stamp.Run);
}

SceneViewController* ControllerOf(const SceneView& view)
{
    return view.Layer.Get() && view.Camera ? view.Camera() : nullptr;
}

bool HasLift(const InViewState& state, const UIElement* layer)
{
    return std::ranges::any_of(state.Lifts, [layer](const LiftRequest& lift) { return lift.View.Layer.Get() == layer; });
}

// True when the request is over: framed, or dropped because the user took the view, or its world, its view,
// its planet or its time is gone.
bool StepFrame(const FrameRequest& request, Clock::time_point now)
{
    SceneViewController* view = ControllerOf(request.View);
    if (!IsLive(request.Stamp) || !view || now > request.Until ||
        !request.Stamp.World->IsValid(request.Frame.Planet()))
        return true;
    switch (request.Frame.Advance(view->GetCameraPose(), view->GetSelectedEntities()))
    {
    case NewPlanetFrame::Step::Wait:
        return false;
    case NewPlanetFrame::Step::Frame:
        view->FrameOrigin();
        return true;
    case NewPlanetFrame::Step::Drop:
        return true;
    }
    return true;
}

// True when the request is over: the camera was lifted or stays, or the request was dropped because its
// world, its view or its time is gone.
bool StepLift(const LiftRequest& request, Clock::time_point now)
{
    SceneViewController* view = ControllerOf(request.View);
    if (!IsLive(request.Stamp) || !view || now > request.Until)
        return true;
    std::optional<SceneViewCameraPose> lift;
    if (!request.Watch.Settle(*request.Stamp.World, view->GetCameraPose(), lift))
        return false;
    if (lift)
        view->StartCameraTween(*lift, SceneViewController::kCameraMoveSeconds);
    return true;
}

// After an edit that can change a planar terrain's ground: each Scene View camera that the new ground reaches is
// lifted above it (TerrainGroundWatch::LiftedHeight), with the same x, z and direction.
void KeepSceneViewsAboveGround(ECS::World& world)
{
    InViewState& state = State();
    for (const SceneView& view : state.Views)
    {
        SceneViewController* controller = ControllerOf(view);
        // A view that already waits keeps the ground it read before the first of the edits.
        if (!controller || HasLift(state, view.Layer.Get()))
            continue;
        if (std::optional<TerrainGroundWatch> watch = TerrainGroundWatch::Start(world, controller->GetCameraPose()))
            state.Lifts.push_back({StampOf(world), view, *watch, Clock::now() + kWaitForTerrain});
    }
}

void OnComponentChanged(const EditorChangeNotifications::ComponentChangedEvent& event)
{
    if (event.world && TerrainGroundWatch::IsGroundChange(event))
        KeepSceneViewsAboveGround(*event.world);
}

void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event)
{
    if (event.world && TerrainGroundWatch::IsGroundChange(event))
        KeepSceneViewsAboveGround(*event.world);
}

} // namespace

void FrameNewTerrainInView(ECS::World& world, ECS::EntityHandle terrain)
{
    InViewState& state = State();
    state.Frames.clear();
    for (const SceneView& view : state.Views)
    {
        SceneViewController* controller = ControllerOf(view);
        if (!controller)
            continue;
        if (std::optional<NewPlanetFrame> frame = NewPlanetFrame::Start(world, terrain, controller->GetCameraPose(),
                                                                        controller->GetSelectedEntities()))
            state.Frames.push_back({StampOf(world), view, *frame, Clock::now() + kWaitForTerrain});
    }
}

TerrainInViewOverlay::TerrainInViewOverlay(const EditorContext& context)
    : m_Context(context)
{
    if (!m_Context.ChangeNotifications)
        return;
    m_ComponentChanged = m_Context.ChangeNotifications->SubscribeComponentChanged(&OnComponentChanged);
    m_WorldStructureChanged = m_Context.ChangeNotifications->SubscribeWorldStructureChanged(&OnWorldStructureChanged);
}

TerrainInViewOverlay::~TerrainInViewOverlay()
{
    if (m_Context.ChangeNotifications)
    {
        m_Context.ChangeNotifications->Unsubscribe(m_ComponentChanged);
        m_Context.ChangeNotifications->Unsubscribe(m_WorldStructureChanged);
    }
    State() = {};
}

void TerrainInViewOverlay::Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& camera)
{
    if (view == ViewOverlayView::Scene && camera)
        State().Views.push_back({UIElement::MakeWeakRef(&layer), camera});
}

void TerrainInViewOverlay::Update()
{
    InViewState& state = State();
    if (state.Frames.empty() && state.Lifts.empty())
        return;
    std::erase_if(state.Views, [](const SceneView& view) { return !view.Layer.Get(); });
    if (m_Context.PlayMode && m_Context.PlayMode->GetState() != PlayModeState::Edit)
    {
        state.Frames.clear();
        state.Lifts.clear();
        return;
    }
    const Clock::time_point now = Clock::now();
    std::erase_if(state.Frames, [now](const FrameRequest& request) { return StepFrame(request, now); });
    std::erase_if(state.Lifts, [now](const LiftRequest& request) { return StepLift(request, now); });
}

} // namespace GameEngine::Editor
