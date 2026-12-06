#pragma once

#include <Jolt/Jolt.h>

#include <Jolt/Core/JobSystemWithBarrier.h>
#include <Jolt/Core/Reference.h>

namespace JobSystem
{
class WorkStealingThreadPool;
template <typename E>
class PooledEnvelope;
}

namespace GameEngine::Physics
{
// Runs Jolt's jobs on the engine pool. Jolt's barrier runs the jobs of its step on the stepping
// thread while it waits. A queued job holds a reference to this object, so a job that the pool
// runs after its physics world is gone frees into live memory.
class JoltPoolJobSystem final : public JPH::JobSystemWithBarrier, public JPH::RefTarget<JoltPoolJobSystem>
{
public:
    // `maxConcurrency` counts the stepping thread: Jolt cuts each stage into at most that many jobs.
    static JPH::Ref<JoltPoolJobSystem> Create(::JobSystem::WorkStealingThreadPool& pool, int maxConcurrency);

    // The key function: keep it the first virtual function declared out of line. Its file builds
    // without RTTI, as Jolt does, so the vtable needs no type info for Jolt's base classes.
    int GetMaxConcurrency() const override;
    JobHandle CreateJob(const char* inName, JPH::ColorArg inColor, const JobFunction& inJobFunction,
                        JPH::uint32 inNumDependencies = 0) override;
    void CreateJobs(const char* inName, JPH::ColorArg inColor, const JobFunction& inJobFunction, JobHandle* outJobs,
                    JPH::uint32 inNumJobs, JPH::uint32 inNumDependencies = 0) override;

protected:
    void QueueJob(Job* inJob) override;
    void QueueJobs(Job** inJobs, JPH::uint inNumJobs) override;
    void FreeJob(Job* inJob) override;

private:
    class QueuedJob;
    // One Jolt job in one slab of the job system's slab pool.
    // Its class operator new takes the slab, and its operator delete returns the slab.
    using JobEnvelope = ::JobSystem::PooledEnvelope<Job>;

    JoltPoolJobSystem(::JobSystem::WorkStealingThreadPool& pool, int maxConcurrency);

    // Makes one job in a slab of the slab pool and does not queue it.
    Job* NewJob(const char* inName, JPH::ColorArg inColor, const JobFunction& inJobFunction,
                JPH::uint32 inNumDependencies);

    ::JobSystem::WorkStealingThreadPool& m_Pool;
    int m_MaxConcurrency;
};
} // namespace GameEngine::Physics
