#include "ComponentChecks.h"

#include "ApiDraft.h"
#include "FunctionParser.h"
#include "IncludeGraph.h"
#include "Lexical.h"
#include "MarkerAttachment.h"
#include "ReflectedModel.h"
#include "SourceFiles.h"
#include "SystemChecks.h"
#include "UnregisteredType.h"

#include "Types/StringUtils.h"

#include <algorithm>
#include <optional>
#include <utility>

namespace GameEngine::ComponentScanner::ComponentChecks
{
namespace
{

namespace fs = std::filesystem;

constexpr std::string_view kMacroPrefix = "GE_REGISTER_";

// A file system can ignore letter case, so two paths of one file can differ in it.
std::string PathKey(const fs::path& path)
{
    return ToLowerAscii(Utf8(FullPath(path)));
}

// The entry of a type in the set of the registrations. Two source files can each have a type of one name, so the entry of
// such a type holds its file.
std::string RegistrationEntry(const ModuleFile& owner, std::string_view cppName)
{
    return owner.IsHeader ? std::string(cppName) : owner.Path + ":" + std::string(cppName);
}

} // namespace

std::vector<fs::path> FindIncludedHeaders(std::vector<ModuleFile>& files, std::vector<fs::path> includeFolders)
{
    const auto isAsked = [](const ModuleFile& file) {
        return file.IsHeader && !file.IsInBuild && file.Source.Text.find(kMacroPrefix) != std::string::npos;
    };
    if (std::none_of(files.begin(), files.end(), isAsked))
        return {};

    IncludeGraph graph(std::move(includeFolders));
    FlatSet<std::string> included;
    for (const ModuleFile& file : files)
    {
        // The stripped text has no #include line.
        const fs::path path = PathFromUtf8(file.Path);
        std::string raw;
        if (!file.IsInBuild || !ReadText(path, raw))
            continue;
        for (const IncludedHeader* header : graph.Closure(path, SplitLines(raw)))
            included.Insert(PathKey(header->File));
    }
    for (ModuleFile& file : files)
        if (isAsked(file))
            file.IsInBuild = included.Contains(PathKey(PathFromUtf8(file.Path)));

    std::vector<fs::path> read;
    for (const IncludedHeader* header : graph.ReadHeaders())
        read.push_back(header->File);
    return read;
}

MacroRegistrations FindMacroRegistrations(const std::vector<ModuleFile>& files, const TypeHierarchy& types)
{
    MacroRegistrations registrations;
    for (std::size_t i = 0; i < files.size(); ++i)
    {
        const std::string_view text = files[i].Source.Text;
        std::size_t at = text.find(kMacroPrefix);
        if (at == std::string_view::npos || (files[i].IsHeader && !files[i].IsInBuild))
            continue;
        // A source file can name its own types too, and has `using` lines of its own.
        std::optional<TypeHierarchy> withOwnTypes;
        if (!files[i].IsHeader)
            withOwnTypes = types.WithSourceFile(i, text);
        for (; at != std::string_view::npos; at = text.find(kMacroPrefix, at + 1))
        {
            const std::string_view call = text.substr(at, text.find_first_of(",)", at) - at);
            const std::size_t open = call.find('(');
            if (open == std::string_view::npos)
                continue;
            const std::string scope = ScopeName(FunctionParser::ScopeAt(text, at));
            const Ancestry named = (withOwnTypes ? *withOwnTypes : types).Of(call.substr(open + 1), scope);
            const auto type = std::find_if(named.OwnTypes.begin(), named.OwnTypes.end(),
                                           [](const ModuleType* own) { return !own->IsAlias; });
            if (type == named.OwnTypes.end())
                continue;
            const std::string entry = RegistrationEntry(files[(*type)->File], (*type)->CppName);
            const MacroPlace* found = registrations.Find(entry);
            if (found == nullptr || !files[found->File].IsInBuild)
                registrations.InsertOrAssign(entry, MacroPlace{i, Lexical::LineNumberAt(text, at)});
        }
    }
    return registrations;
}

const MacroPlace* FindMacro(const MacroRegistrations& registrations, const ModuleFile& owner, std::string_view cppName)
{
    return registrations.Find(RegistrationEntry(owner, cppName));
}

void ReportMacroOutsideTheBuild(const ModuleFile& file, int line, std::string_view cppName, std::ostream& err)
{
    err << "warning: " << file.Path << ":" << line << ": this line registers the component '" << cppName
        << "' a second time when a file includes this one, because the build looks for a GE_REGISTER_ line only in a header and in a "
           "`.cpp` file. Fix: move the line to one of them, or delete it.\n";
}

void ReportComponentMacros(const ModuleFile& file, const TypeHierarchy& types, std::string_view baseName, std::ostream& err)
{
    for (const MacroDefinition& macro : file.Source.Macros)
    {
        std::vector<SourceWarning> warnings;
        const std::vector<ParsedStruct> structs = StructParser::Parse(macro.Body, warnings);
        if (std::none_of(structs.begin(), structs.end(),
                         [&types, baseName](const ParsedStruct& s) { return types.Of(s.Bases, s.Namespace).Has(baseName); }))
            continue;
        err << "warning: " << file.Path << ":" << macro.Line << ": macro '" << macro.Name
            << "' declares a struct inheriting " << baseName
            << ", and the scanner does not expand macros, so it registers no component the macro declares; declare "
               "the struct directly in the header, or register it with GE_REGISTER_COMPONENT.\n";
    }
}

void ReportUnregisteredComponents(const std::vector<ModuleFile>& files, const TypeHierarchy& types,
                                  const MacroRegistrations& registrations, const std::vector<EmptyComponent>& emptyComponents,
                                  std::string_view baseName, std::ostream& err)
{
    bool hasUnregistered = !emptyComponents.empty();
    std::vector<std::vector<UnregisteredType>> unregistered;
    for (std::size_t i = 0; i < files.size(); ++i)
    {
        unregistered.push_back(FindUnregisteredTypes(files[i], i, types, {baseName}, "component"));
        hasUnregistered = hasUnregistered || !unregistered.back().empty();
    }
    if (!hasUnregistered)
        return;

    const FlatSet<std::string> bases = FindInheritedTypes(types, files);
    for (const EmptyComponent& component : emptyComponents)
        if (!bases.Contains(component.CppName) && FindMacro(registrations, files[component.File], component.CppName) == nullptr)
            err << "warning: " << files[component.File].Path << ":" << component.Line << ": the struct '" << component.CppName
                << "' has no fields and no `// @ge-tag` line, so the editor cannot add it and a scene does not save it. Add the "
                   "line above the struct, with `// @ge-no-add` when only code adds it.\n";

    for (std::size_t i = 0; i < files.size(); ++i)
    {
        const bool isHeader = files[i].IsHeader;
        for (const UnregisteredType& type : unregistered[i])
        {
            const bool isLocal = type.InUnnamedNamespace && !isHeader;
            if (isLocal || bases.Contains(type.CppName) || FindMacro(registrations, files[i], type.CppName) != nullptr)
                continue;
            err << "warning: " << files[i].Path << ":" << type.Line << ": the component '" << type.CppName
                << "' is not registered, because " << type.Reason << ". Fix: " << type.Fix << ", or register it "
                << (isHeader ? "" : "in this file ") << "with GE_REGISTER_COMPONENT.\n";
        }
    }
}

void ReportMarkerOffAComponent(const ModuleFile& file, const std::vector<std::string>& lines, const ParsedStruct& s,
                               const MarkerLines& markers, const Ancestry& ancestry, std::string_view baseName, std::ostream& err)
{
    int line = s.DeclLine;
    std::optional<std::string_view> marker = MarkerAttachment::FieldValueMarkerAttached(lines, s.DeclLine, s.DeclLine, markers.FirstWord);
    for (std::size_t i = 0; i < s.Fields.size() && !marker; ++i)
    {
        line = s.Fields[i].DeclLine;
        marker = MarkerAttachment::FieldValueMarkerAttached(lines, line, s.Fields[i].EndLine, markers.FirstWord);
    }
    if (!marker)
        return;
    err << "warning: " << file.Path << ":" << line << ": '" << *marker << "' has no effect on ";
    const std::string name = QualifiedName(s.Namespace, s.Name);
    if (SystemChecks::IsSystem(ancestry, kSystemBase))
        err << "the system '" << name << "', which is not a component. Fix: move the state to a struct that inherits ECS::" << baseName;
    else
        err << "'" << name << "', which does not inherit ECS::" << baseName << ". Fix: make it inherit ECS::" << baseName
            << " and delete its GE_REGISTER_COMPONENT line if it has one";
    err << ", or delete the marker.\n";
}

} // namespace GameEngine::ComponentScanner::ComponentChecks
