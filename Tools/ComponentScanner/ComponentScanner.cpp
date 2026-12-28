#include "ComponentScanner.h"

#include "ApiJsonEmitter.h"
#include "ApiKindResolver.h"
#include "ApiScanner.h"
#include "BindingRules.h"
#include "CSharpBindingEmitter.h"
#include "CommentStripper.h"
#include "ComponentChecks.h"
#include "ComponentMirror.h"
#include "ComponentMirrorCSharpEmitter.h"
#include "ComponentMirrorLayoutEmitter.h"
#include "ComponentMirrorResolver.h"
#include "DtsEmitter.h"
#include "EnumScanner.h"
#include "FieldKindResolver.h"
#include "IncludedEnums.h"
#include "JsonEmitter.h"
#include "Lexical.h"
#include "MarkerAttachment.h"
#include "MarkerScanner.h"
#include "NativeBindingEmitter.h"
#include "ReflectedModel.h"
#include "ReflectionEmitter.h"
#include "ScopeLookup.h"
#include "SourceFiles.h"
#include "StructParser.h"
#include "SystemChecks.h"
#include "TypeAliasScanner.h"
#include "TypeHierarchy.h"
#include "WebComponentModel.h"

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace GameEngine::ComponentScanner
{
namespace
{

namespace fs = std::filesystem;

constexpr std::string_view kComponentNamespace = "GameEngine::Components";

struct SkippedStruct
{
    std::string Name;
    std::string Header;
    std::string Reason;
};

// Header extensions the scanner reflects from: any of these can be #include'd by the
// generated registration TU. The file watcher (NativeScriptManager) watches .h/.hpp, so
// .hpp components must be detected too.
bool IsHeaderExtension(const std::string& ext)
{
    return EqualsIgnoreCase(ext, ".h") || EqualsIgnoreCase(ext, ".hpp") || EqualsIgnoreCase(ext, ".hxx") ||
           EqualsIgnoreCase(ext, ".hh");
}

bool IsTranslationUnit(const std::string& ext)
{
    return EqualsIgnoreCase(ext, ".cpp") || EqualsIgnoreCase(ext, ".cc") || EqualsIgnoreCase(ext, ".cxx");
}

// The files of a module beside its headers that hold C++: its translation units and the sources that a header includes. The
// scan reads no component or system from them, because the generated unit includes headers by path; the checks report one.
bool IsCppSource(const std::string& ext)
{
    return IsTranslationUnit(ext) || EqualsIgnoreCase(ext, ".inl") || EqualsIgnoreCase(ext, ".ipp") ||
           EqualsIgnoreCase(ext, ".tpp") || EqualsIgnoreCase(ext, ".inc");
}

// Locate "Engine/Include" by walking up from the scanned directory so include paths can be
// made relative to it ("Components/Rendering/Camera.h"). For a module dir
// (Modules/HeightFog/Include/Components) that check fails; the fallback returns the parent of
// the nearest "Components" dir, which is that module's Include root.
fs::path FindIncludeRoot(const fs::path& scanDir)
{
    const fs::path full = FullPath(scanDir);
    for (fs::path dir = full; !dir.empty(); dir = dir.parent_path())
    {
        const fs::path parent = dir.parent_path();
        if (EqualsIgnoreCase(Utf8(dir.filename()), "Include") && !parent.empty() && parent != dir &&
            EqualsIgnoreCase(Utf8(parent.filename()), "Engine"))
            return dir;
        if (parent == dir)
            break;
    }
    for (fs::path dir = full; !dir.empty(); dir = dir.parent_path())
    {
        const fs::path parent = dir.parent_path();
        if (EqualsIgnoreCase(Utf8(dir.filename()), "Components") && !parent.empty() && parent != dir)
            return parent;
        if (parent == dir)
            break;
    }
    return full;
}

std::string ToIncludePath(const fs::path& header, const fs::path& includeRoot)
{
    return Utf8(FullPath(header).lexically_relative(includeRoot));
}

// True if every std:: token in the type is a known POD fixed-width / byte / size alias; a
// type with "std::" but no identifier after it has no such token and does not qualify.
bool IsPodStdAlias(const std::string& type)
{
    std::size_t tokens = 0;
    std::size_t pos = type.find("std::");
    while (pos != std::string::npos)
    {
        std::size_t end = pos + 5;
        if (end < type.size() && Lexical::IsIdentifierStart(type[end]))
        {
            const std::size_t start = end;
            while (end < type.size() && Lexical::IsIdentifierChar(type[end]))
                ++end;
            const std::string_view name = std::string_view(type).substr(start, end - start);
            const bool pod = name == "int8_t" || name == "int16_t" || name == "int32_t" || name == "int64_t" ||
                             name == "uint8_t" || name == "uint16_t" || name == "uint32_t" || name == "uint64_t" ||
                             name == "size_t" || name == "ptrdiff_t" || name == "intptr_t" || name == "uintptr_t" ||
                             name == "byte";
            if (!pod)
                return false;
            ++tokens;
        }
        pos = type.find("std::", end);
    }
    return tokens > 0;
}

bool IsAscii(std::string_view text)
{
    return std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

// True for "AssetRef<AssetType::X>", qualified or not: the one templated field type the
// registry classifies (FieldTypeTraits in Components/AssetRef.h). Its argument holds no
// template of its own.
bool IsAssetRefType(std::string_view type)
{
    const std::size_t open = type.find('<');
    if (open == std::string_view::npos || type.back() != '>' || type.find('<', open + 1) != std::string_view::npos)
        return false;
    return ApiKindResolver::NamesQualified(TrimAnyOfView(type.substr(0, open), Lexical::kWhiteSpace), "GameEngine::Components::AssetRef");
}

// Why a struct is no component, and what its author can do. Reason follows "because" in a message.
struct Refusal
{
    std::string Reason;
    std::string Fix;
};

// What `s` has that keeps a component from being reflected, as a Refusal whose Reason follows "it has", or nullopt.
std::optional<Refusal> FindRefusedMember(const ParsedStruct& s)
{
    if (s.HasVirtual)
        return Refusal{"a virtual function", "remove the word `virtual`."};
    if (s.UnexpandedMacro)
        return Refusal{"the word '" + *s.UnexpandedMacro + "' in capitals, which can be a macro that declares fields",
                       "write the fields without the macro, or give the type a name with small letters, or register the component with "
                       "GE_REGISTER_COMPONENT and list the fields that a scene saves."};
    // GE_REGISTER_COMPONENT takes only a struct that is copied as bytes (ECS::Component), also when its list leaves the field out.
    constexpr const char* kPointerFix = "register the component with GE_REGISTER_COMPONENT and leave the field out of its list, or remove "
                                        "the field. A component that no scene saves needs no ECS::ComponentBase.";
    constexpr const char* kReferenceFix = "remove the field, or use an ECS::EntityHandle to refer to an entity. A component is copied as "
                                          "bytes, so it cannot have a reference.";
    constexpr const char* kTemplateFix = "use a type that is copied as bytes, such as `char Text[64]` for a text or `int Items[8]` for a "
                                         "list. For plain data such as std::array, register the component with GE_REGISTER_COMPONENT and "
                                         "leave the field out of its list.";

    for (const FieldDecl& f : s.Fields)
    {
        const std::string& t = f.Type;
        const std::string trimmed(TrimAnyOfView(t, Lexical::kWhiteSpace));
        const std::string field = "the field '" + f.Name + "', which is ";
        // As in ExtractPointerRefMarkers, a '*' in template arguments makes no pointer of the field.
        const std::string_view afterArguments = std::string_view(t).substr(t.rfind('>') + 1);
        if (afterArguments.find('*') != std::string_view::npos)
            return Refusal{field + "a pointer", kPointerFix};
        if (afterArguments.find('&') != std::string_view::npos)
            return Refusal{field + "a reference", kReferenceFix};
        if (t.find('<') != std::string::npos && !IsAssetRefType(trimmed))
            return Refusal{field + "a template", kTemplateFix};
        // std:: is conservative against non-POD containers (std::vector, std::string,
        // std::unique_ptr, ...). Plain fixed-width integer/byte aliases (std::int32_t,
        // std::uint64_t, std::size_t, std::byte) are POD and reflect fine, so allow them.
        if (t.find("std::") != std::string::npos && !IsPodStdAlias(t))
            return Refusal{field + "a type of the standard library", kTemplateFix};
    }
    return std::nullopt;
}

// Read one field's markers: "// @ge-hidden", "// @ge-readonly", a field-level
// "// [DoNotSerialize]" (FieldFlags::Transient), "// @ge-tooltip Text", "// @ge-label Text" and
// "// @ge-range Min [Max]". MarkerAttachment decides which line belongs to which field. A hidden
// field has no inspector row, so its label is ignored with a warning.
ReflectedField ReadField(const std::string& file, const std::vector<std::string>& lines, const FieldDecl& field,
                         const MarkerLines& markers, std::ostream& err)
{
    ReflectedField result;
    result.Name = field.Name;
    result.Type = field.Type;
    result.ArrayExtent = field.ArrayExtent;
    result.Hidden = MarkerAttachment::FieldMarkerAttached(lines, field.DeclLine, field.EndLine, markers.Hidden);
    result.ReadOnly = MarkerAttachment::FieldMarkerAttached(lines, field.DeclLine, field.EndLine, markers.ReadOnly);
    result.Transient = MarkerAttachment::FieldMarkerAttached(lines, field.DeclLine, field.EndLine, markers.DoNotSerialize);
    result.Tooltip = MarkerAttachment::NonBlank(MarkerAttachment::FieldValueMarkerAttached(lines, field.DeclLine, field.EndLine, markers.Tooltips));
    result.Label = MarkerAttachment::NonBlank(MarkerAttachment::FieldValueMarkerAttached(lines, field.DeclLine, field.EndLine, markers.Labels));
    if (result.Label && result.Hidden)
    {
        err << "warning: " << file << ":" << field.DeclLine << ": field '" << field.Name
            << "' is @ge-hidden and has no inspector row, so its @ge-label is ignored. Fix: remove one of the two markers.\n";
        result.Label.reset();
    }
    result.Range = MarkerAttachment::FieldValueMarkerAttached(lines, field.DeclLine, field.EndLine, markers.Ranges);
    result.Line = field.DeclLine;
    return result;
}

// Order includes to mirror the hand-written ComponentReflection.cpp: the canonical leading
// order for the well-known headers, then the remaining ones alphabetically.
std::vector<std::string> OrderIncludes(const FlatSet<std::string>& headers)
{
    constexpr std::string_view kPreferred[] = {
        "Components/Transform.h",
        "Components/Hierarchy.h",
        "Components/Name.h",
        "Components/Animation/AnimatorRef.h",
        "Components/Rendering/Camera.h",
        "Components/Rendering/Light.h",
    };

    std::vector<std::string> ordered;
    for (std::string_view p : kPreferred)
        if (headers.Contains(std::string(p)))
            ordered.emplace_back(p);

    for (const std::string& h : headers)
        if (std::find(ordered.begin(), ordered.end(), h) == ordered.end())
            ordered.push_back(h);

    return ordered;
}

const char* OmissionAdvice(WebOmissionReason reason)
{
    switch (reason)
    {
    case WebOmissionReason::NoReflectedKind:
        return "a struct with no reflected kind. Give it a FieldTypeTraits specialization the scanner knows, or mark "
               "the field // @ge-hidden if a page never reads it.";
    case WebOmissionReason::AmbiguousEnum:
        return "two different enums share this name, so the scanner cannot give the field a name table (the warning "
               "above names their headers). Rename one of the enums.";
    default:
        return "the type is not declared in the scanned component headers, so the scanner cannot resolve its kind. "
               "An enum must be declared in a scanned header or in a header one includes from an include root "
               "(--enum-include-root); a platform-sized integer (long, "
               "size_t) should be a fixed-width type; a struct needs a FieldTypeTraits specialization.";
    }
}

bool WriteOutput(const fs::path& path, const std::string& text, std::ostream& out, std::ostream& err)
{
    const fs::path full = FullPath(path);
    std::error_code ec;
    if (!full.parent_path().empty())
        fs::create_directories(full.parent_path(), ec);
    std::ofstream file(path, std::ios::binary);
    if (!file)
    {
        err << "Failed to write " << Utf8(full) << "\n";
        return false;
    }
    file << text;
    out << "Wrote " << Utf8(full) << "\n";
    return true;
}

// Writes each (path relative to `dir`, text) into `dir` and deletes every other file under it
// whose name ends in `suffix`, so a module or a component header that is gone leaves no
// generated file behind.
bool WriteGeneratedFiles(const fs::path& dir, const FlatMap<std::string, std::string>& files, std::string_view suffix,
                         std::ostream& out, std::ostream& err)
{
    std::error_code ec;
    fs::create_directories(FullPath(dir), ec);
    for (const auto& [name, text] : files)
        if (name.ends_with(suffix) && !WriteOutput(dir / PathFromUtf8(name), text, out, err))
            return false;
    std::vector<fs::path> stale;
    for (fs::recursive_directory_iterator it(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        const std::string name = Utf8(it->path().lexically_relative(dir));
        if (it->is_regular_file(ec) && name.ends_with(suffix) && !files.Contains(name))
            stale.push_back(it->path());
    }
    for (const fs::path& file : stale)
    {
        std::error_code removeError;
        if (!fs::remove(file, removeError))
        {
            err << "Failed to remove " << Utf8(file) << "\n";
            return false;
        }
        out << "Removed " << Utf8(file) << "\n";
    }
    return true;
}

// One field of a component struct: the qualified name of its owner and its type as written.
struct ComponentFieldType
{
    std::string Owner;
    std::string Type;
};

// What a component scan collects from its roots: the reflected components or systems, the
// skipped structs, the headers they come from, and the enums, aliases and struct names the web
// types resolve field types with.
struct ComponentCollection
{
    // Every header of a component scan, in scan order; ReflectedStruct::Source indexes it.
    std::vector<ComponentHeader> Headers;
    std::vector<ReflectedStruct> Reflected;
    std::vector<ReflectedSystem> Systems;
    // Every header in scan order, then the source files of a module that the checks read. A component scan moves the
    // text of a header to Headers.
    std::vector<ModuleFile> ModuleFiles;
    // The files for the dependency file: each one that the scan read and that is not in the list of the build. The build knows
    // the files of the list, and a header of it can be here too.
    FlatSet<fs::path> Inputs;
    std::vector<SkippedStruct> Skipped;
    // A component of a module that is not registered. The scan then writes nothing.
    bool HasErrors = false;
    // The components of a user module that its own GE_REGISTER_ macros register.
    ComponentChecks::MacroRegistrations MacroRegistrations;
    // The components of a user module that have no fields and no // @ge-tag.
    std::vector<ComponentChecks::EmptyComponent> EmptyComponents;
    FlatSet<std::string> HeadersWithComponents;
    FlatSet<std::string> HeadersWithSystems;
    // De-dupe structs reflected from more than one root (by fully-qualified name).
    FlatSet<std::string> SeenQualified;
    std::vector<fs::path> IncludeRoots;
    EnumTable Enums;
    // `using` aliases across all scanned headers, for the web emitters' kind resolution; an
    // alias declared twice with different targets is dropped.
    FlatMap<std::string, std::string> Aliases;
    // Simple names of every struct declared in the scanned headers, in any namespace: a field
    // of such a type with no reflected kind is Unknown in the registry too (WebOmissionReason).
    FlatSet<std::string> KnownStructs;
    FlatSet<std::string> AmbiguousAliases;
    // The types of a user module's headers, and in a system scan the names of the types that another one inherits.
    TypeHierarchy Types;
    FlatSet<std::string> Bases;
    // The fields of every component struct, reflected or skipped: MarkElementStructs finds the
    // reflected structs they hold.
    std::vector<ComponentFieldType> FieldTypes;
};

// Marks each reflected struct that a field of another component struct holds, as one value or
// as an array, as an element: it lives only inside its owner, and no entity adds it on its own.
// A skipped owner counts too. The type is looked up from the owner's scope after its aliases.
void MarkElementStructs(ComponentCollection& collection)
{
    std::vector<std::string> names;
    for (const ReflectedStruct& r : collection.Reflected)
        names.push_back(QualifiedName(r.Namespace, r.Name));
    for (const ComponentFieldType& field : collection.FieldTypes)
    {
        const std::string type = ScopeLookup::FollowAliases(field.Type, collection.Aliases, collection.AmbiguousAliases);
        const std::size_t index = ScopeLookup::LookUp(type, field.Owner, names);
        if (index < names.size())
            collection.Reflected[index].Element = true;
    }
}

// A detected system with its checks. A base of the module's own that is a system gives its hooks and constants to each system
// that inherits it.
ReflectedSystem ReadSystem(const ComponentCollection& module, std::size_t source, const std::string& includePath,
                           const ParsedStruct& s, std::string_view systemBase)
{
    ReflectedSystem system;
    system.Name = s.Name;
    system.Namespace = s.Namespace;
    system.Header = includePath;
    system.File = module.ModuleFiles[source].Path;
    system.Line = s.DeclLine;
    system.IsABase = module.Bases.Contains(QualifiedName(s.Namespace, s.Name));

    const std::vector<SystemChecks::SystemPart> parts =
        SystemChecks::FindParts(module.ModuleFiles, source, s, module.Types, systemBase);
    for (const SystemChecks::SystemPart& part : parts)
        SystemChecks::AddChecks(module.ModuleFiles[part.File], part, system);
    SystemChecks::AddForEachChecks(module.ModuleFiles, parts, module.Types, system);
    if (system.IsABase)
        std::erase_if(system.Constants, [](const NamedConstant& constant) { return constant.Check->IsFineInABase; });
    return system;
}

// Which files under the roots belong to the module's build.
struct BuildFiles
{
    // The paths of a --build-file-list file. Without the list, the build holds every file.
    std::optional<FlatSet<std::string>> List;
    // The value of --skip-folder.
    std::string SkippedFolder;
    // The values of --enum-include-root and --enum-include-root-list.
    std::vector<fs::path> IncludeFolders;

    bool Contain(const fs::path& file, const fs::path& fullRoot) const
    {
        return !List || List->Contains(ToIncludePath(file, fullRoot));
    }
};

// Adds the source files under each root to the module's files: the checks look there for a type that no scan
// registers and for a call of a function. A translation unit that the build does not compile is no part of the module.
void ReadSourceFiles(const std::vector<fs::path>& inDirs, const BuildFiles& buildFiles, std::vector<ModuleFile>& files)
{
    for (const fs::path& inDir : inDirs)
    {
        const fs::path fullRoot = FullPath(inDir);
        for (const fs::path& source : ListFiles(inDir, IsCppSource, buildFiles.SkippedFolder))
        {
            const bool isInBuild = buildFiles.Contain(source, fullRoot);
            std::string raw;
            if ((isInBuild || !IsTranslationUnit(Utf8(source.extension()))) && ReadText(source, raw))
                files.push_back(ModuleFile{Utf8(source), false, CommentStripper::Strip(raw), {}, isInBuild});
        }
    }
}

// What a header's ModuleFile does not hold: the include path that the generated unit names, the raw lines, and the markers
// in them (the comment stripper removes the markers from the text).
struct HeaderLines
{
    std::string IncludePath;
    std::vector<std::string> Lines;
    MarkerLines Markers;
    std::vector<SourceWarning> MarkerWarnings;
};

// Reads every header under each root into result.ModuleFiles, and its lines into `headers` at the same index. False, with
// the error written, when a root is not a directory.
bool ReadHeaders(const std::vector<fs::path>& inDirs, bool isUserModule, const BuildFiles& buildFiles,
                 ComponentCollection& result, std::vector<HeaderLines>& headers, std::ostream& err)
{
    for (const fs::path& inDir : inDirs)
    {
        std::error_code ec;
        if (!fs::is_directory(inDir, ec))
        {
            err << "Input directory does not exist: " << Utf8(inDir) << "\n";
            return false;
        }

        // Engine mode resolves includes relative to Engine/Include (yielding
        // "Components/Transform.h"). User (--detect-base) mode has only the scanned SourceDir
        // on the generated DLL's include path, so emit includes relative to it ("Foo.h",
        // "Combat/Foo.h") — FindIncludeRoot's Engine/Components heuristic would otherwise pick
        // the parent of a SourceDir named "Components".
        const fs::path fullRoot = FullPath(inDir);
        const fs::path includeRoot = isUserModule ? fullRoot : FindIncludeRoot(inDir);
        result.IncludeRoots.push_back(includeRoot);

        for (const fs::path& path : ListFiles(inDir, IsHeaderExtension, buildFiles.SkippedFolder))
        {
            std::string raw;
            if (!ReadText(path, raw))
            {
                err << "Failed to read " << Utf8(path) << ": cannot open the file\n";
                continue;
            }
            ModuleFile& file = result.ModuleFiles.emplace_back(
                ModuleFile{Utf8(path), true, CommentStripper::Strip(raw), {}, buildFiles.Contain(path, fullRoot)});
            file.Structs = StructParser::Parse(file.Source.Text, file.Source.Warnings);
            HeaderLines& header = headers.emplace_back(HeaderLines{ToIncludePath(path, includeRoot), SplitLines(raw), {}, {}});
            header.Markers = MarkerScanner::Scan(header.Lines, header.MarkerWarnings);
        }
    }
    return true;
}

// Collects the enums, for the name tables of enum fields, and the `using` aliases. The first declaration of an enum
// wins, and one that differs from it makes the simple name ambiguous.
void CollectEnumsAndAliases(const ModuleFile& file, const HeaderLines& header, ComponentCollection& result)
{
    for (EnumDecl& ed : EnumScanner::Scan(file.Source.Text))
    {
        MarkerAttachment::ReadEnumLabels(ed, header.Lines, header.Markers.Labels);
        if (const EnumDecl* existing = result.Enums.ByName.Find(ed.Name))
        {
            if (!SameMembers(*existing, ed))
                result.Enums.Ambiguous.Insert(ed.Name);
        }
        else
        {
            result.Enums.ByName.GetOrInsert(ed.Name) = std::move(ed);
        }
    }

    for (const TypeAlias& alias : TypeAliasScanner::Scan(file.Source.Text))
    {
        const std::string* existing = result.Aliases.Find(alias.Name);
        if (existing != nullptr && *existing != alias.Target)
            result.AmbiguousAliases.Insert(alias.Name);
        result.Aliases.InsertOrAssign(alias.Name, alias.Target);
    }
}

// Collects the structs that inherit SystemBase (global systems) or EntitySystem<Self> (per-entity systems: the CRTP base
// derives SystemBase), also through a base of the module's own. Both register identically: the UserSystemAdapter<T> of a system
// calls the hooks of T, which a per-entity system inherits from EntitySystem.
void CollectSystems(std::size_t source, const std::string& includePath, std::string_view systemBase, ComponentCollection& result)
{
    for (const ParsedStruct& s : result.ModuleFiles[source].Structs)
    {
        if (!SystemChecks::IsSystem(result.Types.Of(s.Bases, s.Namespace), systemBase))
            continue;
        if (!result.SeenQualified.Insert(QualifiedName(s.Namespace, s.Name)))
            continue; // already seen from an earlier root
        result.Systems.push_back(ReadSystem(result, source, includePath, s, systemBase));
        result.HeadersWithSystems.Insert(includePath);
    }
}

// The struct that declares the fields of a component: the component, or a base of the module's own. Source is the index of
// its header.
struct FieldsOwner
{
    ParsedStruct Struct;
    std::string CppName;
    std::size_t Source = 0;
};

// The structs of the module that a component inherits.
std::vector<FieldsOwner> OwnBases(const Ancestry& ancestry, const std::vector<ModuleFile>& files)
{
    std::vector<FieldsOwner> bases;
    for (const ModuleType* type : ancestry.OwnTypes)
        if (std::optional<ParsedStruct> parsed = StructParser::ParseType(files[type->File].Source.Text, type->Offset))
            bases.push_back(FieldsOwner{std::move(*parsed), type->CppName, type->File});
    return bases;
}

// Why the scan leaves the component out, or nullopt.
std::optional<Refusal> EvaluateSkip(const ParsedStruct& s, const std::vector<FieldsOwner>& bases)
{
    // Only ASCII names are reflected: the generated registration code (which MSVC reads in the
    // system code page unless built with /utf-8), the scene files' type keys and the web types
    // are not verified to carry any other.
    if (!IsAscii(s.Name))
        return Refusal{"its name is not ASCII", "rename it with ASCII letters, digits and underscores."};
    if (const std::optional<Refusal> member = FindRefusedMember(s))
        return Refusal{"it has " + member->Reason, member->Fix};
    for (const FieldsOwner& base : bases)
        if (const std::optional<Refusal> member = FindRefusedMember(base.Struct))
            return Refusal{"its base '" + base.CppName + "' has " + member->Reason, member->Fix};
    return std::nullopt;
}

// Reports a component of a module that EvaluateSkip refuses. No scene would save it, so the build stops.
void ReportRefusedComponent(const ModuleFile& file, const ParsedStruct& s, const Refusal& refusal, std::ostream& err)
{
    err << "error: " << file.Path << ":" << s.DeclLine << ": the component '" << QualifiedName(s.Namespace, s.Name)
        << "' is not registered, because " << refusal.Reason << ". Fix: " << refusal.Fix << "\n";
}

// Reports each field of `component` that holds an address and has no // [DoNotSerialize]: a save and a page would leave
// it out without a word. True when it wrote a message.
bool ReportSavedAddresses(const std::string& file, const ReflectedStruct& component, std::ostream& err)
{
    bool found = false;
    for (const ReflectedField& field : component.Fields)
    {
        if (field.Transient || !ApiKindResolver::NamesQualified(TrimAnyOfView(field.Type, Lexical::kWhiteSpace),
                                                                "GameEngine::Memory::ProcessLifetimeText"))
            continue;
        found = true;
        err << "error: " << file << ":" << field.Line << ": the field '" << field.Name << "' of the component '"
            << QualifiedName(component.Namespace, component.Name)
            << "' is an address that only this run of the engine can read, so no scene saves it. Fix: write // [DoNotSerialize] "
               "above the field, or use a type that a scene saves, such as `char Text[64]`.\n";
    }
    return found;
}

// Reports a component whose fields are in more than one struct. The engine takes no such component (ECS::Component asks for
// the standard layout), so its registration would not compile.
void ReportFieldsInTwoStructs(const ModuleFile& file, const ParsedStruct& s, const std::vector<FieldsOwner>& owners, std::ostream& err)
{
    std::vector<std::string> names;
    for (const FieldsOwner& owner : owners)
        names.push_back("'" + owner.CppName + "'");
    err << "warning: " << file.Path << ":" << s.DeclLine << ": the component '" << QualifiedName(s.Namespace, s.Name)
        << "' is not registered, because " << Join(names, ", ", " and ")
        << " each have fields, and a component has all its fields in one struct. Fix: move the fields to one of them, or make the "
           "base a field of the component.\n";
}

// Reports a component with a base clause that no type with the standard layout has. True when it wrote a message.
bool ReportBasesWithoutStandardLayout(const ModuleFile& file, const ParsedStruct& s, const std::vector<FieldsOwner>& bases,
                                      const TypeHierarchy& types, std::string_view baseName, std::ostream& err)
{
    std::string reason;
    std::string fix;
    const auto isVirtual = [](const FieldsOwner& owner) { return Lexical::ContainsWord(owner.Struct.Bases, "virtual"); };
    if (const auto base = std::find_if(bases.begin(), bases.end(), isVirtual);
        base != bases.end() || Lexical::ContainsWord(s.Bases, "virtual"))
    {
        reason = base == bases.end() ? "it has a virtual base" : "its base '" + base->CppName + "' has a virtual base";
        fix = "remove the word `virtual`";
    }
    else if (types.CountOf(baseName, s.Bases, s.Namespace) > 1)
    {
        reason = "it inherits ECS::" + std::string(baseName) + " more than once";
        fix = "keep one of the bases, and make the other one a field of the component";
    }
    else
    {
        return false;
    }
    err << "warning: " << file.Path << ":" << s.DeclLine << ": the component '" << QualifiedName(s.Namespace, s.Name)
        << "' is not registered, because " << reason << ", and the engine cannot read the fields of such a struct. Fix: " << fix
        << ".\n";
    return true;
}

// The lines of the members of a component and of its bases that the scanner cannot read.
std::vector<SourcePlace> PlacesOfUnreadMembers(const std::vector<ModuleFile>& files, std::size_t source, const ParsedStruct& s,
                                               const std::vector<FieldsOwner>& bases)
{
    std::vector<SourcePlace> places;
    for (const int line : s.UnreadMembers)
        places.push_back(SourcePlace{files[source].Path, line});
    for (const FieldsOwner& base : bases)
        for (const int line : base.Struct.UnreadMembers)
            places.push_back(SourcePlace{files[base.Source].Path, line});
    return places;
}

// A component with its fields and the markers of both. The struct markers are on the component itself.
ReflectedStruct ReadComponent(const std::vector<ModuleFile>& files, const std::vector<HeaderLines>& headers, std::size_t source,
                              const ParsedStruct& s, const FieldsOwner& owner, std::ostream& err)
{
    const HeaderLines& header = headers[source];
    const std::vector<std::string>& lines = header.Lines;
    const MarkerLines& markers = header.Markers;
    ReflectedStruct r;
    r.Name = s.Name;
    r.Namespace = s.Namespace;
    r.Header = header.IncludePath;
    r.NoAdd = MarkerAttachment::StructMarkerAttached(lines, s.DeclLine, markers.NoAdd);
    r.DoNotSerialize = MarkerAttachment::StructMarkerAttached(lines, s.DeclLine, markers.DoNotSerialize);
    r.EditorOnly = MarkerAttachment::StructMarkerAttached(lines, s.DeclLine, markers.EditorOnly);
    const std::optional<int> internalLine = MarkerAttachment::StructMarkerLine(lines, s.DeclLine, markers.EngineInternal);
    const std::optional<int> readOnlyLine = MarkerAttachment::StructMarkerLine(lines, s.DeclLine, markers.ReadOnly);
    r.EngineInternal = internalLine.has_value();
    r.ReadOnly = readOnlyLine.has_value();
    if (const std::optional<int> writerLine = internalLine ? internalLine : readOnlyLine)
    {
        const std::string* writer = markers.Writers.Find(*writerLine);
        if (!writer)
            throw std::out_of_range("the marker scan holds no writer for " + header.IncludePath + ":" + std::to_string(*writerLine));
        r.Writer = *writer;
    }
    r.Source = source;
    r.Line = s.DeclLine;
    r.FieldsOwner = owner.CppName;
    r.FieldsSource = owner.Source;
    for (const FieldDecl& f : owner.Struct.Fields)
        r.Fields.push_back(ReadField(files[owner.Source].Path, headers[owner.Source].Lines, f, headers[owner.Source].Markers, err));
    return r;
}

// Collects the components: in engine mode the structs declared directly in GameEngine::Components, in user mode the
// structs that inherit `detectBase`, in any namespace, also through a base of the module's own.
void CollectComponents(const std::vector<HeaderLines>& headers, std::size_t source, const std::optional<std::string>& detectBase,
                       ComponentCollection& result, std::ostream& err)
{
    const ModuleFile& file = result.ModuleFiles[source];
    const HeaderLines& header = headers[source];
    for (const ParsedStruct& s : file.Structs)
    {
        const Ancestry ancestry = result.Types.Of(s.Bases, s.Namespace);
        const bool isComponent = detectBase ? ancestry.Has(*detectBase) : s.Namespace == kComponentNamespace;
        if (!isComponent)
        {
            if (detectBase)
                ComponentChecks::ReportMarkerOffAComponent(file, header.Lines, s, header.Markers, ancestry, *detectBase, err);
            continue;
        }

        const std::string name = QualifiedName(s.Namespace, s.Name);
        const std::vector<FieldsOwner> bases = OwnBases(ancestry, result.ModuleFiles);
        std::vector<FieldsOwner> owners = bases;
        owners.insert(owners.begin(), FieldsOwner{s, name, source});
        std::erase_if(owners, [](const FieldsOwner& owner) { return owner.Struct.Fields.empty(); });
        for (const FieldsOwner& owner : owners)
            for (const FieldDecl& f : owner.Struct.Fields)
                result.FieldTypes.push_back(ComponentFieldType{owner.CppName, f.Type});

        if (detectBase && ReportBasesWithoutStandardLayout(file, s, bases, result.Types, *detectBase, err))
            continue;
        // A second registration would define the reflection of the component twice. The generated unit includes a header with
        // the macro, so the component is registered also when no other file of the build includes that header.
        const ComponentChecks::MacroPlace* macro = ComponentChecks::FindMacro(result.MacroRegistrations, file, name);
        if (macro != nullptr && result.ModuleFiles[macro->File].IsInBuild)
        {
            if (result.ModuleFiles[macro->File].IsHeader)
                result.HeadersWithComponents.Insert(headers[macro->File].IncludePath);
            continue;
        }

        const std::optional<Refusal> refusal = EvaluateSkip(s, bases);
        if (refusal && detectBase)
        {
            ReportRefusedComponent(file, s, *refusal, err);
            result.HasErrors = true;
            continue;
        }
        std::vector<SourcePlace> checkedAt = PlacesOfUnreadMembers(result.ModuleFiles, source, s, bases);
        const bool isEmpty = owners.empty() && checkedAt.empty() &&
                             !MarkerAttachment::StructMarkerAttached(header.Lines, s.DeclLine, header.Markers.Tag);
        if (isEmpty && detectBase)
        {
            result.EmptyComponents.push_back(ComponentChecks::EmptyComponent{source, name, s.DeclLine});
            continue;
        }
        if (refusal || isEmpty)
        {
            result.Skipped.push_back(SkippedStruct{s.Name, header.IncludePath, refusal ? refusal->Reason : "0 extractable fields"});
            continue;
        }
        if (owners.size() > 1)
        {
            ReportFieldsInTwoStructs(file, s, owners, err);
            continue;
        }

        if (!result.SeenQualified.Insert(name))
            continue; // already reflected from an earlier root
        if (macro != nullptr)
            ComponentChecks::ReportMacroOutsideTheBuild(result.ModuleFiles[macro->File], macro->Line, name, err);
        result.Reflected.push_back(
            ReadComponent(result.ModuleFiles, headers, source, s, owners.empty() ? FieldsOwner{s, name, source} : owners.front(), err));
        if (checkedAt.empty())
            checkedAt.push_back(SourcePlace{file.Path, s.DeclLine});
        result.Reflected.back().CheckedAt = std::move(checkedAt);
        if (ReportSavedAddresses(result.ModuleFiles[result.Reflected.back().FieldsSource].Path, result.Reflected.back(), err))
            result.HasErrors = true;
        result.HeadersWithComponents.Insert(header.IncludePath);
    }
}

// The include folders of the build inside the module, in search order. No header outside the module includes one of its files, so
// the walk need not read the headers of the engine.
std::vector<fs::path> OwnIncludeFolders(const std::vector<fs::path>& moduleRoots, const std::vector<fs::path>& includeFolders)
{
    std::vector<fs::path> own = moduleRoots;
    for (const fs::path& folder : includeFolders)
        if (std::any_of(moduleRoots.begin(), moduleRoots.end(), [&folder](const fs::path& root) {
                return !RelativePathUnderRoot(FullPath(folder), FullPath(root)).empty();
            }))
            own.push_back(folder);
    return own;
}

// Scans every root's headers into `result`: components (engine mode, or inheriting
// `detectBase`) or systems (`systemBase`). False, with the error written, when a root is not a
// directory.
bool CollectModule(const std::vector<fs::path>& inDirs, const std::optional<std::string>& detectBase,
                   const std::optional<std::string>& systemBase, const BuildFiles& buildFiles,
                   ComponentCollection& result, std::ostream& err)
{
    std::vector<HeaderLines> headers;
    if (!ReadHeaders(inDirs, detectBase.has_value(), buildFiles, result, headers, err))
        return false;

    if (detectBase || systemBase)
    {
        result.Types = TypeHierarchy({detectBase ? *detectBase : *systemBase, std::string(kSystemBase),
                                      std::string(kEntitySystemBase)});
        for (std::size_t i = 0; i < headers.size(); ++i)
            result.Types.Add(i, result.ModuleFiles[i].Source.Text);
        ReadSourceFiles(inDirs, buildFiles, result.ModuleFiles);
        for (const ModuleFile& file : result.ModuleFiles)
            if (!file.IsInBuild)
                result.Inputs.Insert(FullPath(PathFromUtf8(file.Path)));
    }
    if (detectBase)
    {
        for (const fs::path& header : ComponentChecks::FindIncludedHeaders(
                 result.ModuleFiles, OwnIncludeFolders(result.IncludeRoots, buildFiles.IncludeFolders)))
            result.Inputs.Insert(header);
        result.MacroRegistrations = ComponentChecks::FindMacroRegistrations(result.ModuleFiles, result.Types);
    }
    if (systemBase)
        result.Bases = FindInheritedTypes(result.Types, result.ModuleFiles);

    for (std::size_t i = 0; i < headers.size(); ++i)
    {
        const ModuleFile& file = result.ModuleFiles[i];
        if (systemBase)
        {
            CollectSystems(i, headers[i].IncludePath, *systemBase, result);
            continue;
        }

        // A module's build runs a component scan and a system scan over the same headers. The component scan
        // reports what both read, so each mistake is reported once.
        ReportWarnings(file.Path, file.Source.Warnings, err);
        if (detectBase)
            ComponentChecks::ReportComponentMacros(file, result.Types, *detectBase, err);
        for (const ParsedStruct& parsed : file.Structs)
            result.KnownStructs.Insert(parsed.Name);
        ReportWarnings(file.Path, headers[i].MarkerWarnings, err);
        CollectEnumsAndAliases(file, headers[i], result);
        CollectComponents(headers, i, detectBase, result, err);
    }
    if (detectBase)
        ComponentChecks::ReportUnregisteredComponents(result.ModuleFiles, result.Types, result.MacroRegistrations,
                                                      result.EmptyComponents, *detectBase, err);
    if (!systemBase)
        for (std::size_t i = 0; i < headers.size(); ++i)
            result.Headers.push_back(ComponentHeader{result.ModuleFiles[i].Path, headers[i].IncludePath, std::move(headers[i].Lines),
                                                     std::move(result.ModuleFiles[i].Source.Text)});
    MarkElementStructs(result);
    return true;
}

// True when the scan resolved no kind for `field` and no scanned struct or ambiguous enum
// explains it: an enum it names may be declared in a header the component header includes.
bool NeedsIncludedEnum(const ComponentCollection& collection, const ReflectedField& field)
{
    const ResolvedKind resolved = FieldKindResolver::Resolve(field, collection.Aliases, collection.Enums);
    return resolved.Kind == FieldKind::Unknown && !collection.KnownStructs.Contains(resolved.TypeName) &&
           !collection.Enums.Ambiguous.Contains(resolved.TypeName);
}

std::vector<UnresolvedFields> FieldsThatNeedAnIncludedEnum(ComponentCollection& collection)
{
    std::vector<UnresolvedFields> unresolved;
    for (ReflectedStruct& component : collection.Reflected)
    {
        std::vector<ReflectedField*> fields;
        for (ReflectedField& field : component.Fields)
            if (NeedsIncludedEnum(collection, field))
                fields.push_back(&field);
        if (!fields.empty())
            unresolved.push_back(UnresolvedFields{&component, std::move(fields)});
    }
    return unresolved;
}

// Reads the paths of the file `file`, the value of `option`, one on each line. False, with the error written, when the file
// cannot be read.
bool ReadPathList(std::string_view option, const std::string& file, std::vector<std::string>& paths, std::ostream& err)
{
    std::string text;
    if (!ReadText(PathFromUtf8(file), text))
    {
        err << "Cannot read the " << option << " file " << file << "\n";
        return false;
    }
    paths = SplitLines(text);
    std::erase(paths, std::string());
    return true;
}

// A path as a make-style dependency file writes it: absolute, forward slashes, and the characters that
// have a meaning in such a file (a space, a number sign, a dollar sign) escaped.
std::string DependencyPath(const fs::path& file)
{
    std::string text;
    for (char c : Utf8(FullPath(file)))
    {
        if (c == ' ' || c == '#')
            text += '\\';
        else if (c == '$')
            text += '$';
        text += c;
    }
    return text;
}

// A make-style dependency file for the build: `output` depends on every file in `inputs`, so
// an edit of a file that the scan read, and that the build does not know, re-runs the scan.
bool WriteDependencyFile(const fs::path& path, const fs::path& output, const FlatSet<fs::path>& inputs,
                         std::ostream& out, std::ostream& err)
{
    std::string text = DependencyPath(output) + ":";
    for (const fs::path& input : inputs)
        text += " " + DependencyPath(input);
    return WriteOutput(path, text + "\n", out, err);
}

// Where an --emit-api run writes the bindings generated from the description: the native
// thunks and tables (<Module>.script.gen.h and .cpp) and the C# (<Module>.g.cs). Either may be
// absent.
struct BindingOutputs
{
    std::optional<fs::path> NativeDir;
    std::optional<fs::path> CSharpDir;
};

// The --emit-api mode: scan the module tree's script API headers, report every refusal, and
// write the description only when there is none: one <Module>.json per module into `apiDir`,
// every other .json there deleted, so a removed facade leaves no file behind. With binding
// outputs, a declaration the generators cannot emit is a refusal too, and the bindings are
// written beside the description the same way.
// With component roots, the scan also mirrors their components in C# (ComponentMirror.h): it writes
// component-classes.txt beside the description, the C# mirrors under the C# binding's Components
// directory and the layout pins beside the native bindings, and a component the rules refuse fails
// the scan like a refused declaration.
int RunApiScan(const fs::path& modulesDir, const std::vector<fs::path>& searchDirs, const std::vector<fs::path>& componentDirs,
               const fs::path& apiDir, const BindingOutputs& bindings, bool dryRun, std::ostream& out, std::ostream& err)
{
    std::error_code ec;
    if (!fs::is_directory(modulesDir, ec))
    {
        err << "Module directory does not exist: " << Utf8(modulesDir) << "\n";
        return 2;
    }
    for (const fs::path& searchDir : searchDirs)
    {
        if (!fs::is_directory(searchDir, ec))
        {
            err << "Search directory does not exist: " << Utf8(searchDir) << "\n";
            return 2;
        }
    }
    ApiScanResult result = ApiScanner::Scan(modulesDir, searchDirs);
    if ((bindings.NativeDir || bindings.CSharpDir) && result.Refusals.empty())
        result.Refusals = BindingRules::Unsupported(result.Description);
    ComponentMirrors mirrors;
    if (!componentDirs.empty())
    {
        ComponentCollection components;
        if (!CollectModule(componentDirs, std::nullopt, std::nullopt, {}, components, err))
            return 2;
        for (const std::string& name : components.AmbiguousAliases)
            components.Aliases.Erase(name);
        mirrors = ComponentMirrorResolver::Resolve(components.Headers, components.Reflected, components.Aliases, modulesDir,
                                                   result.Description, result.Refusals);
    }
    for (const ApiRefusal& refusal : result.Refusals)
        err << "error: " << refusal.File << ":" << refusal.Line << ": " << refusal.Problem << ". Fix: " << refusal.Fix << "\n";

    std::size_t functions = 0;
    std::size_t records = 0;
    std::size_t enums = 0;
    std::size_t handles = 0;
    std::size_t events = 0;
    for (const ApiModule& module : result.Description.Modules)
    {
        functions += module.Functions.size();
        records += module.Records.size();
        enums += module.Enums.size();
        handles += module.Handles.size();
        events += module.Events.size();
    }
    out << "ComponentScanner.api modules=" << result.Description.Modules.size() << " functions=" << functions
        << " records=" << records << " enums=" << enums << " handles=" << handles << " events=" << events
        << " refused=" << result.Refusals.size() << "\n";
    if (!componentDirs.empty())
    {
        FlatMap<ComponentClass, std::size_t> classes;
        for (const MirrorStruct& mirror : mirrors.Structs)
            ++classes.GetOrInsert(mirror.Class);
        const std::size_t mirrored = classes.GetOrInsert(ComponentClass::GameData);
        const std::size_t readOnly = classes.GetOrInsert(ComponentClass::EngineOwned);
        const std::size_t element = classes.GetOrInsert(ComponentClass::Element);
        const std::size_t unmirroredElement = classes.GetOrInsert(ComponentClass::UnmirroredElement);
        const std::size_t internal = classes.GetOrInsert(ComponentClass::EngineInternal);
        const std::size_t editor = classes.GetOrInsert(ComponentClass::EditorOnly);
        out << "ComponentScanner.components reflected=" << mirrors.Structs.size() << " mirrored=" << mirrored
            << " readonly=" << readOnly << " element=" << element << " unmirroredelement=" << unmirroredElement
            << " internal=" << internal << " editor=" << editor
            << " enums=" << mirrors.Enums.size() << "\n";
    }
    if (!result.Refusals.empty())
    {
        err << "The script API description cannot be generated; nothing was written.\n";
        return 1;
    }
    if (dryRun)
        return 0;
    FlatMap<std::string, std::string> description;
    FlatMap<std::string, std::string> native;
    FlatMap<std::string, std::string> csharp;
    const BindingRules::Index index = BindingRules::BuildIndex(result.Description);
    for (const ApiModule& module : result.Description.Modules)
    {
        description.InsertOrAssign(module.Name + ".json", ApiJsonEmitter::EmitModule(module));
        if (bindings.NativeDir)
        {
            const std::string stem = BindingRules::NativeFileStem(module);
            native.InsertOrAssign(stem + ".h", NativeBindingEmitter::EmitHeader(module, index));
            native.InsertOrAssign(stem + ".cpp", NativeBindingEmitter::EmitSource(module, index));
        }
        if (bindings.CSharpDir)
            csharp.InsertOrAssign(BindingRules::CSharpFile(module), CSharpBindingEmitter::Emit(module, index));
    }
    if (!componentDirs.empty() && bindings.CSharpDir)
        for (auto& [name, text] : ComponentMirrorCSharpEmitter::Emit(mirrors))
            csharp.InsertOrAssign(std::string(kComponentCSharpDir) + "/" + name, std::move(text));
    if (!WriteGeneratedFiles(apiDir, description, ".json", out, err))
        return 1;
    if (!componentDirs.empty() && !WriteOutput(apiDir / kComponentClassesFile, ComponentClassesText(mirrors), out, err))
        return 1;
    if (bindings.NativeDir && (!WriteGeneratedFiles(*bindings.NativeDir, native, ".script.gen.h", out, err) ||
                               !WriteGeneratedFiles(*bindings.NativeDir, native, ".script.gen.cpp", out, err)))
        return 1;
    if (!componentDirs.empty() && bindings.NativeDir &&
        !WriteOutput(*bindings.NativeDir / kComponentLayoutFile, ComponentMirrorLayoutEmitter::Emit(mirrors), out, err))
        return 1;
    if (bindings.CSharpDir && !WriteGeneratedFiles(*bindings.CSharpDir, csharp, ".g.cs", out, err))
        return 1;
    return 0;
}

} // namespace

int Run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
{
    std::vector<fs::path> inDirs;
    std::optional<fs::path> outFile;
    std::optional<fs::path> dtsFile;
    std::optional<fs::path> jsonFile;
    std::optional<fs::path> apiModulesDir;
    std::vector<fs::path> apiSearchDirs;
    std::optional<fs::path> depFile;
    BuildFiles buildFiles;
    std::vector<fs::path> apiComponentDirs;
    std::optional<fs::path> apiDir;
    BindingOutputs bindingOutputs;
    bool dryRun = false;
    // When set, a struct is a component if it inherits a base with this simple name
    // ("ComponentBase" for `: ECS::ComponentBase`), regardless of namespace. Otherwise
    // detection falls back to the engine rule: structs in GameEngine::Components.
    std::optional<std::string> detectBase;
    // When set ("SystemBase" for `: ECS::SystemBase`), the scanner runs in SYSTEM mode: it
    // detects system structs by that base name and emits a UserSystemRegistration TU instead
    // of component reflection. Mutually exclusive with the component scan (a separate
    // invocation per kind). No field extraction / POD-skip applies — a system isn't a POD.
    std::optional<std::string> systemBase;

    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const std::string& arg = args[i];
        const bool takesValue = arg == "--in" || arg == "--out" || arg == "--emit-dts" || arg == "--emit-json" ||
                                arg == "--detect-base" || arg == "--detect-system-base" || arg == "--api-modules" ||
                                arg == "--api-search" || arg == "--api-components" || arg == "--emit-api" ||
                                arg == "--emit-native" || arg == "--emit-csharp" || arg == "--enum-include-root" ||
                                arg == "--enum-include-root-list" || arg == "--build-file-list" || arg == "--skip-folder" ||
                                arg == "--depfile";
        if (takesValue)
        {
            if (i + 1 >= args.size())
            {
                err << "Missing value for " << arg << "\n";
                return 2;
            }
            const std::string& value = args[++i];
            if (arg == "--in")
                inDirs.push_back(PathFromUtf8(value));
            else if (arg == "--out")
                outFile = PathFromUtf8(value);
            else if (arg == "--emit-dts")
                dtsFile = PathFromUtf8(value);
            else if (arg == "--emit-json")
                jsonFile = PathFromUtf8(value);
            else if (arg == "--detect-base")
                detectBase = value;
            else if (arg == "--api-modules")
                apiModulesDir = PathFromUtf8(value);
            else if (arg == "--api-search")
                apiSearchDirs.push_back(PathFromUtf8(value));
            else if (arg == "--enum-include-root")
                buildFiles.IncludeFolders.push_back(PathFromUtf8(value));
            else if (arg == "--enum-include-root-list")
            {
                std::vector<std::string> folders;
                if (!ReadPathList(arg, value, folders, err))
                    return 2;
                for (const std::string& folder : folders)
                    buildFiles.IncludeFolders.push_back(PathFromUtf8(folder));
            }
            else if (arg == "--build-file-list")
            {
                std::vector<std::string> files;
                if (!ReadPathList(arg, value, files, err))
                    return 2;
                buildFiles.List.emplace();
                for (const std::string& file : files)
                    buildFiles.List->Insert(file);
            }
            else if (arg == "--skip-folder")
                buildFiles.SkippedFolder = value;
            else if (arg == "--depfile")
                depFile = PathFromUtf8(value);
            else if (arg == "--api-components")
                apiComponentDirs.push_back(PathFromUtf8(value));
            else if (arg == "--emit-api")
                apiDir = PathFromUtf8(value);
            else if (arg == "--emit-native")
                bindingOutputs.NativeDir = PathFromUtf8(value);
            else if (arg == "--emit-csharp")
                bindingOutputs.CSharpDir = PathFromUtf8(value);
            else
                systemBase = value;
            continue;
        }
        if (arg == "--dry-run")
        {
            dryRun = true;
            continue;
        }
        err << "Unknown argument: " << arg << "\n";
        return 2;
    }

    if (apiDir || apiModulesDir || !apiSearchDirs.empty() || !apiComponentDirs.empty() || bindingOutputs.NativeDir ||
        bindingOutputs.CSharpDir)
    {
        if (!apiDir || !apiModulesDir || !inDirs.empty() || outFile || dtsFile || jsonFile || detectBase || systemBase)
        {
            err << "--emit-api <dir> takes --api-modules <dir> (and --api-search <dir>, --api-components <dir>, --emit-native "
                   "<dir>, --emit-csharp <dir>) and runs alone: the script API scan is its own invocation.\n";
            return 2;
        }
        return RunApiScan(*apiModulesDir, apiSearchDirs, apiComponentDirs, *apiDir, bindingOutputs, dryRun, out, err);
    }

    if (inDirs.empty())
        inDirs.emplace_back("Engine/Include/Components");

    const bool emitWeb = dtsFile || jsonFile;
    if (emitWeb && systemBase)
    {
        err << "--emit-dts and --emit-json describe components; they do not apply with --detect-system-base.\n";
        return 2;
    }

    if (depFile && !outFile)
    {
        err << "--depfile names the dependencies of --out; pass --out with it.\n";
        return 2;
    }

    ComponentCollection collection;
    if (!CollectModule(inDirs, detectBase, systemBase, buildFiles, collection, err))
        return 2;
    ReachedHeaders reachedHeaders;
    if (!systemBase)
    {
        IncludeFolders folders{collection.IncludeRoots, {}};
        folders.Searched.insert(folders.Searched.end(), buildFiles.IncludeFolders.begin(), buildFiles.IncludeFolders.end());
        // A module includes the headers of the engine and of other modules. Their own builds scan them.
        if (detectBase)
            folders.ScannedByOthers = buildFiles.IncludeFolders;
        reachedHeaders = IncludedEnums::Resolve(FieldsThatNeedAnIncludedEnum(collection), collection.Headers, folders,
                                                collection.Enums, err);
    }
    std::vector<ReflectedStruct>& reflected = collection.Reflected;
    std::vector<ReflectedSystem>& systems = collection.Systems;
    std::vector<SkippedStruct>& skipped = collection.Skipped;
    const FlatSet<std::string>& headersWithComponents = collection.HeadersWithComponents;
    const FlatSet<std::string>& headersWithSystems = collection.HeadersWithSystems;
    const std::vector<fs::path>& includeRoots = collection.IncludeRoots;
    const EnumTable& enums = collection.Enums;
    FlatMap<std::string, std::string>& aliases = collection.Aliases;
    const FlatSet<std::string>& knownStructs = collection.KnownStructs;
    const FlatSet<std::string>& ambiguousAliases = collection.AmbiguousAliases;

    if (systemBase && !SystemChecks::Report(collection.ModuleFiles, collection.Types, *systemBase, err))
    {
        err << "The systems have errors; nothing was written.\n";
        return 1;
    }
    if (collection.HasErrors)
    {
        err << "The headers have errors; nothing was written.\n";
        return 1;
    }

    std::string generated;

    if (systemBase)
    {
        // System mode: emit one RegisterSystem line per detected ECS::SystemBase struct.
        generated = ReflectionEmitter::EmitSystemRegistrationCpp(
            systems, std::vector<std::string>(headersWithSystems.begin(), headersWithSystems.end()));

        out << "=== ComponentScanner (system mode) ===\n";
        for (const fs::path& inDir : inDirs)
            out << "Scanned root: " << Utf8(FullPath(inDir)) << "\n";
        out << "Systems     : " << systems.size() << "\n";
        out << "\n";
        out << "--- SYSTEMS ---\n";
        std::vector<const ReflectedSystem*> sortedSystems;
        for (const ReflectedSystem& s : systems)
            sortedSystems.push_back(&s);
        std::stable_sort(sortedSystems.begin(), sortedSystems.end(),
                         [](const ReflectedSystem* a, const ReflectedSystem* b) { return a->Name < b->Name; });
        for (const ReflectedSystem* s : sortedSystems)
            out << "  " << QualifiedName(s->Namespace, s->Name) << " [" << s->Header << "]\n";
        out << "\n";
        out << "ComponentScanner.summary systems=" << systems.size() << "\n";
    }
    else
    {
        generated = ReflectionEmitter::EmitGeneratedCpp(reflected, OrderIncludes(headersWithComponents),
                                                        detectBase.has_value(), enums);

        std::size_t enumFieldCount = 0;
        for (const ReflectedStruct& r : reflected)
            for (const ReflectedField& f : r.Fields)
                if (enums.Of(f))
                    ++enumFieldCount;

        out << "=== ComponentScanner ===\n";
        for (std::size_t i = 0; i < inDirs.size(); ++i)
            out << "Scanned root: " << Utf8(FullPath(inDirs[i]))
                << "  (include root: " << Utf8(includeRoots[i]) << ")\n";
        out << "Reflected   : " << reflected.size() << "\n";
        out << "Skipped     : " << skipped.size() << "\n";
        out << "Enum fields : " << enumFieldCount << " (name-serialized)\n";
        out << "Included    : " << reachedHeaders.Files.size() << " headers, types read from " << reachedHeaders.Parsed << "\n";
        out << "\n";

        out << "--- REFLECTED ---\n";
        std::vector<const ReflectedStruct*> sortedReflected;
        for (const ReflectedStruct& r : reflected)
            sortedReflected.push_back(&r);
        std::stable_sort(sortedReflected.begin(), sortedReflected.end(),
                         [](const ReflectedStruct* a, const ReflectedStruct* b) { return a->Name < b->Name; });
        for (const ReflectedStruct* r : sortedReflected)
        {
            std::vector<std::string_view> flagged;
            for (const ReflectedField& f : r->Fields)
            {
                if (ReflectionEmitter::FieldFlagExpr(f))
                    flagged.push_back(f.Name);
            }
            out << "  " << r->Name << " (" << r->Fields.size() << ")" << (r->NoAdd ? " NO_ADD" : "") << (r->Element ? " ELEMENT" : "")
                << (r->EditorOnly ? " EDITOR_ONLY" : "")
                << (flagged.empty() ? "" : "  [flags: " + Join(flagged, ", ") + "]") << "\n";
        }
        out << "\n";

        out << "--- SKIPPED ---\n";
        std::vector<const SkippedStruct*> sortedSkipped;
        for (const SkippedStruct& sk : skipped)
            sortedSkipped.push_back(&sk);
        std::stable_sort(sortedSkipped.begin(), sortedSkipped.end(),
                         [](const SkippedStruct* a, const SkippedStruct* b) { return a->Name < b->Name; });
        for (const SkippedStruct* sk : sortedSkipped)
            out << "  " << sk->Name << " [" << sk->Header << "] -- " << sk->Reason << "\n";
        out << "\n";

        // Stable, locale-independent summary the native-build pipeline parses to surface scan
        // results on the console (0 reflected, skipped structs, elements).
        std::size_t elementCount = 0;
        for (const ReflectedStruct& r : reflected)
            if (r.Element)
                ++elementCount;
        out << "ComponentScanner.summary reflected=" << reflected.size() << " skipped=" << skipped.size()
            << " elements=" << elementCount << "\n";
    }

    std::string dts;
    std::string json;
    if (emitWeb)
    {
        for (const std::string& name : ambiguousAliases)
            aliases.Erase(name);
        std::vector<std::string> errors;
        const std::optional<WebComponentModel> model = WebComponentModel::Build(reflected, aliases, enums, knownStructs, errors);
        if (!model)
        {
            for (const std::string& error : errors)
                err << "error: " << error << "\n";
            err << "The web types cannot be generated; nothing was written.\n";
            return 1;
        }
        for (const WebOmission& o : model->Omitted)
            err << "warning: " << o.Component << "." << o.Field << " (type '" << o.Type
                << "') is left out of the web types: " << OmissionAdvice(o.Reason) << "\n";
        dts = DtsEmitter::Emit(*model);
        json = JsonEmitter::Emit(*model);
        std::size_t fieldCount = 0;
        for (const WebComponent& c : model->Components)
            fieldCount += c.Fields.size();
        out << "ComponentScanner.web components=" << model->Components.size() << " fields=" << fieldCount
            << " enums=" << model->Enums.size() << " omitted=" << model->Omitted.size() << "\n";
    }

    if (dryRun)
    {
        out << "--- GENERATED (dry-run, not written) ---\n";
        out << generated << "\n";
        return 0;
    }

    if (!outFile)
    {
        err << "No --out specified and not --dry-run; nothing to write.\n";
        return 2;
    }

    if (!WriteOutput(*outFile, generated, out, err))
        return 1;
    if (dtsFile && !WriteOutput(*dtsFile, dts, out, err))
        return 1;
    if (jsonFile && !WriteOutput(*jsonFile, json, out, err))
        return 1;
    for (const fs::path& header : reachedHeaders.Files)
        collection.Inputs.Insert(header);
    if (depFile && !WriteDependencyFile(*depFile, *outFile, collection.Inputs, out, err))
        return 1;
    return 0;
}

} // namespace GameEngine::ComponentScanner
