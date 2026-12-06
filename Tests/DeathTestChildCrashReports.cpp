// The root CMakeLists.txt compiles this file into every test executable on Apple platforms. A GoogleTest death test
// runs its statement in a forked child that is expected to die; this file keeps that child out of the system's crash
// reports, so the reports folder holds only real crashes.
#include <mach/mach.h>
#include <pthread.h>

namespace
{
// Runs in the child of each fork() of a test process: a death-test child, or a program a test starts by fork and
// exec. The ports stay cleared across exec, so neither writes a crash report; the child still dies by its own
// signal, so a death test reads the same status. The test process itself keeps its ports.
void ClearCrashReportPortsInForkedChild()
{
    task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY, MACH_PORT_NULL,
                             EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
}

[[maybe_unused]] const int kForkHandlerRegistered = pthread_atfork(nullptr, nullptr, ClearCrashReportPortsInForkedChild);
} // namespace
