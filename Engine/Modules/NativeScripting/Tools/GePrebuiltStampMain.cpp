// GePrebuiltStamp — engine-build helper for staging prebuilt engine-package
// module binaries (PrebuiltModuleBinaries.h layout). The first two modes write
// their single-line result to <outfile> (a file, not stdout, so Logger output
// can never contaminate the value a CMake script reads back):
//
//   GePrebuiltStamp platformdir <outfile>
//       The prebuilt platform dir name for THIS build's toolchain, e.g.
//       "windows-x64-1a2b3c4d". This binary compiles with the same global
//       flags as the engine, so its HostToolchainFingerprint matches the
//       editor that will probe the staged dir.
//
//   GePrebuiltStamp modulefile <moduleName> <outfile>
//       The file name the loader probes for <moduleName> in that dir, e.g.
//       "Eztree.dylib" (PrebuiltModuleFileName). The build stages its MODULE
//       library output under this name whatever the toolchain called it.

//
//   GePrebuiltStamp fits <prebuiltRoot> <moduleName> <runtime|editor> <defines>
//       Exit code 0 when this engine and its editor load <moduleName> from
//       <prebuiltRoot>, 1 with the reason when not. <defines>: the module's
//       GE_PACKAGE_... definitions, comma-separated.

#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/PrebuiltModuleBinaries.h"
#include "NativeScripting/ToolchainFingerprint.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <EngineInterface.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{

int WriteResult(const char* outfile, const std::string& value)
{
    std::ofstream out(outfile, std::ios::trunc);
    if (!out)
    {
        std::fprintf(stderr, "GePrebuiltStamp: cannot write '%s'\n", outfile);
        return 1;
    }
    out << value << '\n';
    return out ? 0 : 1;
}

int CheckThatModuleFits(const char* prebuiltRoot, const char* moduleName, std::string_view kind, std::string_view defines)
{
    using namespace GameEngine;

    std::vector<std::string> definitions;
    for (const std::string_view define : Split(defines, ','))
        if (!define.empty())
            definitions.emplace_back(define);
    // A runtime module must also load in a Player, which has no editor.
    const GE_ModuleMark host = NativeScripting::HostModuleMark(kind == "editor" ? GE_EDITOR_INTERFACE : 0u);
    const NativeScripting::PrebuiltModuleLookup lookup =
        NativeScripting::FindPrebuiltModule(PathFromUtf8(prebuiltRoot), host, moduleName, &definitions);
    if (!lookup.Dll.empty())
        return 0;
    std::fprintf(stderr, "GePrebuiltStamp: '%s' in '%s' does not fit this engine: %s\n", moduleName, prebuiltRoot,
                 lookup.Reason.c_str());
    return 1;
}

} // namespace

int main(int argc, char** argv)
{
    using namespace GameEngine::NativeScripting;

    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "platformdir" && argc == 3)
        return WriteResult(argv[2], PrebuiltPlatformDirName(HostToolchainFingerprint()));

    if (mode == "modulefile" && argc == 4)
        return WriteResult(argv[3], PrebuiltModuleFileName(argv[2]));

    if (mode == "fits" && argc == 6)
        return CheckThatModuleFits(argv[2], argv[3], argv[4], argv[5]);

    std::fprintf(stderr, "usage: GePrebuiltStamp platformdir <outfile>\n"
                         "       GePrebuiltStamp modulefile <moduleName> <outfile>\n"
                         "       GePrebuiltStamp fits <prebuiltRoot> <moduleName> <runtime|editor> <defines>\n");
    return 2;
}
