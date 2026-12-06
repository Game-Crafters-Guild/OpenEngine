#pragma once

#include "Types/FlatMap.h"

#include <filesystem>
#include <string>

namespace GameEngine::Editor
{

/// The tabs of the model inspector.
enum class ModelInspectorTab : int
{
    Model = 0,
    Lod = 1,
    Rig = 2
};

/// The tab each model's inspector shows, for the session. A caller that sets a model's tab before the model is
/// selected opens its inspector on that tab (the LOD tab lists the model's far forms).
class ModelInspectorTabs final
{
  public:
    /// The tab of `model`'s inspector; Model until a tab is chosen.
    static ModelInspectorTab& Of(const std::filesystem::path& model);

  private:
    static FlatMap<std::string, ModelInspectorTab>& Tabs();
};

} // namespace GameEngine::Editor
