#include "Inspectors/ModelInspectorTabs.h"

namespace GameEngine::Editor
{

ModelInspectorTab& ModelInspectorTabs::Of(const std::filesystem::path& model)
{
    return Tabs().GetOrInsert(model.generic_string());
}

FlatMap<std::string, ModelInspectorTab>& ModelInspectorTabs::Tabs()
{
    static FlatMap<std::string, ModelInspectorTab> s_Tabs;
    return s_Tabs;
}

} // namespace GameEngine::Editor
