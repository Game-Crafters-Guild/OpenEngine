#include "TileStreamDebug.h"
#include "Core/Application.h"

#include <cstdlib>

namespace GameEngine::TerrainECS
{

bool IsTileStreamDebugEnabled()
{
    static const bool kEnabled = std::getenv("GE_TERRAIN_TILE_DEBUG") != nullptr;
    return kEnabled;
}

uint64 TileDebugFrameIndex()
{
    const Application* application = Application::Get();
    return application ? application->GetFrameCount() : 0;
}

} // namespace GameEngine::TerrainECS
