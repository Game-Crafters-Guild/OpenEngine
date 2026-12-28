// A module that registers one component and refuses the load in a DllMain of its own.
#include "Components/ComponentRegistration.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace ge_refused_start
{
struct RefusedStartFirst
{
    int Value = 7;
};
} // namespace ge_refused_start

GE_REGISTER_COMPONENT(ge_refused_start::RefusedStartFirst, Value)

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
    return reason != DLL_PROCESS_ATTACH;
}
