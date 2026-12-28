#pragma once

#include "TerrainECS/TerrainService.h"

namespace GameEngine::TestUtils
{

/// A new terrain service for one test, with no terrain of the test before it.
struct ScopedTerrainService
{
    ScopedTerrainService()
    {
        if (TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Shutdown();
        TerrainECS::TerrainService::Initialize();
    }

    ~ScopedTerrainService()
    {
        if (TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Shutdown();
    }
};

} // namespace GameEngine::TestUtils
