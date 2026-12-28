#include "Engine/Rendering/CascadeMotionScheduler.h"

#include "Engine/Rendering/CascadeShadowCache.h"

#include <algorithm>
#include <bit>
#include <cassert>

namespace GameEngine
{
namespace Engine::Renderer
{

CascadeUpdateClass ClassifyCascadeDirtyCause(CascadeCacheDirtyCause cause)
{
    switch (cause)
    {
    case CascadeCacheDirtyCause::Cached:
        return CascadeUpdateClass::Cached;
    case CascadeCacheDirtyCause::CameraChanged:
    case CascadeCacheDirtyCause::CascadeFitChanged:
    case CascadeCacheDirtyCause::CasterDeformed:
        return CascadeUpdateClass::Motion;
    default:
        // FirstRender, ContributorPresent, ExecUnderDraw, ContributorChanged, PhysicalChanged,
        // CasterContentChanged, ConfigChanged, CullNotSettled: the retained layer is (or may be)
        // WRONG, not merely stale — render now.
        return CascadeUpdateClass::Correctness;
    }
}

CascadeUpdateClass ClassifyCascadePair(CascadeCacheDirtyCause depthCause,
                                       const CascadeCacheDirtyCause* tintCause,
                                       bool contentFitsLockstep)
{
    CascadeUpdateClass cls = ClassifyCascadeDirtyCause(depthCause);
    if (!tintCause)
        return cls;
    const CascadeUpdateClass tintCls = ClassifyCascadeDirtyCause(*tintCause);
    if (tintCls > cls)
        cls = tintCls;
    // Deferral keeps BOTH retained layers under the depth-content fit; a
    // Motion pair whose families hold content from DIFFERENT fits must render
    // instead (see the header contract).
    if (cls == CascadeUpdateClass::Motion && !contentFitsLockstep)
        cls = CascadeUpdateClass::Correctness;
    return cls;
}

namespace
{
bool IsCameraMotionCause(CascadeCacheDirtyCause cause)
{
    return cause == CascadeCacheDirtyCause::CameraChanged ||
           cause == CascadeCacheDirtyCause::CascadeFitChanged;
}
} // namespace

namespace
{
// The order of a turning light's plan: forced slots (no content, or a moved camera past maxAge) most stale first,
// then still slots past the hold limit most stale first, then cascade 0, then the slots over the need threshold by
// need, then the rest nearest-first.
struct TurnRanking
{
    const std::array<uint64_t, CascadeMotionScheduler::kMaxCascades>& Staleness;
    const CascadeMotionScheduler::LightTurn& Turn;
    uint32_t MaxAge;

    bool Still(uint32_t c) const { return ((Turn.CameraStillMask >> c) & 1u) != 0; }
    bool OverNeed(uint32_t c) const { return Turn.NeedTexels[c] > CascadeMotionScheduler::kLightTurnNeedTexels; }
    bool Forced(uint32_t c) const
    {
        return Staleness[c] == CascadeMotionScheduler::kStalenessUnknown || (!Still(c) && Staleness[c] > MaxAge);
    }
    bool PastHold(uint32_t c) const
    {
        return Still(c) && Staleness[c] > CascadeMotionScheduler::kLightTurnHoldMaxFrames;
    }
    // A still camera's slot is drawn over the need threshold or past the hold limit; a moved camera's slot wants its
    // refit.
    bool Wanted(uint32_t c) const { return !Still(c) || OverNeed(c) || PastHold(c); }
    bool Before(uint32_t a, uint32_t b) const
    {
        if (Forced(a) != Forced(b))
            return Forced(a);
        if (Forced(a) && Staleness[a] != Staleness[b])
            return Staleness[a] > Staleness[b];
        if (PastHold(a) != PastHold(b))
            return PastHold(a);
        if (PastHold(a) && Staleness[a] != Staleness[b])
            return Staleness[a] > Staleness[b];
        if ((a == 0) != (b == 0))
            return a == 0;
        if (OverNeed(a) != OverNeed(b))
            return OverNeed(a);
        if (OverNeed(a) && Turn.NeedTexels[a] != Turn.NeedTexels[b])
            return Turn.NeedTexels[a] > Turn.NeedTexels[b];
        return a < b;
    }
};
} // namespace

bool IsCameraMotionPair(CascadeUpdateClass pairClass, CascadeCacheDirtyCause depthCause,
                        const CascadeCacheDirtyCause* tintCause)
{
    if (pairClass != CascadeUpdateClass::Motion)
        return false;
    return IsCameraMotionCause(depthCause) || (tintCause && IsCameraMotionCause(*tintCause));
}

CascadeMotionScheduler::FramePlan CascadeMotionScheduler::PlanFrame(
    uint32_t viewId, uint32_t numCascades,
    const std::array<CascadeUpdateClass, kMaxCascades>& classes,
    const std::array<uint64_t, kMaxCascades>& staleness, const LightTurn& turn, uint32_t motionCap,
    uint32_t maxAge, CascadeMotionSource source)
{
    assert(numCascades <= kMaxCascades);
    numCascades = std::min(numCascades, kMaxCascades);

    FramePlan plan{};
    if (motionCap == 0)
        return plan;

    // Cached and Correctness slots resolve outside the budget: Cached content
    // equals the current fit (byte-equality is the cache's skip condition) and
    // a correctness render replaces the content this frame.
    uint32_t motionSlots[kMaxCascades];
    uint32_t motionCount = 0;
    for (uint32_t c = 0; c < numCascades; ++c)
    {
        if (classes[c] == CascadeUpdateClass::Motion)
            motionSlots[motionCount++] = c;
    }
    if (motionCount == 0)
        return plan;

    Stats& stats = m_Views[viewId];

    const bool lightTurned = std::any_of(motionSlots, motionSlots + motionCount,
                                         [&turn](uint32_t c) { return turn.NeedTexels[c] > 0.0f; });
    if (lightTurned && source == CascadeMotionSource::Camera)
    {
        plan.DeferMask = PlanLightTurn(motionSlots, motionCount, staleness, turn, motionCap, maxAge, stats);
        return plan;
    }

    // A slot past the staleness bound always renders, most stale first; the rest
    // take the budget nearest-first or defer. A forced slot takes budget under
    // Camera and renders on top of it under CasterDeformation.
    const auto forced = [&](uint32_t c) { return staleness[c] > maxAge; };
    std::sort(motionSlots, motionSlots + std::min(motionCount, kMaxCascades),
              [&](uint32_t a, uint32_t b)
              {
                  const bool fa = forced(a);
                  const bool fb = forced(b);
                  if (fa != fb)
                      return fa; // forced slots first
                  if (fa && staleness[a] != staleness[b])
                      return staleness[a] > staleness[b]; // most stale first
                  return a < b;                           // nearest-first otherwise
              });
    const bool forcedTakesBudget = source == CascadeMotionSource::Camera;
    uint32_t budget = motionCap;
    uint32_t renders = 0;
    uint32_t dueNextFrame = 0; // the deferred slots that the staleness bound forces in the next frame
    for (uint32_t i = 0; i < motionCount; ++i)
    {
        const uint32_t c = motionSlots[i];
        const bool isForced = forced(c);
        if (isForced)
            ++stats.ForcedByAge;
        if (budget > 0 && (!isForced || forcedTakesBudget))
        {
            --budget;
            ++renders;
            continue;
        }
        if (isForced)
        {
            ++renders;
            continue;
        }
        plan.DeferMask |= 1u << c;
        ++stats.Deferred;
        if (staleness[c] == maxAge)
            dueNextFrame |= 1u << c;
    }
    // Slots that the bound would force together in the next frame go apart: the nearest one renders now, inside the
    // bound, and keeps its own frame from then on.
    if (!forcedTakesBudget && std::popcount(dueNextFrame) > 1)
    {
        plan.DeferMask &= ~(1u << std::countr_zero(dueNextFrame));
        --stats.Deferred;
        ++renders;
    }
    if (renders > motionCap)
        stats.ForcedBeyondCap += renders - motionCap;
    return plan;
}

uint32_t CascadeMotionScheduler::PlanLightTurn(const uint32_t* motionSlots, uint32_t motionCount,
                                               const std::array<uint64_t, kMaxCascades>& staleness,
                                               const LightTurn& turn, uint32_t motionCap, uint32_t maxAge,
                                               Stats& stats)
{
    const TurnRanking ranking{staleness, turn, maxAge};
    uint32_t order[kMaxCascades];
    std::copy(motionSlots, motionSlots + motionCount, order);
    std::sort(order, order + motionCount, [&ranking](uint32_t a, uint32_t b) { return ranking.Before(a, b); });
    uint32_t deferMask = 0;
    uint32_t renders = 0;
    for (uint32_t i = 0; i < motionCount; ++i)
    {
        const uint32_t c = order[i];
        if (ranking.Forced(c))
        {
            ++stats.ForcedByAge;
            ++renders;
            continue;
        }
        if (renders < motionCap && ranking.Wanted(c))
        {
            ++renders;
            continue;
        }
        deferMask |= 1u << c;
        ++stats.Deferred;
    }
    if (renders > motionCap)
        stats.ForcedBeyondCap += renders - motionCap;
    return deferMask;
}

void CascadeMotionScheduler::CancelDeferral(uint32_t viewId)
{
    const auto it = m_Views.find(viewId);
    if (it != m_Views.end() && it->second.Deferred > 0)
        --it->second.Deferred;
}

void CascadeMotionScheduler::ReleaseView(uint32_t viewId)
{
    m_Views.erase(viewId);
}

void CascadeMotionScheduler::Reset()
{
    m_Views.clear();
}

const CascadeMotionScheduler::Stats& CascadeMotionScheduler::GetStats(uint32_t viewId) const
{
    static const Stats kZero{};
    const auto it = m_Views.find(viewId);
    return it != m_Views.end() ? it->second : kZero;
}

} // namespace Engine::Renderer
} // namespace GameEngine
