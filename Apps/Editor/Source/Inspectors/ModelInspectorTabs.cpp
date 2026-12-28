#include "Inspectors/ModelInspectorTabs.h"

#include "Types/PathUtils.h"

namespace GameEngine::Editor
{

ModelInspectorTab& ModelInspectorTabs::Of(const std::filesystem::path& model)
{
    return Tabs().GetOrInsert(PathToUtf8(model));
}

FlatMap<std::string, ModelInspectorTab>& ModelInspectorTabs::Tabs()
{
    static FlatMap<std::string, ModelInspectorTab> s_Tabs;
    return s_Tabs;
}

} // namespace GameEngine::Editor
