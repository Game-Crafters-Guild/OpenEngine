#include "UnregisteredType.h"

#include "ApiDraft.h"
#include "FunctionParser.h"

#include <algorithm>
#include <optional>

namespace GameEngine::ComponentScanner
{
namespace
{

// True when the scan reads `type`: it is one of the structs that StructParser::Parse returns for a header.
bool IsRead(const ModuleFile& file, const TypeHead& type)
{
    return file.IsHeader && std::any_of(file.Structs.begin(), file.Structs.end(), [&type](const ParsedStruct& s) {
        return s.DeclLine == type.Line && s.Name == type.Name;
    });
}

void SetReason(UnregisteredType& type, const ModuleFile& file, const std::string& enclosingClass, std::string_view kind)
{
    if (!file.IsHeader)
    {
        type.Reason = "the scanner registers a " + std::string(kind) + " from a header only";
        type.Fix = "move it to a header (.h or .hpp)";
    }
    else if (!enclosingClass.empty())
    {
        type.Reason = "it is inside '" + enclosingClass + "'";
        type.Fix = "move it out of '" + enclosingClass + "', to a namespace";
    }
    else if (std::string_view(file.Source.Text).substr(type.Begin).starts_with("class"))
    {
        type.Reason = "it is a class";
        type.Fix = "declare it as `struct " + type.Name + "`";
    }
    else
    {
        type.Reason = "it is in an unnamed namespace, in an extern block, or in a namespace whose name is not ASCII";
        type.Fix = "move it to a namespace with an ASCII name";
    }
}

} // namespace

std::vector<UnregisteredType> FindUnregisteredTypes(const ModuleFile& file, std::size_t index, const TypeHierarchy& types,
                                                    std::initializer_list<std::string_view> engineBases, std::string_view kind)
{
    std::vector<UnregisteredType> found;
    // The types that this file can name: those of the headers, and its own when it is a source file.
    std::optional<TypeHierarchy> withOwnTypes;
    for (const TypeHead& head : StructParser::FindTypes(file.Source.Text))
    {
        if (head.IsTemplate || head.Bases.empty() || IsRead(file, head))
            continue;
        const DeclarationScope scope = FunctionParser::ScopeAt(file.Source.Text, head.Offset);
        if (scope.InOtherBlock)
            continue;
        if (!file.IsHeader && !withOwnTypes)
            withOwnTypes = types.WithSourceFile(index, file.Source.Text);
        const Ancestry ancestry = (withOwnTypes ? *withOwnTypes : types).Of(head.Bases, ScopeName(scope));
        if (std::none_of(engineBases.begin(), engineBases.end(), [&ancestry](std::string_view base) { return ancestry.Has(base); }))
            continue;
        UnregisteredType& type = found.emplace_back();
        type.Name = head.Name;
        type.CppName = Qualify(scope, head.Name);
        type.Begin = head.Offset;
        type.End = head.End;
        type.Line = head.Line;
        type.InUnnamedNamespace = scope.InUnnamedNamespace;
        SetReason(type, file, scope.Class, kind);
    }
    return found;
}

} // namespace GameEngine::ComponentScanner
