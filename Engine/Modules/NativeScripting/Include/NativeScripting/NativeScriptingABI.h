#ifndef GE_NATIVE_SCRIPTING_ABI_H
#define GE_NATIVE_SCRIPTING_ABI_H

// NativeScriptingABI.h — the contract between the engine host and a native user module.
//
// A module links the Engine import lib and calls the engine's real C++ API directly
// (world.View<T>(), GE_REGISTER_COMPONENT, etc.). This header is not a wrapper over that API.
// It holds what the host needs before and after that:
//
//   * GE_ModuleMark. The module and the engine compile the same public headers into two files,
//     so both must have the same version of them. The code of a module runs as soon as the system
//     loads the file. The host therefore reads the mark from the file and refuses another version
//     before that, when nothing can be corrupted yet.
//   * Register / Unregister bracket the module's lifetime, so the engine can attach on load and
//     cut every cached reference into the module before unload.
//
// All types are C-compatible (no STL, no C++ types), so their layout is the same for each compiler.

#include <stdint.h>

// The STL identity macros the fingerprint below captures (_MSVC_STL_UPDATE,
// _LIBCPP_VERSION, _GLIBCXX_RELEASE) are defined by the standard library headers,
// not the compiler. <version> is the cheapest header guaranteed to define them, so
// a TU that includes nothing else from the STL (e.g. the user DLL's module entry)
// still fingerprints the real standard library instead of 0.
#ifdef __cplusplus
#include <version>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Export attribute for what a user DLL gives to the host. The host resolves the functions with
// GetProcAddress / dlsym, so there is no import side.
#if defined(_WIN32)
#  define GE_USERAPI __declspec(dllexport)
#else
#  define GE_USERAPI __attribute__((visibility("default")))
#endif

// ---------------------------------------------------------------------------
// Toolchain fingerprint — the same engine version, and another compiler, C runtime or standard
// library. A different MSVC update, _ITERATOR_DEBUG_LEVEL (Debug and Release STL lay containers out
// differently) or /Zc flag loads and then crashes on the first STL operation, far from the cause.
typedef struct GE_ToolchainFingerprint
{
    uint32_t CompilerVendor;       // GE_COMPILER_* enum (MSVC / Clang / GCC)
    uint32_t CompilerVersionMajor; // _MSC_VER / __clang_major__ / __GNUC__
    uint32_t CompilerVersionMinor; // _MSC_FULL_VER / __clang_minor__ / __GNUC_MINOR__
    uint32_t CrtId;                // GE_CRT_FLAG_* bits: debug vs release CRT, static vs DLL
    uint32_t IteratorDebugLevel;   // _ITERATOR_DEBUG_LEVEL (MSVC) / _GLIBCXX_DEBUG (libstdc++)
    uint32_t ZcFlags;              // GE_ZC_FLAG_* conformance bits (/Zc:wchar_t, EH, RTTI, /J)
    uint32_t StdLibAbiTag;         // _MSVC_STL_UPDATE / _LIBCPP_VERSION / _GLIBCXX_RELEASE
    uint32_t _Padding;
} GE_ToolchainFingerprint;

#define GE_COMPILER_UNKNOWN 0u
#define GE_COMPILER_MSVC    1u
#define GE_COMPILER_CLANG   2u
#define GE_COMPILER_GCC     3u

#define GE_CRT_FLAG_DEBUG   0x1u // debug CRT (/MDd, /MTd): _DEBUG
#define GE_CRT_FLAG_DLL     0x2u // dynamic CRT (/MD, /MDd): _DLL

#define GE_ZC_FLAG_NATIVE_WCHAR_T 0x1u // /Zc:wchar_t: _NATIVE_WCHAR_T_DEFINED
#define GE_ZC_FLAG_EXCEPTIONS     0x2u // /EH: _CPPUNWIND / __cpp_exceptions
#define GE_ZC_FLAG_RTTI           0x4u // /GR: _CPPRTTI / __GXX_RTTI
#define GE_ZC_FLAG_CHAR_UNSIGNED  0x8u // /J: _CHAR_UNSIGNED

#ifdef __cplusplus
} // extern "C"

// The compiler, C runtime and standard library of the translation unit that calls it. The mark of a
// module and the engine host each compile it, so each has the toolchain it was built with.
constexpr GE_ToolchainFingerprint GE_ThisToolchainFingerprint()
{
    GE_ToolchainFingerprint fingerprint{};
    GE_ToolchainFingerprint* const out = &fingerprint;
#if defined(__clang__)
    out->CompilerVendor = GE_COMPILER_CLANG;
    out->CompilerVersionMajor = (uint32_t)__clang_major__;
    out->CompilerVersionMinor = (uint32_t)__clang_minor__;
#elif defined(_MSC_VER)
    out->CompilerVendor = GE_COMPILER_MSVC;
    out->CompilerVersionMajor = (uint32_t)_MSC_VER;
    out->CompilerVersionMinor = (uint32_t)_MSC_FULL_VER;
#elif defined(__GNUC__)
    out->CompilerVendor = GE_COMPILER_GCC;
    out->CompilerVersionMajor = (uint32_t)__GNUC__;
    out->CompilerVersionMinor = (uint32_t)__GNUC_MINOR__;
#endif

#if defined(_DEBUG)
    out->CrtId |= GE_CRT_FLAG_DEBUG;
#endif
#if defined(_DLL)
    out->CrtId |= GE_CRT_FLAG_DLL;
#endif

    // _ITERATOR_DEBUG_LEVEL lives in MSVC's <yvals.h> (not <yvals_core.h>, so
    // <version> does not define it). When no STL container header set it and no /D
    // override made it a command-line define, apply MSVC's own default: 2 for the
    // debug CRT, 0 otherwise — the same value any STL include in this TU would get.
#if defined(_ITERATOR_DEBUG_LEVEL)
    out->IteratorDebugLevel = (uint32_t)_ITERATOR_DEBUG_LEVEL;
#elif defined(_MSC_VER) && defined(_DEBUG)
    out->IteratorDebugLevel = 2u;
#elif defined(_GLIBCXX_DEBUG)
    out->IteratorDebugLevel = 1u;
#endif

#if defined(_NATIVE_WCHAR_T_DEFINED)
    out->ZcFlags |= GE_ZC_FLAG_NATIVE_WCHAR_T;
#endif
#if defined(_CPPUNWIND) || defined(__cpp_exceptions)
    out->ZcFlags |= GE_ZC_FLAG_EXCEPTIONS;
#endif
#if defined(_CPPRTTI) || defined(__GXX_RTTI)
    out->ZcFlags |= GE_ZC_FLAG_RTTI;
#endif
#if defined(_CHAR_UNSIGNED)
    out->ZcFlags |= GE_ZC_FLAG_CHAR_UNSIGNED;
#endif

#if defined(_MSVC_STL_UPDATE)
    out->StdLibAbiTag = (uint32_t)_MSVC_STL_UPDATE;
#elif defined(_LIBCPP_VERSION)
    out->StdLibAbiTag = (uint32_t)_LIBCPP_VERSION;
#elif defined(_GLIBCXX_RELEASE)
    out->StdLibAbiTag = (uint32_t)_GLIBCXX_RELEASE;
#endif
    return fingerprint;
}

extern "C" {
#endif

// ---------------------------------------------------------------------------
// The mark of a module: what it was compiled for. NativeScripting/UserModuleMark.inl defines it in
// each module as GE_UserModule_Mark. The host finds it in the module's file by its first bytes
// (NativeScripting/ModuleMark.h), so a change of this layout needs other bytes there.
#define GE_MODULE_MARK_MAGIC "GE\x9d\x1fmodmark\xe3\x07\x11\x5a"

typedef struct GE_ModuleMark
{
    char     Magic[16];            // GE_MODULE_MARK_MAGIC with its closing zero
    uint64_t EngineInterface;      // GE_ENGINE_INTERFACE of the engine's headers it was compiled with
    uint64_t EditorInterface;      // GE_EDITOR_INTERFACE for an Editor-kind module, 0 for a runtime module
    uint64_t PackageDefinitions;   // hash of the GE_PACKAGE_... definitions it was compiled with
    uint32_t DebugInstrumentation; // its GE_DEBUG_INSTRUMENTATION: engine headers declare members under it
    uint32_t _Padding;
    GE_ToolchainFingerprint Toolchain;
} GE_ModuleMark;

// ---------------------------------------------------------------------------
// Service discovery — the host hands the user DLL a registry it can query for the
// few host services that must cross the boundary as a C-stable interface (component
// / system registration). The bulk API is reached by direct linking, NOT through
// here, so this stays small. Returning a versioned interface by id keeps the ABI
// stable: later commits add services without changing GE_UserModuleHostApi's layout.
typedef uint64_t GE_ServiceId;

typedef struct GE_ServiceRegistry
{
    uint32_t StructSize;  // sizeof(GE_ServiceRegistry) the host built — growth guard
    uint32_t _Padding;

    // Return a pointer to a versioned host-service interface (its own struct of
    // function pointers), or null if the service is unknown or older than minVersion.
    const void* (*GetService)(GE_ServiceId id, uint32_t minVersion);
} GE_ServiceRegistry;

// Windows only; elsewhere such a failure ends the process. How the start code of a module failed: the constructors of
// its global objects, and of a component for its default values, which run while the system loads the module. The
// SDK's UserModuleEntry.cpp fills it, never the code of a module.
typedef struct GE_ModuleStartFailure
{
    uint32_t Code;       // the exception code of Windows; 0 when the DllMain of the module refused the load
    uint32_t FrameCount; // used entries of Frames
    uint64_t Frames[62]; // the stack from the instruction that failed outward
} GE_ModuleStartFailure;

// The result of GE_UserModule_Register_v1 when the start code failed. The host takes back what the module registered
// until then, which needs the module's code, so the module stays in the process.
#define GE_MODULE_START_FAILED 0x5AF1

// Passed to Register_v1 / Unregister_v1. Carries the service registry. The user DLL shares the
// engine's singletons through the Engine import lib it links, so no engine context pointer is needed here.
typedef struct GE_UserModuleHostApi
{
    uint32_t                  StructSize; // sizeof(GE_UserModuleHostApi) — growth guard
    uint32_t                  _Padding;
    const GE_ServiceRegistry* Services;
    GE_ModuleStartFailure*    StartFailure; // never null; filled when Register_v1 returns GE_MODULE_START_FAILED
} GE_UserModuleHostApi;

// ---------------------------------------------------------------------------
// The two functions a native user-script DLL must provide, beside GE_UserModule_Mark.
//
//   Register   : called once after the load; the DLL wires its components/
//                systems into the engine (in C9 this is just the contract).
//   Unregister : called immediately before FreeLibrary/dlclose so the DLL can drop
//                anything the engine-side sweep cannot reach.
//
// Implementations live in the user DLL; the SDK header (later) provides default
// definitions that walk the linker-collected registration section.
GE_USERAPI int      GE_UserModule_Register_v1(const GE_UserModuleHostApi* host);
GE_USERAPI void     GE_UserModule_Unregister_v1(const GE_UserModuleHostApi* host);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // GE_NATIVE_SCRIPTING_ABI_H
