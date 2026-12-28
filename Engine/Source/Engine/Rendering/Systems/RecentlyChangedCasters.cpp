#include "ECSModules/Rendering/Systems/RecentlyChangedCasters.h"

#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"

namespace GameEngine::Engine::Renderer
{

bool RecentlyChangedCasters::MarkChanged(Rendering::GPUInstance& row, const Rendering::GPUInstance* previous)
{
    if (!Rendering::IsStaticShadowCaster(row.flags))
        return false;
    // Only a static previous row can be equal here: the row carries no dynamic flag yet.
    if (previous && SameCasterRow(*previous, row))
        return false;
    row.flags |= Rendering::kInstanceFlagShadowDynamic;
    return true;
}

void RecentlyChangedCasters::TrackWrite(uint32 slot, bool changed, const Rendering::GPUInstance& previous,
                                        bool keepsCasterInputs, RowWrite write)
{
    if (slot >= m_State.size())
    {
        m_State.resize(static_cast<std::size_t>(slot) + 1u, 0u);
        m_ChangeRun.resize(m_State.size(), 0u);
    }
    uint8& state = m_State[slot];
    // With the same caster inputs, a waiting caster keeps its change run and a static caster keeps its join
    // state. A caster that was dynamic by itself and is static now starts to wait at this run.
    const bool waits = changed && (state & kWaitsToJoin) != 0u;
    const bool staysStatic = !changed && Rendering::IsStaticShadowCaster(previous.flags);
    if (write == RowWrite::Update && (waits || staysStatic) && keepsCasterInputs)
        return;
    // A new row takes no backoff from the last caster in its slot. Keep the waits bit, so that a slot that is
    // already in m_Waiting is not pushed again below.
    if (write == RowWrite::Add)
        state &= kWaitsToJoin;
    if (!changed)
    {
        // Dynamic by itself, or casts nothing: this row never joins the static class.
        state = 0u;
        return;
    }
    // A caster that leaves the static class soon after it joined doubles its own recent frames.
    uint32 backoff = state >> kBackoffShift;
    const bool leavesStaticClass = (state & kJoined) != 0u && Rendering::IsStaticShadowCaster(previous.flags);
    if (leavesStaticClass && m_Run - m_ChangeRun[slot] < kJoinIntervalFrames &&
        (kRecentlyChangedFrames << backoff) < kMaxRecentlyChangedFrames)
        ++backoff;
    else if (!leavesStaticClass && (state & kWaitsToJoin) == 0u)
        backoff = 0u; // a new row, or a row that cast nothing or was dynamic by itself
    if ((state & kWaitsToJoin) == 0u)
        m_Waiting.push_back(slot);
    state = static_cast<uint8>(kWaitsToJoin | (backoff << kBackoffShift));
    m_ChangeRun[slot] = m_Run;
}

uint32 RecentlyChangedCasters::JoinStillCasters(
    std::span<const Rendering::GPUInstance> rows, uint32 worldKey16,
    FunctionRef<void(uint32 slot, const Rendering::GPUInstance& row, const Rendering::GPUInstance& still)> join)
{
    if (m_Run % kJoinIntervalFrames != 0u)
        return 0u;
    uint32 joined = 0;
    std::size_t waiting = 0;
    for (const uint32 slot : m_Waiting)
    {
        uint8& state = m_State[slot];
        if ((state & kWaitsToJoin) == 0u)
            continue;
        // A released, hidden or re-tenanted row has no recent caster to join: forget it.
        const bool liveRecentCaster =
            slot < rows.size() && rows[slot].meshIndex != 0xFFFFFFFFu &&
            (rows[slot].flags & Rendering::kInstanceFlagCastsShadows) != 0u &&
            (rows[slot].flags & Rendering::kInstanceFlagShadowDynamic) != 0u &&
            Rendering::UnpackWorldKey16(rows[slot].flags) == worldKey16;
        if (!liveRecentCaster)
        {
            state = 0u;
            continue;
        }
        if (m_Run - m_ChangeRun[slot] < (kRecentlyChangedFrames << (state >> kBackoffShift)))
        {
            m_Waiting[waiting++] = slot;
            continue;
        }
        Rendering::GPUInstance still = rows[slot];
        still.flags &= ~Rendering::kInstanceFlagShadowDynamic;
        join(slot, rows[slot], still);
        state = static_cast<uint8>(kJoined | (state & ~kWaitsToJoin));
        m_ChangeRun[slot] = m_Run;
        ++joined;
    }
    m_Waiting.resize(waiting);
    return joined;
}

} // namespace GameEngine::Engine::Renderer
