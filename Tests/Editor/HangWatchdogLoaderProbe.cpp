// A library with no work of its own. MainThreadHangWatchdogTests loads it to make its thread the
// loader's load owner.

#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
