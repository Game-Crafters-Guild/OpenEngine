// The mark of this module (GE_ModuleMark). Exactly one source of each native module includes this file:
// UserModuleEntry.cpp in the modules that the editor and the engine build.

#include "NativeScripting/NativeScriptingABI.h"
#include "Types/Fnv1a.h"

// The engine build writes this header. The SDK holds it only while its other headers are complete.
#include <EngineInterface.h>

// The build of a package or project module names its GE_PACKAGE_... definitions here, comma-separated.
#ifndef GE_MODULE_PACKAGE_DEFINITIONS
#define GE_MODULE_PACKAGE_DEFINITIONS ""
#endif

// Exported, so that no linker drops it: no code refers to it.
extern "C" GE_USERAPI const GE_ModuleMark GE_UserModule_Mark;
constinit const GE_ModuleMark GE_UserModule_Mark = {
    GE_MODULE_MARK_MAGIC,
    GE_ENGINE_INTERFACE,
#if defined(GE_EDITOR_KIND_MODULE)
    GE_EDITOR_INTERFACE,
#else
    0u,
#endif
    GameEngine::Hashing::Fnv1a64(GE_MODULE_PACKAGE_DEFINITIONS),
    GE_DEBUG_INSTRUMENTATION,
    0u,
    GE_ThisToolchainFingerprint(),
};
