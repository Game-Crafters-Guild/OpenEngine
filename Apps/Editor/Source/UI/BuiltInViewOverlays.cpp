#include "UI/BuiltInViewOverlays.h"

#include "Editor/Assets/PendingAssetLoadsOverlay.h"
#include "Editor/Materials/ShaderCompileProgressOverlay.h"
#include "Editor/RenderPipeline/RenderPipelineStandInNotice.h"
#include "Scene/SceneLoadProgressOverlay.h"
#include "SceneView/SceneViewExposureHintOverlay.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Terrain/TerrainBrush/TerrainBrushBarOverlay.h"
#include "Terrain/TerrainInView/TerrainInViewOverlay.h"
#include "Terrain/TerrainPageCookOverlay.h"
#include "UI/ViewOverlay/ViewOverlayHost.h"

#include <memory>

namespace GameEngine::Editor
{

void RegisterBuiltInViewOverlays(const EditorContext& context)
{
    ViewOverlayHost& host = ViewOverlayHost::Get();
    // The column stacks the overlays in this order. The brush bar is first: the notices and progress pills that come
    // and go show under it, so the bar does not move.
    host.Register(std::make_unique<TerrainBrushBarOverlay>());
    host.Register(std::make_unique<SceneLoadProgressOverlay>(context));
    host.Register(std::make_unique<PendingAssetLoadsOverlay>());
    host.Register(std::make_unique<TerrainPageCookOverlay>());
    host.Register(std::make_unique<TerrainInViewOverlay>(context));
    host.Register(std::make_unique<ShaderCompileProgressOverlay>(context));
    host.Register(std::make_unique<RenderPipelineStandInNotice>(context));
    host.Register(std::make_unique<SceneViewNoticeOverlay>(context));
    host.Register(std::make_unique<SceneViewExposureHintOverlay>(context));
}

} // namespace GameEngine::Editor
