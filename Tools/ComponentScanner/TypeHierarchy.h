#pragma once

#include "ModuleFile.h"
#include "NameImport.h"

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// True if the base-clause inherits a base whose simple (unqualified) name matches baseName —
// InheritsBase("public ECS::ComponentBase", "ComponentBase") == true. Strips access / virtual
// specifiers, namespace qualifiers, and any template arguments.
bool InheritsBase(std::string_view bases, std::string_view baseName);

// A type that a file of the module declares: a struct or a class with a body, or an alias, whose target is its
// base. File is the index of the file, and Offset the position of the type's keyword in the text of it.
struct ModuleType
{
    std::string CppName;
    std::string Scope;
    std::string Bases;
    std::size_t File = 0;
    std::size_t Offset = 0;
    bool IsAlias = false;
    bool IsTemplate = false;
};

// What a type inherits, through any number of the module's own types. OwnTypes point into the hierarchy.
struct Ancestry
{
    std::vector<const ModuleType*> OwnTypes;
    FlatSet<std::string> EngineBases;

    bool Has(std::string_view engineBase) const { return EngineBases.Contains(std::string(engineBase)); }
};

// The types that a file of a module can name, with their bases: the types of the headers, and for a source file its own
// types too. It finds the engine base of a type that inherits a base of the module's own: `struct Health : Stat` with
// `struct Stat : ECS::ComponentBase`.
class TypeHierarchy
{
  public:
    // `engineBases` are the simple names of the engine's bases, which no file of the module declares.
    explicit TypeHierarchy(std::vector<std::string> engineBases = {});

    // Adds the types of one file. Of two types with one qualified name, as in the branches of an #if, the first stays.
    void Add(std::size_t file, std::string_view strippedSource);

    // What one source file can name: its own types and those of this hierarchy, which must outlive the result.
    TypeHierarchy WithSourceFile(std::size_t file, std::string_view strippedSource) const;

    // The ancestry of a type with the base clause `bases` that is declared in `scope`. A base is looked up as C++ looks a
    // name up, through `using` lines and namespace aliases too. Only a base that is no type of the module can be an engine base.
    Ancestry Of(std::string_view bases, std::string_view scope) const;

    // How many bases of a type with the base clause `bases` in `scope` are the engine base `engineBase`, on any path.
    std::size_t CountOf(std::string_view engineBase, std::string_view bases, std::string_view scope) const;

    // The qualified names of the module's types that a type of this layer inherits.
    FlatSet<std::string> Bases() const;

  private:
    void Follow(std::string_view bases, std::string_view scope, Ancestry& ancestry) const;

    // CountOf for a type that the types of `path` inherit. A type that is in `path` already ends the search.
    std::size_t CountOf(std::string_view engineBase, std::string_view bases, std::string_view scope,
                        std::vector<const ModuleType*>& path) const;

    void AddType(ModuleType type);

    // The type with the qualified name `cppName`, or null.
    const ModuleType* Find(const std::string& cppName) const;

    // The type that `name` means in `scope`, or null. `using` lines and namespace aliases do not count in the first one.
    const ModuleType* FindInScopesAround(std::string_view name, std::string_view scope) const;
    const ModuleType* LookUp(std::string_view name, std::string_view scope) const;

    // The hierarchy that WithSourceFile extends, or null.
    const TypeHierarchy* m_Headers = nullptr;
    std::vector<std::string> m_EngineBases;
    std::vector<ModuleType> m_Types;
    // The index in m_Types of each qualified name.
    FlatMap<std::string, std::size_t> m_Indices;
    // The imports of the module's files, by their scope.
    FlatMap<std::string, std::vector<NameImport>> m_Imports;
};

// The qualified names of the types that another type of the module `files` inherits, in a header or in a source file. `types`
// holds the types of the headers.
FlatSet<std::string> FindInheritedTypes(const TypeHierarchy& types, const std::vector<ModuleFile>& files);

} // namespace GameEngine::ComponentScanner
