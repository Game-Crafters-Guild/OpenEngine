#pragma once

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

#include "Core/CpuProfiler.h"
#include "Rendering/Camera/CameraTypes.h"
#include "SceneViewEvents.h"
#include "SceneViewGizmos.h"

namespace GameEngine {
namespace Editor {
namespace SceneTools {

class GizmoCollector;

class ISceneTool
{
public:
    virtual ~ISceneTool() = default;

    virtual const char* GetName() const = 0;

    virtual void OnActivated() { }
    virtual void OnDeactivated() { }

    // Once per editor frame while the tool is its view's active tool, before the world updates, with the
    // frame's time. A tool whose effect grows with the time the pointer is held (a brush) does that work here.
    virtual void OnFrame(std::chrono::steady_clock::time_point /*now*/) { }

    virtual void OnPointerEvent(const ScenePointerEvent& event) = 0;
    // The pointer left the view, or moved onto a control over the view that takes the pointer (a view overlay's bar,
    // the rotation gizmo), with no press held: a press there does not reach the tool, so a tool hides what it draws
    // under the pointer. It can come again while the pointer stays there; a tool's answer does not depend on how often.
    virtual void OnPointerLeft() { }
    // True when the tool's gizmos show where a press acts (a brush's ring): they draw also while the view hides its
    // transform gizmos.
    virtual bool DrawsWhileTransformGizmosHide() const { return false; }
    // The view offers a key to its active tool before its own camera keys. True: the tool used the
    // key, and the view does nothing more with it.
    virtual bool OnKeyEvent(const SceneKeyEvent& event) = 0;
    // The Delete key while the tool is active, before the view deletes the selected
    // entity: true when the tool took the key (it holds a selection of its own).
    virtual bool DeleteSelection() { return false; }
    // The text the Scene View's hover pill shows for what the tool points at, in place of the
    // hovered entity's name; empty for none. Shown during the tool's own drags too.
    virtual const std::string& GetHoverText() const
    {
        static const std::string kNone;
        return kNone;
    }

    virtual void GatherGizmos(GizmoCollector& collector) = 0;
};

class GizmoCollector
{
public:
    void Clear() { m_Gizmos.clear(); }

    void AddGizmo(IGizmo* gizmo)
    {
        if (gizmo)
        {
            m_Gizmos.push_back(gizmo);
        }
    }

    const std::vector<IGizmo*>& GetGizmos() const { return m_Gizmos; }

    bool Empty() const { return m_Gizmos.empty(); }

private:
    std::vector<IGizmo*> m_Gizmos;
};

class SceneToolContext
{
public:
    SceneToolContext() = default;
    ~SceneToolContext() = default;

    void SetView(Rendering::ViewId viewId) { m_ViewId = viewId; }
    Rendering::ViewId GetViewId() const { return m_ViewId; }

    void SetCamera(Rendering::CameraId cameraId) { m_CameraId = cameraId; }
    Rendering::CameraId GetCameraId() const { return m_CameraId; }

    void AddGlobalGizmo(IGizmo* gizmo)
    {
        if (gizmo && std::find(m_GlobalGizmos.begin(), m_GlobalGizmos.end(), gizmo) == m_GlobalGizmos.end())
            m_GlobalGizmos.push_back(gizmo);
    }

	    void SetActiveTool(ISceneTool* tool)
	    {
	        if (m_ActiveTool && m_ActiveTool != tool)
	            m_ActiveTool->OnDeactivated();
	        m_ActiveTool  = tool;
	        if (!m_DispatchingGizmoPointerEvent)
	        {
	            m_ActiveGizmo = nullptr;
	            m_ActiveHit   = GizmoHit{};
	        }
	        if (m_ActiveTool)
	            m_ActiveTool->OnActivated();
	    }
    ISceneTool* GetActiveTool() const { return m_ActiveTool; }

	    void HandlePointerEvent(const ScenePointerEvent& event)
	    {
	        GE_CPU_PROFILE_SCOPE("SceneToolContext.HandlePointerEvent");

	        if (!m_ActiveTool)
	        {
	            return;
	        }

	        if (m_CapturedTool && !(event.phase == PointerPhase::Down && event.button == PointerButton::Left))
	        {
	            GE_CPU_PROFILE_SCOPE("SceneToolContext.CapturedTool.OnPointerEvent");
	            m_CapturedTool->OnPointerEvent(event);
	            if (event.phase == PointerPhase::Up)
	                m_CapturedTool = nullptr;
	            return;
	        }

	        // Centralised gizmo picking/drag dispatch. On pointer-down we ask the
	        // active tool which gizmos it wants to expose, run hit-testing across
	        // them, and if a gizmo reports a hit we begin a drag session that
	        // receives subsequent pointer events until release.
	        if (event.phase == PointerPhase::Down && event.button == PointerButton::Left)
	        {
	            GE_CPU_PROFILE_SCOPE("SceneToolContext.PointerDown");
	            GizmoCollector collector;
	            {
	                GE_CPU_PROFILE_SCOPE("SceneToolContext.GatherGizmos");
	                m_ActiveTool->GatherGizmos(collector);
	                for (IGizmo* gizmo : m_GlobalGizmos)
	                    collector.AddGizmo(gizmo);
	            }
	
	            m_ActiveGizmo = nullptr;
	            m_ActiveHit   = GizmoHit{};
	
	            if (!collector.Empty())
	            {
	                bool     hasHit    = false;
	                GizmoHit bestHit   = {};
	                IGizmo*  bestGizmo = nullptr;
	
	                {
	                    GE_CPU_PROFILE_SCOPE("SceneToolContext.HitTestAllGizmos");
	                    for (IGizmo* gizmo : collector.GetGizmos())
	                    {
	                        if (!gizmo)
	                            continue;
	
	                        GizmoHitResult hitResult = gizmo->HitTest(event);
	                        if (!hitResult.hit)
	                            continue;
	
	                        if (!hasHit || hitResult.info.distance < bestHit.distance)
	                        {
	                            hasHit    = true;
	                            bestHit   = hitResult.info;
	                            bestGizmo = gizmo;
	                        }
	                    }
	                }
	
	                if (hasHit)
	                {
	                    m_ActiveGizmo = bestGizmo;
	                    m_ActiveHit   = bestHit;
	
	                    GE_CPU_PROFILE_SCOPE("SceneToolContext.ActiveGizmo.HandlePointerEvent");
	                    m_DispatchingGizmoPointerEvent = true;
	                    const bool consumed = m_ActiveGizmo->HandlePointerEvent(event, m_ActiveHit);
	                    m_DispatchingGizmoPointerEvent = false;
	                    if (consumed)
	                    {
	                        // Gizmo consumed the event; do not forward to the
	                        // tool itself.
	                        return;
	                    }
	                }
	            }
	        }
	        else
	        {
	            if (m_ActiveGizmo)
	            {
	                GE_CPU_PROFILE_SCOPE("SceneToolContext.ActiveGizmo.HandlePointerEvent");
	                m_DispatchingGizmoPointerEvent = true;
	                const bool consumed = m_ActiveGizmo->HandlePointerEvent(event, m_ActiveHit);
	                m_DispatchingGizmoPointerEvent = false;
	                if (consumed)
	                {
	                    if (event.phase == PointerPhase::Up)
	                    {
	                        m_ActiveGizmo = nullptr;
	                        m_ActiveHit   = GizmoHit{};
	                    }
	                    return;
	                }
	
	                if (event.phase == PointerPhase::Up)
	                {
	                    m_ActiveGizmo = nullptr;
	                    m_ActiveHit   = GizmoHit{};
	                }
	            }
	        }

	        // Fall back to tool-level handling when no gizmo captured the event.
	        GE_CPU_PROFILE_SCOPE("SceneToolContext.ActiveTool.OnPointerEvent");
	        if (event.phase == PointerPhase::Down && event.button == PointerButton::Left)
	            m_CapturedTool = m_ActiveTool;
	        m_ActiveTool->OnPointerEvent(event);
	    }

    // True when the active tool used the key.
    bool HandleKeyEvent(const SceneKeyEvent& event)
    {
        return m_ActiveTool && m_ActiveTool->OnKeyEvent(event);
    }

    // The pointer left the view, or moved onto a control over it, with no press held: the active tool's hover ends.
    void HandlePointerLeft()
    {
        if (m_ActiveTool)
            m_ActiveTool->OnPointerLeft();
    }

    // The active tool's gizmos to draw. While the view hides its transform gizmos, only a tool whose gizmos show
    // where a press acts adds them.
    void GatherGizmos(GizmoCollector& collector, bool transformGizmosShown)
    {
        if (m_ActiveTool && (transformGizmosShown || m_ActiveTool->DrawsWhileTransformGizmosHide()))
            m_ActiveTool->GatherGizmos(collector);
    }

private:
	    Rendering::ViewId   m_ViewId   { 0 };
	    Rendering::CameraId m_CameraId { 0 };
	    ISceneTool*         m_ActiveTool  = nullptr;
	    ISceneTool*         m_CapturedTool = nullptr;
	    IGizmo*             m_ActiveGizmo = nullptr; // non-owning
	    GizmoHit            m_ActiveHit   = {};
	    bool                m_DispatchingGizmoPointerEvent = false;
	    std::vector<IGizmo*> m_GlobalGizmos;
};

} // namespace SceneTools
} // namespace Editor
} // namespace GameEngine
