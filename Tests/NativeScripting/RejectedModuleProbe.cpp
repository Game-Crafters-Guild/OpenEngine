// A module that fits this engine and refuses its registration.
#include "NativeScripting/UserModuleMark.inl"

namespace
{
int g_RegisterCalls = 0;
int* g_DetachCount = nullptr;
struct DetachProbe
{
    ~DetachProbe() { if (g_DetachCount) ++*g_DetachCount; }
} g_DetachProbe;
}

extern "C"
{
GE_USERAPI void GE_RejectionProbe_Configure(int* detachCount)
{
    g_DetachCount = detachCount;
}

GE_USERAPI int GE_RejectionProbe_RegisterCalls() { return g_RegisterCalls; }

GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*)
{
    ++g_RegisterCalls;
    return 17;
}

GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi*) {}
}
