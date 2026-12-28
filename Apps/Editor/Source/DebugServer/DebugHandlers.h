#pragma once

#include <functional>
#include <memory>

namespace Logger
{
class RingBufferSink;
}

namespace GameEngine
{

class EditorDebugServer;
class EditorApplication;
struct EditorContext;
struct SceneViewCameraPose;
namespace Editor
{
class UndoRedoService;
}

// Register all MCP debug handlers on the given server. Must be called before
// EditorDebugServer::Start(). The RingBufferSink pointer is used for log
// retrieval; may be null if unavailable. RenderDoc is resolved lazily through
// the EditorApplication reference when trigger_capture is invoked.
void RegisterDebugHandlers(EditorDebugServer& server,
                           EditorApplication& app,
                           Logger::RingBufferSink* ringBufferSink);

// bake_far_form and get_far_form: a far form asked for by model and combination, its state, the record
// of its bake and its maps as PNG files, through the editor's far representation service.
void RegisterFarRepresentationDebugHandlers(EditorDebugServer& server);

// get_spline_recipes: how many recipes the spline recipe controllers observe.
void RegisterSplineRecipeDebugHandlers(EditorDebugServer& server);

// undo {force} and redo {force}: one step of the editor's undo history, as Ctrl+Z and Ctrl+Y take it. When a document
// changed since the step, nothing moves and the reply has undone (or redone) false, the reason and the documents;
// `force` takes the change away. `history` is the editor's service, which is null in an editor that has none.
void RegisterUndoDebugHandlers(EditorDebugServer& server, const std::unique_ptr<Editor::UndoRedoService>& history);

// Moves the main window's Scene View camera to `pose` and tells its panel the new
// angles. False when there is no Scene View.
bool ApplyMainSceneViewPose(EditorApplication& app, const SceneViewCameraPose& pose);

} // namespace GameEngine
