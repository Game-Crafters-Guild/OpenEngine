#include "NativeScripting/EngineBuildIdentity.h"

#include "NativeScripting/ToolchainFingerprint.h"

#include <EngineInterface.h>

#if !defined(GE_BUILD_CONFIG)
#error "A target that compiles this file must define GE_BUILD_CONFIG=\"$<CONFIG>\" (EngineBuildConfiguration)"
#endif

namespace GameEngine
{
namespace NativeScripting
{

std::uint64_t EngineInterface()
{
    return GE_ENGINE_INTERFACE;
}

GE_ModuleMark HostModuleMark(std::uint64_t editorInterface)
{
    return {.Magic = GE_MODULE_MARK_MAGIC,
            .EngineInterface = EngineInterface(),
            .EditorInterface = editorInterface,
            .PackageDefinitions = 0u,
            .DebugInstrumentation = GE_DEBUG_INSTRUMENTATION,
            ._Padding = 0u,
            .Toolchain = HostToolchainFingerprint()};
}

std::string_view EngineBuildConfiguration()
{
    return GE_BUILD_CONFIG;
}

} // namespace NativeScripting
} // namespace GameEngine
