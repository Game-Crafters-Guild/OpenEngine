// Stands in for a user module that the editor loads again after an edit. As game code does, its exports leave a
// callable and a job result of this image with the engine. The GE_PROBE_THREAD_LOCAL build has a thread_local, as a
// module has that creates entities (World::CreateHandle).
#include "JobSystem/WorkStealingThreadPool.h"
#include "NativeScripting/UserModuleMark.inl"
#include "UI/Controls/Button.h"

#include <vector>

namespace
{
int s_Clicks = 0;
#if defined(GE_PROBE_THREAD_LOCAL)
thread_local int s_ThreadClicks = 0;
#endif

// A job result whose destructor is code of this image.
struct ProbeResult
{
    std::vector<int> Values = std::vector<int>(16, 7);
};
} // namespace

extern "C"
{
GE_USERAPI const int* GE_ReloadProbe_Static() { return &s_Clicks; }

GE_USERAPI void GE_ReloadProbe_HandleMouseDown(GameEngine::Button* button, int* clicks)
{
    button->SetOnMouseDown(
        [clicks](GameEngine::Button&)
        {
            ++s_Clicks;
#if defined(GE_PROBE_THREAD_LOCAL)
            ++s_ThreadClicks;
#endif
            ++*clicks;
        });
}

// Completes a job that returns a value and drops its handle, so only the pool holds the value.
GE_USERAPI void GE_ReloadProbe_LeaveJobResult(JobSystem::WorkStealingThreadPool* pool)
{
    pool->Submit([] { return ProbeResult(); }).Wait();
}

GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*) { return 0; }

GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi*) {}
}
