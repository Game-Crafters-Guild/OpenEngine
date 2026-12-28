#include "IncludedEnums.h"

#include "ApiDraft.h"
#include "ApiKindResolver.h"
#include "FunctionParser.h"
#include "IncludeGraph.h"
#include "Lexical.h"
#include "MarkerAttachment.h"
#include "ScopeLookup.h"
#include "SourceFiles.h"
#include "StructParser.h"
#include "TypeAliasScanner.h"

#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <utility>

namespace GameEngine::ComponentScanner::IncludedEnums
{
namespace
{

namespace fs = std::filesystem;

// A type that a header declares. The lookup needs each type. With the enums alone, a field of a struct or of an alias
// would get the names of an unrelated enum that has the same simple name.
struct DeclaredType
{
    std::string CppName;
    int Line = -1;
    // Not set for a struct, a class and an alias, and for an enum that EnumScanner cannot read.
    std::optional<EnumDecl> Enum;
};

// The types that a header declares, by the header's absolute path. Each header is parsed once. It is nullopt for a
// header that is not parsed, because its text does not have the name of a field's type.
using TypesByFile = FlatMap<fs::path, std::optional<std::vector<DeclaredType>>>;

// A type that a field can name. Included is nullptr for a type of the component's own header, and Enum is nullptr for
// a type whose enumerators are not known.
struct VisibleType
{
    const DeclaredType* Type = nullptr;
    const EnumDecl* Enum = nullptr;
    const std::string* IncludePath = nullptr;
    const IncludedHeader* Included = nullptr;
};

// An included enum and the fields that name it.
struct NamedEnum
{
    VisibleType Declared;
    std::vector<ReflectedField*> Fields;
};

// The names of the fields' types, without the scopes that a field writes before them.
FlatSet<std::string> SimpleTypeNames(const std::vector<UnresolvedFields>& unresolved)
{
    FlatSet<std::string> names;
    for (const UnresolvedFields& entry : unresolved)
        for (const ReflectedField* field : entry.Fields)
            names.Insert(std::string(Lexical::LastScopeSegment(ScopeLookup::BareType(field->Type))));
    return names;
}

bool HasOneOf(std::string_view text, const FlatSet<std::string>& names)
{
    return std::any_of(names.begin(), names.end(),
                       [text](const std::string& name) { return Lexical::ContainsWord(text, name); });
}

// The types of a header. An alias that no field names is left out, because its scope costs a pass over the header.
std::vector<DeclaredType> ReadTypes(std::string_view strippedSource, const FlatSet<std::string>& fieldTypes)
{
    std::vector<DeclaredType> types;
    for (ScopedEnumDecl& scoped : EnumScanner::ScanScoped(strippedSource))
    {
        DeclaredType& type = types.emplace_back(DeclaredType{std::move(scoped.CppName), scoped.Decl.DeclLine, std::nullopt});
        if (!scoped.Decl.Members.empty())
            type.Enum = std::move(scoped.Decl);
    }

    // The scan that owns the header reports what it cannot read.
    std::vector<SourceWarning> warnings;
    for (const ParsedStruct& parsed : StructParser::Parse(strippedSource, warnings))
        types.push_back(DeclaredType{QualifiedName(parsed.Namespace, parsed.Name), parsed.DeclLine, std::nullopt});

    for (const TypeAlias& alias : TypeAliasScanner::Scan(strippedSource))
    {
        if (!fieldTypes.Contains(alias.Name))
            continue;
        const DeclarationScope scope = FunctionParser::ScopeAt(strippedSource, alias.Offset);
        if (!scope.InOtherBlock)
            types.push_back(DeclaredType{Qualify(scope, alias.Name), alias.Line, std::nullopt});
    }
    return types;
}

void AddTypes(const fs::path& file, const std::string& strippedSource, const std::string& includePath,
              const IncludedHeader* included, const FlatSet<std::string>& fieldTypes, TypesByFile& typesByFile,
              std::vector<VisibleType>& visible)
{
    const std::optional<std::vector<DeclaredType>>* types = typesByFile.Find(file);
    if (types == nullptr)
    {
        std::optional<std::vector<DeclaredType>> read;
        if (HasOneOf(strippedSource, fieldTypes))
            read = ReadTypes(strippedSource, fieldTypes);
        types = &typesByFile.InsertOrAssign(file, std::move(read));
    }
    if (!*types)
        return;
    for (const DeclaredType& type : **types)
        visible.push_back(VisibleType{&type, type.Enum ? &*type.Enum : nullptr, &includePath, included});
}

// The types that `header` and the headers that it includes declare, as far as a field can name them.
std::vector<VisibleType> TypesVisibleFrom(const ComponentHeader& header, const FlatSet<std::string>& fieldTypes,
                                          IncludeGraph& graph, TypesByFile& typesByFile)
{
    const fs::path file = FullPath(PathFromUtf8(header.File));
    std::vector<VisibleType> visible;
    AddTypes(file, header.Stripped, header.IncludePath, nullptr, fieldTypes, typesByFile, visible);
    for (const IncludedHeader* included : graph.Closure(file, header.Lines))
        AddTypes(included->File, included->Stripped, included->IncludePath, included, fieldTypes, typesByFile, visible);
    return visible;
}

// The types of `visible` that the written name can stand for, each qualified name once. The enumerators of an enum that
// is declared twice with different ones (the two branches of an #if) are not known.
std::vector<VisibleType> TypesNamed(std::string_view written, const std::vector<VisibleType>& visible)
{
    std::vector<VisibleType> named;
    for (const VisibleType& candidate : visible)
    {
        if (!ApiKindResolver::NamesQualified(written, candidate.Type->CppName))
            continue;
        const auto known = std::find_if(named.begin(), named.end(), [&candidate](const VisibleType& other) {
            return other.Type->CppName == candidate.Type->CppName;
        });
        if (known == named.end())
            named.push_back(candidate);
        else if (!known->Enum || !candidate.Enum || !SameMembers(*known->Enum, *candidate.Enum))
            known->Enum = nullptr;
    }
    return named;
}

// "Power/Modes.h:2 (GameEngine::Power::Mode)", joined for a warning.
std::string DescribePlaces(const std::vector<VisibleType>& types)
{
    std::vector<std::string> places;
    places.reserve(types.size());
    for (const VisibleType& type : types)
        places.push_back(*type.IncludePath + ":" + std::to_string(type.Type->Line) + " (" + type.Type->CppName + ")");
    return Join(places, ", ", " and ");
}

// The enum of an included header that the type of `field` names, or nullopt.
std::optional<VisibleType> FindEnum(const ReflectedStruct& component, const ReflectedField& field,
                                    const std::vector<VisibleType>& visible, std::ostream& err)
{
    const std::string written = ScopeLookup::BareType(field.Type);
    const std::vector<VisibleType> named = TypesNamed(written, visible);
    std::vector<std::string> names;
    names.reserve(named.size());
    for (const VisibleType& type : named)
        names.push_back(type.Type->CppName);

    const std::size_t index = ScopeLookup::LookUp(written, component.FieldsOwner, names);
    if (index == ScopeLookup::kNotFound)
        return std::nullopt;
    if (index == ScopeLookup::kAmbiguous)
    {
        if (std::any_of(named.begin(), named.end(), [](const VisibleType& type) { return type.Enum != nullptr; }))
            err << "warning: " << component.Name << "." << field.Name << " names the enum `" << written
                << "`, which more than one included header declares: " << DescribePlaces(named)
                << ". Fix: qualify the name as C++ finds it from the component.\n";
        return std::nullopt;
    }
    if (named[index].Enum == nullptr || named[index].Included == nullptr)
        return std::nullopt;
    return named[index];
}

void AddField(const VisibleType& declared, ReflectedField* field, std::vector<NamedEnum>& sameSimpleName)
{
    auto known = std::find_if(sameSimpleName.begin(), sameSimpleName.end(), [&declared](const NamedEnum& other) {
        return other.Declared.Type->CppName == declared.Type->CppName;
    });
    if (known == sameSimpleName.end())
        known = sameSimpleName.insert(sameSimpleName.end(), NamedEnum{declared, {}});
    known->Fields.push_back(field);
}

// Puts the enum with the simple name `name` in the table and binds its fields to it. More than one enum has no table.
void BindFields(const std::string& name, const std::vector<NamedEnum>& found, EnumTable& enums, std::ostream& err)
{
    if (found.size() > 1)
    {
        std::vector<VisibleType> types;
        for (const NamedEnum& entry : found)
            types.push_back(entry.Declared);
        err << "warning: the enum name `" << name << "` stands for two enums the components' fields name: "
            << DescribePlaces(types)
            << ". The generated name table holds one enum per name, so their fields save numbers. Fix: rename one "
               "of the enums.\n";
        enums.Ambiguous.Insert(name);
        return;
    }
    const NamedEnum& only = found.front();
    const std::vector<std::string>& lines = only.Declared.Included->Lines;
    std::vector<SourceWarning> reportedByReportMarkerMistakes;
    EnumDecl declared = *only.Declared.Enum;
    MarkerAttachment::ReadEnumLabels(declared, lines, MarkerScanner::Scan(lines, reportedByReportMarkerMistakes).Labels);
    enums.Included.InsertOrAssign(name, std::move(declared));
    for (ReflectedField* field : only.Fields)
        field->IncludedEnum = name;
}

void ReportMarkerMistakes(const IncludedHeader& header, const std::vector<fs::path>& scannedByOthers, std::ostream& err)
{
    for (const fs::path& folder : scannedByOthers)
        if (!RelativePathUnderRoot(header.File, FullPath(folder)).empty())
            return;
    std::vector<SourceWarning> warnings;
    MarkerScanner::Scan(header.Lines, warnings);
    ReportWarnings(Utf8(header.File), warnings, err);
}

} // namespace

ReachedHeaders Resolve(const std::vector<UnresolvedFields>& unresolved, const std::vector<ComponentHeader>& headers,
                       const IncludeFolders& folders, EnumTable& enums, std::ostream& err)
{
    const FlatSet<std::string> fieldTypes = SimpleTypeNames(unresolved);
    IncludeGraph graph(folders.Searched);
    TypesByFile typesByFile;
    FlatMap<std::string, std::vector<NamedEnum>> bySimpleName;
    for (const UnresolvedFields& entry : unresolved)
    {
        const std::vector<VisibleType> visible =
            TypesVisibleFrom(headers[entry.Component->FieldsSource], fieldTypes, graph, typesByFile);
        for (ReflectedField* field : entry.Fields)
            if (const std::optional<VisibleType> found = FindEnum(*entry.Component, *field, visible, err))
                AddField(*found, field, bySimpleName.GetOrInsert(found->Enum->Name));
    }
    for (const auto& [name, found] : bySimpleName)
        BindFields(name, found, enums, err);

    FlatSet<fs::path> scanned;
    for (const ComponentHeader& header : headers)
        scanned.Insert(FullPath(PathFromUtf8(header.File)));
    ReachedHeaders result;
    for (const IncludedHeader* header : graph.ReadHeaders())
    {
        if (scanned.Contains(header->File))
            continue;
        ReportMarkerMistakes(*header, folders.ScannedByOthers, err);
        result.Files.push_back(header->File);
        if (typesByFile.Find(header->File)->has_value())
            ++result.Parsed;
    }
    return result;
}

} // namespace GameEngine::ComponentScanner::IncludedEnums
