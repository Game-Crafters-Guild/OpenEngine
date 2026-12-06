#include "WebComponentModel.h"

#include "FieldKindResolver.h"
#include "Lexical.h"

#include "Types/ParseNumber.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

namespace GameEngine::ComponentScanner
{
namespace
{

// "FovY" -> "fovY", "MeshNameId" -> "meshNameId", "IBLScale" -> "iblScale", "UV" -> "uv":
// the leading capital run is lowered, keeping the capital that starts the next word.
std::string CamelCase(const std::string& name)
{
    std::size_t run = 0;
    while (run < name.size() && Lexical::IsUpper(name[run]))
        ++run;
    if (run == 0)
        return name;
    const std::size_t lower = (run == name.size() || run == 1) ? run : run - 1;
    std::string result = name;
    for (std::size_t i = 0; i < lower; ++i)
        result[i] = Lexical::ToLower(result[i]);
    return result;
}

// The extent text of a field whose type reflects as `elementCount` elements: the declared
// extent times that count, or the count alone for a field that is not an array.
std::optional<std::string> WebExtent(const std::optional<std::string>& declared, std::optional<int> elementCount)
{
    if (!elementCount)
        return declared;
    if (!declared)
        return std::to_string(*elementCount);
    if (const std::optional<std::int64_t> count = GameEngine::ParseInt(*declared); count && std::in_range<int>(*count))
        return std::to_string(*count * *elementCount);
    return "(" + *declared + ") * " + std::to_string(*elementCount);
}

} // namespace

std::optional<WebComponentModel> WebComponentModel::Build(const std::vector<ReflectedStruct>& reflected,
                                                          const FlatMap<std::string, std::string>& aliases,
                                                          const EnumTable& enums,
                                                          const FlatSet<std::string>& knownStructs,
                                                          std::vector<std::string>& errors)
{
    std::vector<const ReflectedStruct*> ordered;
    for (const ReflectedStruct& r : reflected)
        if (!r.EditorOnly)
            ordered.push_back(&r);
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const ReflectedStruct* a, const ReflectedStruct* b) { return a->Name < b->Name; });

    WebComponentModel model;
    FlatMap<std::string, const EnumDecl*> usedEnums;

    for (const ReflectedStruct* r : ordered)
    {
        WebComponent component;
        component.Name = r->Name;
        component.NoAdd = !r->IsAddable();
        component.EngineInternal = r->EngineInternal;
        for (const ReflectedField& f : r->Fields)
        {
            if (f.Hidden || f.Transient)
                continue;
            if (f.ArrayExtent && f.ArrayExtent->find(']') != std::string::npos)
            {
                errors.push_back(r->Name + "." + f.Name + " is a multi-dimensional array ([" + *f.ArrayExtent +
                                 "]), which the web types cannot express; declare it with one subscript.");
                continue;
            }
            const ResolvedKind resolved = FieldKindResolver::Resolve(f, aliases, enums);
            if (resolved.Kind == FieldKind::Unknown)
            {
                const WebOmissionReason reason = knownStructs.Contains(resolved.TypeName)
                                                     ? WebOmissionReason::NoReflectedKind
                                                 : enums.Ambiguous.Contains(resolved.TypeName)
                                                     ? WebOmissionReason::AmbiguousEnum
                                                     : WebOmissionReason::UnresolvedType;
                model.Omitted.push_back(WebOmission{r->Name, f.Name, f.Type, reason});
                continue;
            }
            if (resolved.Enum)
                usedEnums.InsertOrAssign(resolved.Enum->Name, resolved.Enum);
            component.Fields.push_back(WebField{f.Name, CamelCase(f.Name), resolved.Kind, resolved.Enum,
                                                WebExtent(f.ArrayExtent, resolved.ElementCount),
                                                f.ReadOnly, f.Tooltip, f.Label, f.Range});
        }
        model.Components.push_back(std::move(component));
    }

    FlatSet<std::string> componentNames;
    for (const WebComponent& c : model.Components)
        componentNames.Insert(c.Name);
    for (const auto& [enumName, decl] : usedEnums)
        if (componentNames.Contains(enumName))
            errors.push_back("the enum " + enumName + " and the component " + enumName +
                             " would share one name in components.d.ts; rename one of them.");

    if (!errors.empty())
        return std::nullopt;
    for (const auto& [enumName, decl] : usedEnums)
        model.Enums.push_back(decl);
    return model;
}

} // namespace GameEngine::ComponentScanner
