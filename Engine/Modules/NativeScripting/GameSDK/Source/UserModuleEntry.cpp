// UserModuleEntry.cpp — the mark and the default implementations of the two user-module
// functions. The generated user-project build compiles this into every native user
// DLL, so users never write them themselves.
//
// In C10, components self-register via GE_REGISTER_COMPONENT's static initializer
// at DLL load (proven single-TU-safe by the cross-DLL smoke test), so Register_v1
// only reports a start that failed. C12 replaces static-init with an explicit ge_reg
// linker-section walk here, plus a symmetric Unregister_v1.

#include "NativeScripting/UserModuleMark.inl"

// The allocation counter's hook, so this module's allocations count into the engine's
// counter where the engine carries its instrumentation (the SDK defines
// GE_DEBUG_INSTRUMENTATION to the engine's value).
#if GE_DEBUG_INSTRUMENTATION
#include "Memory/AllocationHook.inl"
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <malloc.h> // _resetstkoflw

#include "Logger/Backtrace.h"

// Windows unmaps a module whose start fails before LoadLibrary returns. What the module registered until then would
// point into memory that is gone. So the module starts here, keeps the failure for Register_v1 and stays mapped.
// Windows makes the thread_local objects of a mapped module on each new thread without a call of this entry point. A C++
// exception in the constructor of one ends the process there.
#pragma comment(linker, "/ENTRY:GE_UserModuleStart")

extern "C" BOOL WINAPI _DllMainCRTStartup(HINSTANCE module, DWORD reason, LPVOID reserved);

namespace
{
bool g_HasStartFailed = false;
GE_ModuleStartFailure g_StartFailure;

int KeepStartFailure(const EXCEPTION_POINTERS* exception)
{
    static CONTEXT s_Walked; // the walk changes it, and a stack overflow leaves little room on the stack
    s_Walked = *exception->ContextRecord;
    g_StartFailure.Code = exception->ExceptionRecord->ExceptionCode;
    g_StartFailure.FrameCount =
        static_cast<uint32_t>(Logger::CaptureBacktraceFromContext(s_Walked, g_StartFailure.Frames));
    return EXCEPTION_EXECUTE_HANDLER;
}
} // namespace

extern "C" BOOL WINAPI GE_UserModuleStart(HINSTANCE module, DWORD reason, LPVOID reserved)
{
    if (g_HasStartFailed)
        return TRUE; // the global objects are not complete, or the runtime ended them after DllMain refused
    if (reason != DLL_PROCESS_ATTACH)
        return _DllMainCRTStartup(module, reason, reserved);
    __try
    {
        g_HasStartFailed = _DllMainCRTStartup(module, reason, reserved) == FALSE;
    }
    __except (KeepStartFailure(GetExceptionInformation()))
    {
        g_HasStartFailed = true;
        if (g_StartFailure.Code == EXCEPTION_STACK_OVERFLOW)
            ::_resetstkoflw();
    }
    return TRUE;
}
#endif

extern "C" {

GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi* host)
{
#if defined(_WIN32)
    if (g_HasStartFailed)
    {
        *host->StartFailure = g_StartFailure;
        return GE_MODULE_START_FAILED;
    }
#endif
    (void)host; // C10: components already registered via static init at DLL load.
    return 0;
}

GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi* host)
{
    (void)host; // C12: walk the ge_reg section in reverse + drop engine-side refs.
}

} // extern "C"
