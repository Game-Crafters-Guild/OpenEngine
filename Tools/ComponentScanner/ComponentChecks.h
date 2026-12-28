#pragma once

#include "MarkerScanner.h"
#include "StructParser.h"
#include "TypeHierarchy.h"

#include "Types/FlatMap.h"

#include <cstddef>
#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

struct ModuleFile;

// The mistakes in user components that compile and then do nothing: a component that the scanner cannot register, and a
// marker that no component reads. Each check writes one "warning: <file>:<line>: ..." with the fix to `err`. `types` holds
// the types of the module's headers, and `baseName` is the base that marks a component ("ComponentBase").
namespace ComponentChecks
{

// Reports each macro of `file` that declares a component. The scanner does not expand macros, so nothing registers it.
void ReportComponentMacros(const ModuleFile& file, const TypeHierarchy& types, std::string_view baseName, std::ostream& err);

// A struct of a header that inherits the component base and has no fields and no // @ge-tag. File is the index of the header.
struct EmptyComponent
{
    std::size_t File = 0;
    std::string CppName;
    int Line = -1;
};

// The place of a GE_REGISTER_ macro: the index of its file and its 1-based line.
struct MacroPlace
{
    std::size_t File = 0;
    int Line = -1;
};

// The components that the GE_REGISTER_ macros of a module name. FindMacro reads the entries.
using MacroRegistrations = FlatMap<std::string, MacroPlace>;

// Sets IsInBuild for each header of `files` that has a macro and that a file of the build includes, also through other headers.
// The list of the files of the build has no header of a folder that the build leaves out, but a file of the build can include
// one. `includeFolders` are the include folders inside the module, in the order of the compiler. Returns each header that the
// search read, because an edit of one can change the result.
std::vector<std::filesystem::path> FindIncludedHeaders(std::vector<ModuleFile>& files,
                                                       std::vector<std::filesystem::path> includeFolders);

// Finds the macros in `files`, the headers and the source files of the module. A macro names the type that C++ finds from its
// line. A macro in a file of the build goes before one in another file, and one in a header outside the build has no effect.
MacroRegistrations FindMacroRegistrations(const std::vector<ModuleFile>& files, const TypeHierarchy& types);

// The macro that names the type `cppName` of the file `owner`, or null.
const MacroPlace* FindMacro(const MacroRegistrations& registrations, const ModuleFile& owner, std::string_view cppName);

// Reports the macro on `line` of `file`, which is not in the list of the files of the build, for the component `cppName` that
// the scan registers.
void ReportMacroOutsideTheBuild(const ModuleFile& file, int line, std::string_view cppName, std::ostream& err);

// Reports each component of `files` that neither the scan nor a macro in `registrations` registers. A template, a base of
// another type, and a type that only one source file or one function can name are no mistakes.
void ReportUnregisteredComponents(const std::vector<ModuleFile>& files, const TypeHierarchy& types,
                                  const MacroRegistrations& registrations, const std::vector<EmptyComponent>& emptyComponents,
                                  std::string_view baseName, std::ostream& err);

// Reports the first component marker on `s` or on one of its fields, where `s` is not a component: only the scan of a
// component reads markers.
void ReportMarkerOffAComponent(const ModuleFile& file, const std::vector<std::string>& lines, const ParsedStruct& s,
                               const MarkerLines& markers, const Ancestry& ancestry, std::string_view baseName, std::ostream& err);

} // namespace ComponentChecks

} // namespace GameEngine::ComponentScanner
