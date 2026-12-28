#pragma once

#include "EnumScanner.h"
#include "MarkerScanner.h"

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// One reflected field: its member name, its C++ type string (used to match enum fields to a
// scanned enum declaration and to resolve the web kind), its array extent text (nullopt when
// not an array), and its markers: the FieldFlags policy (Hidden / ReadOnly / Transient), the
// tooltip, the row label and the inspector range (nullopt when unmarked). Line is the 1-based
// line of the declaration. IncludedEnum is the simple name of the enum that the type names, when
// a header that the component's header includes declares it (EnumTable::Included).
struct ReflectedField
{
    std::string Name;
    std::string Type;
    std::optional<std::string> IncludedEnum;
    std::optional<std::string> ArrayExtent;
    bool Hidden = false;
    bool ReadOnly = false;
    bool Transient = false;
    std::optional<std::string> Tooltip;
    std::optional<std::string> Label;
    std::optional<FieldRange> Range;
    int Line = -1;
};

// A 1-based line of a file, as a compiler error names it.
struct SourcePlace
{
    std::string File;
    int Line = -1;
};

// One reflected struct. The struct markers: @ge-no-add, [DoNotSerialize], @ge-editor-only,
// @ge-engine-internal and @ge-readonly, with Writer the text after either of the last two (the
// system that writes the component). A struct with no fields is reflected only with @ge-tag (a
// tag component). Source is the index of its header in the scan's ComponentHeader list, Line the
// 1-based line of its `struct` head.
struct ReflectedStruct
{
    std::string Name;
    std::string Namespace;
    std::vector<ReflectedField> Fields;
    std::string Header;
    bool NoAdd = false;
    // A field of another component struct holds this struct: it lives only inside that owner.
    bool Element = false;
    bool DoNotSerialize = false;
    bool EditorOnly = false;
    bool EngineInternal = false;
    bool ReadOnly = false;
    std::string Writer;
    std::size_t Source = 0;
    int Line = -1;
    // The struct that declares the fields, this one or a base of the module's own: its qualified name, from whose scope a
    // field's type is looked up, and the index of its header.
    std::string FieldsOwner;
    std::size_t FieldsSource = 0;
    // Where the compiler reports that Fields does not hold each member: the members that the scanner cannot read, or the struct.
    std::vector<SourcePlace> CheckedAt;

    // True when an entity can add the struct on its own: it has no @ge-no-add and is no element.
    bool IsAddable() const { return !NoAdd && !Element; }
};

// One scanned header: its path as the scanner's errors print it, its include path
// ("Components/Rendering/MeshRenderer.h"), its raw lines (markers and `///` comments) and its
// comment-stripped text.
struct ComponentHeader
{
    std::string File;
    std::string IncludePath;
    std::vector<std::string> Lines;
    std::string Stripped;
};

struct SystemHook;

// A hook that a system declares, with the 1-based line in the system's file that a compiler error names. Base is the base of
// the system that declares the hook, and empty when the system does. The line is then that of the system.
struct DeclaredHook
{
    const SystemHook* Hook = nullptr;
    std::string Base;
    int Line = -1;
};

struct SystemConstantCheck;

// A check of a constant that a system or a base of it names. Base and Line are as in DeclaredHook. IsDeclared is false when
// that body only uses the constant, so the one of a base further away counts too.
struct NamedConstant
{
    const SystemConstantCheck* Check = nullptr;
    std::string Base;
    int Line = -1;
    bool IsDeclared = false;
};

// An assert about the ForEach of a system: a concept in ECS::Detail with its template arguments, and the text of the error.
// Line is as in DeclaredHook.
struct ForEachCheck
{
    std::string Concept;
    std::string Arguments;
    int Line = -1;
    std::string Message;
};

// One detected user system: an ECS::SystemBase-derived struct. Unlike a component it carries no reflected fields (a system is
// not a POD). Header is the include path, and File and the 1-based Line are what a compiler error names. Hooks holds the
// first declaration of each hook, and Constants the checks of the constants. IsABase is true when another type of the module
// inherits the system.
struct ReflectedSystem
{
    std::string Name;
    std::string Namespace;
    std::string Header;
    std::string File;
    int Line = -1;
    std::vector<DeclaredHook> Hooks;
    std::vector<NamedConstant> Constants;
    std::vector<ForEachCheck> ForEachChecks;
    bool IsABase = false;
};

// Enum declarations discovered across all scanned headers, keyed by simple (unqualified)
// name, plus the names seen with conflicting members: those are dropped so their fields fall
// back to integer serialization rather than risk a wrong name table.
struct EnumTable
{
    // Match and Of return pointers into the maps. An insert moves the entries and makes those pointers invalid.
    FlatMap<std::string, EnumDecl> ByName;
    FlatSet<std::string> Ambiguous;
    // The enums of the included headers, by simple name. Only a field with an IncludedEnum gets one of these.
    FlatMap<std::string, EnumDecl> Included;

    // The enum whose names `field` shows and saves, or nullptr.
    const EnumDecl* Of(const ReflectedField& field) const;

    // Resolve a field's C++ type string to a scanned enum declaration, or nullptr if it is not
    // a known (non-ambiguous) enum. Strips qualifiers and namespace: the last
    // whitespace-separated token, then its last "::" segment — "const Foo::Bar" matches "Bar".
    const EnumDecl* Match(std::string_view fieldType) const;
};

inline std::string QualifiedName(std::string_view ns, std::string_view name)
{
    return ns.empty() ? std::string(name) : std::string(ns) + "::" + std::string(name);
}

} // namespace GameEngine::ComponentScanner
