#pragma once

#include "Engine/Build/BuildPipeline.h"

namespace GameEngine::TestUtils
{
/// An export without the material cook step, which takes most of an export's time. For a test that checks nothing of
/// the cook. The export warns that it holds no cooked material programs.
class ExportWithoutMaterialCook : public BuildPipeline
{
public:
    ExportWithoutMaterialCook() : BuildPipeline(nullptr) { m_CooksMaterials = false; }
};
} // namespace GameEngine::TestUtils
