#pragma once

#include <ostream>
#include <string>
#include <string_view>
#include <vector>

// Scans the C++ ECS component headers and emits the self-registering reflection TU the
// engine compiles (ComponentReflection.gen.cpp), and from the same parse the web library's
// components.d.ts and components.json.
//
// Modes, selected by the command line:
//   engine (default)            structs declared directly in namespace GameEngine::Components
//   --detect-base <Base>        structs inheriting a base named <Base>, in any namespace (user
//                               native scripts; include paths relative to each --in root)
//   --detect-system-base <Base> structs inheriting <Base> or EntitySystem<Self>: emits the
//                               user-system registration TU instead (no field extraction)
//   --emit-api <dir> --api-modules <dir> [--api-search <dir>]...
//                               the script API description of the module tree's
//                               *ScriptApi.h headers (ApiScanner.h), one <Module>.json per
//                               module; its own invocation, exit 1 with every refusal named
//                               when a marked declaration is refused
//     [--emit-native <dir>]     with it, the native bindings of each module
//                               (<Module>.script.gen.h and .cpp, NativeBindingEmitter.h)
//     [--emit-csharp <dir>]     with it, the C# binding of each module (<Module>.g.cs,
//                               CSharpBindingEmitter.h); with either, a declaration the
//                               generators cannot emit is refused (BindingRules.h)
//     [--api-components <dir>]  (repeatable) with it, the C# mirrors of the components of
//                               these roots (ComponentMirror.h): component-classes.txt in the
//                               --emit-api dir, Components/<header>.g.cs under --emit-csharp,
//                               Components.layout.gen.cpp in --emit-native; a component the
//                               mirror rules refuse fails the scan
// Options: --in <dir> (repeatable; include paths are computed relative to each root's
// "Include" dir, and structs already seen from an earlier root are de-duplicated by
// fully-qualified name), --out <file>, --emit-dts <file>, --emit-json <file>, --dry-run,
// --enum-include-root <dir> (repeatable; an include root searched for the headers a component
// header includes, below), --enum-include-root-list <file> (a UTF-8 text file with one such root
// on each line, for a list that is too long for a command line), --depfile <file> (the headers
// read that way, and each file read under the --in roots that is not in the --build-file-list, as a
// make-style dependency file of --out), --build-file-list <file> (a UTF-8 text
// file with one path on each line, relative to the --in root: the translation units of the module's
// build, and any other file), --skip-folder <folder> (relative to the --in root, in any letter case: the
// tests of a package, which no scan reads). No scan reads a folder whose name starts with a dot.
//
// With --detect-base, a GE_REGISTER_ macro in a file of the build registers a component in place of the
// generated unit. A header that is not in the list belongs to the build when a file of the build includes
// it. The build does not compile a macro in any other file. Without the list, the build holds every file
// under the roots.
//
// An enum a reflected field names that no scanned header declares is read from the headers the
// component header includes, followed transitively: beside the including header, then under the
// scan's include roots and each --enum-include-root. Only that enum is taken from those headers: their
// components and systems belong to the build that scans them, and with --detect-base that build
// also reports their marker mistakes.
//
// A struct is skipped, and named in the report, when its fields look non-POD (pointers,
// references, templates other than AssetRef<...>, std:: containers, virtual members) or hide
// behind an unexpanded field-injection macro. With --detect-base such a struct is an error, because
// it inherits the base to be registered. The report ends with a stable summary line
// ("ComponentScanner.summary reflected=N skipped=N elements=N") the native-script build pipeline
// parses, with the lines that start with "warning: ".
//
// The two user modes scan the same module, one after the other in its build, so each mistake belongs to one
// of them: --detect-system-base reports the systems (SystemChecks.h), --detect-base everything else.
namespace GameEngine::ComponentScanner
{

// The command-line entry point: `args` excludes the program name and is UTF-8 text (paths
// included, on every platform). Returns the process exit code (0 success, 1 a declaration has an
// error or an output could not be written, 2 bad usage); the report goes
// to `out`, warnings and errors to `err`.
int Run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

} // namespace GameEngine::ComponentScanner
