#include "Engine/Build/EditorOnlyComponentNames.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"

namespace GameEngine
{
namespace
{
std::string NameKey(std::string_view name)
{
    return ReplaceAll(ToLowerAscii(name), ".", "::");
}
} // namespace

EditorOnlyComponentNames EditorOnlyComponentNames::OfRegisteredComponents()
{
    Scene::EnsureBuiltInSchemasRegistered();
    EditorOnlyComponentNames names;
    for (const std::string& name :
         Scene::SceneSchemaRegistry::NamesOfComponents(&ECS::ComponentFieldRegistry::IsComponentEditorOnly))
        names.m_Names.Insert(NameKey(name));
    return names;
}

bool EditorOnlyComponentNames::Contains(std::string_view component) const
{
    return m_Names.Contains(NameKey(component));
}

} // namespace GameEngine
