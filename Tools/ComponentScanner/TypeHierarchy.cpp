#include "TypeHierarchy.h"

#include "ApiDraft.h"
#include "FunctionParser.h"
#include "Lexical.h"
#include "ReflectedModel.h"
#include "StructParser.h"
#include "TypeAliasScanner.h"

#include <algorithm>
#include <utility>

namespace GameEngine::ComponentScanner
{
namespace
{

// The name in one entry of a base clause: "public Timed" in "public Timed< Doors >" is "Timed". The access words come first.
std::string BaseName(std::string_view entry)
{
    const std::vector<std::string> words = Lexical::SplitWhitespace(entry.substr(0, entry.find('<')));
    return words.empty() ? std::string() : words.back();
}

// The names in a base clause without their access words and template arguments: "public ECS::EntitySystem<Doors>, Listener"
// has "ECS::EntitySystem" and "Listener".
std::vector<std::string> BaseNames(std::string_view bases)
{
    std::vector<std::string> names;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= bases.size(); ++i)
    {
        if (i < bases.size() && (bases[i] == '<' || bases[i] == '('))
            ++depth;
        else if (i < bases.size() && (bases[i] == '>' || bases[i] == ')'))
            --depth;
        if (i < bases.size() && (bases[i] != ',' || depth > 0))
            continue;
        if (std::string name = BaseName(bases.substr(start, i - start)); !name.empty())
            names.push_back(std::move(name));
        start = i + 1;
    }
    return names;
}

// The scope around `scope`: "Game::Doors" is in "Game", and "Game" is in "".
std::string_view ScopeAround(std::string_view scope)
{
    const std::size_t end = scope.rfind("::");
    return end == std::string_view::npos ? std::string_view() : scope.substr(0, end);
}

// The innermost scope around both `scope` and `other`.
std::string_view CommonScope(std::string_view scope, std::string_view other)
{
    while (!scope.empty() && other != scope && !other.starts_with(std::string(scope) + "::"))
        scope = ScopeAround(scope);
    return scope;
}

} // namespace

bool InheritsBase(std::string_view bases, std::string_view baseName)
{
    const std::vector<std::string> names = BaseNames(bases);
    return std::any_of(names.begin(), names.end(),
                       [baseName](const std::string& name) { return Lexical::LastScopeSegment(name) == baseName; });
}

TypeHierarchy::TypeHierarchy(std::vector<std::string> engineBases) : m_EngineBases(std::move(engineBases)) {}

void TypeHierarchy::Add(std::size_t file, std::string_view strippedSource)
{
    for (const TypeHead& type : StructParser::FindTypes(strippedSource))
    {
        const DeclarationScope scope = FunctionParser::ScopeAt(strippedSource, type.Offset);
        if (!scope.InOtherBlock)
            AddType(ModuleType{Qualify(scope, type.Name), ScopeName(scope), type.Bases, file, type.Offset, false,
                               type.IsTemplate});
    }
    for (const TypeAlias& alias : TypeAliasScanner::Scan(strippedSource))
    {
        const DeclarationScope scope = FunctionParser::ScopeAt(strippedSource, alias.Offset);
        if (!scope.InOtherBlock)
            AddType(ModuleType{Qualify(scope, alias.Name), ScopeName(scope), alias.Target, file, alias.Offset, true});
    }
    for (NameImport& import : FindNameImports(strippedSource))
    {
        std::vector<NameImport>& imports = m_Imports.GetOrInsert(import.Scope);
        if (std::find(imports.begin(), imports.end(), import) == imports.end())
            imports.push_back(std::move(import));
    }
}

TypeHierarchy TypeHierarchy::WithSourceFile(std::size_t file, std::string_view strippedSource) const
{
    TypeHierarchy types(m_EngineBases);
    types.m_Headers = this;
    types.Add(file, strippedSource);
    return types;
}

void TypeHierarchy::AddType(ModuleType type)
{
    if (Find(type.CppName) != nullptr)
        return;
    m_Indices.InsertOrAssign(type.CppName, m_Types.size());
    m_Types.push_back(std::move(type));
}

const ModuleType* TypeHierarchy::Find(const std::string& cppName) const
{
    if (const std::size_t* index = m_Indices.Find(cppName))
        return &m_Types[*index];
    return m_Headers == nullptr ? nullptr : m_Headers->Find(cppName);
}

const ModuleType* TypeHierarchy::FindInScopesAround(std::string_view name, std::string_view scope) const
{
    if (name.starts_with("::"))
        return Find(std::string(name.substr(2)));
    const ModuleType* type = Find(QualifiedName(scope, name));
    for (; type == nullptr && !scope.empty(); type = Find(QualifiedName(scope, name)))
        scope = ScopeAround(scope);
    return type;
}

const ModuleType* TypeHierarchy::LookUp(std::string_view name, std::string_view scope) const
{
    if (name.starts_with("::"))
        return FindInScopesAround(name, scope);

    // C++ sees a type that `using namespace` opens in the innermost scope around both the line and the type.
    struct OpenedType
    {
        std::string_view Scope;
        const ModuleType* Type;
    };
    std::vector<OpenedType> opened;
    for (;; scope = ScopeAround(scope))
    {
        if (const ModuleType* type = Find(QualifiedName(scope, name)))
            return type;
        for (const TypeHierarchy* layer = this; layer != nullptr; layer = layer->m_Headers)
        {
            const std::vector<NameImport>* imports = layer->m_Imports.Find(std::string(scope));
            if (imports == nullptr)
                continue;
            for (const NameImport& import : *imports)
            {
                const std::optional<std::string> target = import.Resolve(name);
                const ModuleType* type = target ? FindInScopesAround(*target, scope) : nullptr;
                if (type != nullptr)
                    opened.push_back(OpenedType{import.Alias.empty() ? CommonScope(scope, type->Scope) : scope, type});
            }
        }
        // C++ refuses a name with two meanings in one scope, so the first type is the right one.
        const auto type = std::find_if(opened.begin(), opened.end(), [scope](const OpenedType& t) { return t.Scope == scope; });
        if (type != opened.end())
            return type->Type;
        if (scope.empty())
            return nullptr;
    }
}

Ancestry TypeHierarchy::Of(std::string_view bases, std::string_view scope) const
{
    Ancestry ancestry;
    Follow(bases, scope, ancestry);
    return ancestry;
}

void TypeHierarchy::Follow(std::string_view bases, std::string_view scope, Ancestry& ancestry) const
{
    for (const std::string& base : BaseNames(bases))
    {
        const ModuleType* type = LookUp(base, scope);
        if (type == nullptr)
        {
            const auto engineBase = std::find(m_EngineBases.begin(), m_EngineBases.end(), Lexical::LastScopeSegment(base));
            if (engineBase != m_EngineBases.end())
                ancestry.EngineBases.Insert(*engineBase);
            continue;
        }
        if (std::find(ancestry.OwnTypes.begin(), ancestry.OwnTypes.end(), type) != ancestry.OwnTypes.end())
            continue;
        ancestry.OwnTypes.push_back(type);
        Follow(type->Bases, type->Scope, ancestry);
    }
}

std::size_t TypeHierarchy::CountOf(std::string_view engineBase, std::string_view bases, std::string_view scope) const
{
    std::vector<const ModuleType*> path;
    return CountOf(engineBase, bases, scope, path);
}

std::size_t TypeHierarchy::CountOf(std::string_view engineBase, std::string_view bases, std::string_view scope,
                                   std::vector<const ModuleType*>& path) const
{
    std::size_t count = 0;
    for (const std::string& base : BaseNames(bases))
    {
        const ModuleType* type = LookUp(base, scope);
        if (type == nullptr)
        {
            if (Lexical::LastScopeSegment(base) == engineBase)
                ++count;
            continue;
        }
        if (std::find(path.begin(), path.end(), type) != path.end())
            continue;
        path.push_back(type);
        count += CountOf(engineBase, type->Bases, type->Scope, path);
        path.pop_back();
    }
    return count;
}

FlatSet<std::string> TypeHierarchy::Bases() const
{
    FlatSet<std::string> bases;
    for (const ModuleType& type : m_Types)
        if (!type.IsAlias)
            for (const ModuleType* base : Of(type.Bases, type.Scope).OwnTypes)
                bases.Insert(base->CppName);
    return bases;
}

FlatSet<std::string> FindInheritedTypes(const TypeHierarchy& types, const std::vector<ModuleFile>& files)
{
    FlatSet<std::string> inherited = types.Bases();
    for (std::size_t i = 0; i < files.size(); ++i)
        if (!files[i].IsHeader)
            for (const std::string& base : types.WithSourceFile(i, files[i].Source.Text).Bases())
                inherited.Insert(base);
    return inherited;
}

} // namespace GameEngine::ComponentScanner
