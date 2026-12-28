#include "SplineECS/SplineService.h"

#include "Components/Spline/SplineComponent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Spline/SplineEvaluator.h"

#include <cassert>
#include <mutex>
#include <utility>

namespace GameEngine::SplineECS
{

std::unique_ptr<SplineService> SplineService::s_Instance;

void SplineService::Initialize()
{
    assert(!s_Instance && "SplineService already initialized");
    s_Instance = std::make_unique<SplineService>();
}

void SplineService::Shutdown()
{
    s_Instance.reset();
}

SplineService& SplineService::Get()
{
    assert(s_Instance && "SplineService not initialized");
    return *s_Instance;
}

SplineService* SplineService::TryGet()
{
    return s_Instance.get();
}

bool SplineService::IsInitialized()
{
    return s_Instance != nullptr;
}

SplineHandle SplineService::CreateSpline(Spline::SplineType type, bool closed)
{
    std::unique_lock lock(m_Mutex);

    StoredSpline spline{};
    spline.Data.Type = type;
    spline.Data.Closed = closed;
    m_EditEpoch.fetch_add(1, std::memory_order_relaxed);
    return m_Splines.Create(std::move(spline));
}

void SplineService::DestroySpline(SplineHandle handle)
{
    std::unique_lock lock(m_Mutex);

    if (m_Splines.IsValid(handle))
        DestroyLocked(handle);
}

void SplineService::DestroyLocked(SplineHandle handle)
{
    m_Splines.Destroy(handle);
    m_EditEpoch.fetch_add(1, std::memory_order_relaxed);
}

void SplineService::Claim(SplineHandle handle, const SplineOwner& owner)
{
    std::unique_lock lock(m_Mutex);
    StoredSpline* spline = m_Splines.Get(handle);
    if (spline && !spline->Owner.Entity.IsValid())
        spline->Owner = owner;
}

void SplineService::Release(SplineHandle handle, const SplineOwner& owner)
{
    std::unique_lock lock(m_Mutex);
    StoredSpline* spline = m_Splines.Get(handle);
    if (!spline || !(spline->Owner == owner))
        return;
    if (owner.WorldId == m_KeptWorldId)
        spline->Owner = {};
    else
        DestroyLocked(handle);
}

void SplineService::KeepReleasedSplinesOf(uint64 worldId)
{
    std::unique_lock lock(m_Mutex);
    m_KeptWorldId = worldId;
}

Spline::SplineData* SplineService::GetSplineData(SplineHandle handle)
{
    std::shared_lock lock(m_Mutex);

    if (!m_Splines.IsValid(handle))
        return nullptr;
    return &m_Splines[handle].Data;
}

const Spline::SplineData* SplineService::GetSplineData(SplineHandle handle) const
{
    std::shared_lock lock(m_Mutex);

    if (!m_Splines.IsValid(handle))
        return nullptr;
    return &m_Splines[handle].Data;
}

bool SplineService::IsValid(SplineHandle handle) const
{
    std::shared_lock lock(m_Mutex);
    return m_Splines.IsValid(handle);
}

void SplineService::RebuildCache(SplineHandle handle)
{
    std::unique_lock lock(m_Mutex);

    if (!m_Splines.IsValid(handle))
        return;
    Spline::RebuildSplineCache(m_Splines[handle].Data);
    m_EditEpoch.fetch_add(1, std::memory_order_relaxed);
}

uint32 SplineService::GetActiveSplineCount() const
{
    std::shared_lock lock(m_Mutex);
    return static_cast<uint32>(m_Splines.Size());
}

void GiveCopyItsOwnSpline(ECS::World& world, ECS::EntityHandle copy)
{
    const auto* component = world.GetComponent<Components::SplineComponent>(copy);
    SplineService* service = SplineService::TryGet();
    if (!component || !service)
        return;

    const Spline::SplineData* source =
        service->GetSplineData({component->SplineDataIndex, component->SplineDataGeneration});
    if (!source)
        return;

    // CreateSpline can move every spline, so the points leave the source first.
    Spline::SplineData points = *source;
    const SplineHandle created = service->CreateSpline();
    Spline::SplineData& own = *service->GetSplineData(created);
    own = std::move(points);
    own.MarkDirty();
    service->RebuildCache(created);

    Components::SplineComponent updated = *component;
    updated.SplineDataIndex = created.Index();
    updated.SplineDataGeneration = created.Generation();
    world.AddComponentImmediate(copy, updated);
}

} // namespace GameEngine::SplineECS
