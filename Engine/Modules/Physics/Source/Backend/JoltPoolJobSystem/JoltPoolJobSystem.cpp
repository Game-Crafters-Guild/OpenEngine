#include "JoltPoolJobSystem.h"

#include "JobSystem/TaskSlabPool.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <algorithm>
#include <array>

namespace GameEngine::Physics
{
namespace
{
// A physics step holds one barrier at a time.
constexpr JPH::uint kMaxBarriers = 8;
// QueueJobs publishes at most this many jobs in one pool batch.
constexpr JPH::uint kQueueBatch = 32;
} // namespace

// One Jolt job on the pool. Execute does nothing when Jolt's barrier ran the job first.
class JoltPoolJobSystem::QueuedJob
{
public:
    QueuedJob() = default;
    QueuedJob(JoltPoolJobSystem* owner, Job* job) : m_Owner(owner), m_Job(job) {}

    void operator()() const { m_Job->Execute(); }

private:
    // m_Owner is released after m_Job: the last release of a job frees it into its owner.
    JPH::Ref<JoltPoolJobSystem> m_Owner;
    JPH::Ref<Job> m_Job;
};

JPH::Ref<JoltPoolJobSystem> JoltPoolJobSystem::Create(::JobSystem::WorkStealingThreadPool& pool, int maxConcurrency)
{
    return new JoltPoolJobSystem(pool, maxConcurrency);
}

JoltPoolJobSystem::JoltPoolJobSystem(::JobSystem::WorkStealingThreadPool& pool, int maxConcurrency)
    : JPH::JobSystemWithBarrier(kMaxBarriers), m_Pool(pool), m_MaxConcurrency(maxConcurrency)
{
}

JPH::JobSystem::Job* JoltPoolJobSystem::NewJob(const char* inName, JPH::ColorArg inColor,
                                               const JobFunction& inJobFunction, JPH::uint32 inNumDependencies)
{
    // A job takes a slab of the job system's slab pool, which any thread frees into. The pool takes a new slab
    // from the heap when its freelist is empty, so a job that outlives its step never stalls the next step.
    return new JobEnvelope(inName, inColor, this, inJobFunction, inNumDependencies);
}

JPH::JobSystem::JobHandle JoltPoolJobSystem::CreateJob(const char* inName, JPH::ColorArg inColor,
                                                       const JobFunction& inJobFunction, JPH::uint32 inNumDependencies)
{
    Job* job = NewJob(inName, inColor, inJobFunction, inNumDependencies);
    JobHandle handle(job);
    if (inNumDependencies == 0)
        QueueJob(job);
    return handle;
}

void JoltPoolJobSystem::CreateJobs(const char* inName, JPH::ColorArg inColor, const JobFunction& inJobFunction,
                                   JobHandle* outJobs, JPH::uint32 inNumJobs, JPH::uint32 inNumDependencies)
{
    for (JPH::uint32 i = 0; i < inNumJobs; ++i)
        outJobs[i] = JobHandle(NewJob(inName, inColor, inJobFunction, inNumDependencies));
    if (inNumDependencies != 0)
        return;
    // A job with no dependency starts now: publish the jobs in pool batches.
    std::array<Job*, kQueueBatch> jobs;
    for (JPH::uint32 first = 0; first < inNumJobs; first += kQueueBatch)
    {
        const JPH::uint32 count = std::min<JPH::uint32>(kQueueBatch, inNumJobs - first);
        for (JPH::uint32 i = 0; i < count; ++i)
            jobs[i] = outJobs[first + i].GetPtr();
        QueueJobs(jobs.data(), count);
    }
}

void JoltPoolJobSystem::QueueJob(Job* inJob)
{
    m_Pool.EnqueueWork(QueuedJob(this, inJob));
}

void JoltPoolJobSystem::QueueJobs(Job** inJobs, JPH::uint inNumJobs)
{
    std::array<QueuedJob, kQueueBatch> batch;
    for (JPH::uint first = 0; first < inNumJobs; first += kQueueBatch)
    {
        const JPH::uint count = std::min(kQueueBatch, inNumJobs - first);
        for (JPH::uint i = 0; i < count; ++i)
            batch[i] = QueuedJob(this, inJobs[first + i]);
        m_Pool.EnqueueWorkBatch(batch.data(), count);
    }
}

void JoltPoolJobSystem::FreeJob(Job* inJob)
{
    // Job has no virtual destructor: delete through the type that NewJob made, so its slab goes back to the pool.
    delete static_cast<JobEnvelope*>(inJob);
}
} // namespace GameEngine::Physics
