#include "Engine/Rendering/DDGISolveBudget.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{

namespace
{

Platform::ThermalState NormalizeThermalState(Platform::ThermalState state)
{
    switch (state)
    {
        case Platform::ThermalState::Fair:
        case Platform::ThermalState::Serious:
        case Platform::ThermalState::Critical:
            return state;
        case Platform::ThermalState::Unknown:
        case Platform::ThermalState::Nominal:
        default:
            return Platform::ThermalState::Nominal;
    }
}

Platform::ThermalState StepUpThermalState(Platform::ThermalState state)
{
    switch (state)
    {
        case Platform::ThermalState::Critical:
            return Platform::ThermalState::Serious;
        case Platform::ThermalState::Serious:
            return Platform::ThermalState::Fair;
        case Platform::ThermalState::Fair:
        case Platform::ThermalState::Nominal:
        case Platform::ThermalState::Unknown:
        default:
            return Platform::ThermalState::Nominal;
    }
}

}  // namespace

void DDGISolveBudget::Shrink()
{
    m_RaysPerTick = std::max(kRaysPerTickMin,
                             static_cast<uint32>(static_cast<float>(m_RaysPerTick) * kShrinkFactor));
    m_DtEmaMs = 0.0f;  // re-measure only the controller at the new cap
    m_Cooldown = kShrinkCooldownTicks;
}

void DDGISolveBudget::UpdateThermalState(float frameDtMs, Platform::ThermalState thermalState)
{
    const Platform::ThermalState effectiveState = NormalizeThermalState(thermalState);
    if (effectiveState > m_ActiveThermalState)
    {
        m_ActiveThermalState = effectiveState;
        m_ThermalRecoveryMs = 0.0f;
        return;
    }
    if (effectiveState == m_ActiveThermalState)
    {
        m_ThermalRecoveryMs = 0.0f;
        return;
    }
    // Count only accepted non-pause solve ticks toward the step-up hold.
    if (frameDtMs > 0.0f && frameDtMs < kPauseDtMs)
    {
        m_ThermalRecoveryMs += frameDtMs;
        if (m_ThermalRecoveryMs >= kThermalRecoveryHoldMs)
        {
            m_ActiveThermalState = StepUpThermalState(m_ActiveThermalState);
            m_ThermalRecoveryMs = 0.0f;
        }
    }
}

void DDGISolveBudget::Tick(float frameDtMs, Platform::ThermalState thermalState)
{
    UpdateThermalState(frameDtMs, thermalState);

    if (frameDtMs >= kPauseDtMs)
    {
        // A debugger break or host stall says nothing about solve pressure.
        m_DtEmaMs = 0.0f;
        m_OverloadStreak = 0;
        return;
    }
    if (frameDtMs >= kOverloadDtMs)
    {
        // One long frame may be unrelated (shader compile, asset load);
        // repeated ones mean the machine is not keeping up and the bounded
        // GI workload must back off.
        m_DtEmaMs = 0.0f;
        m_OverloadStreak = std::min(kOverloadStrikes, m_OverloadStreak + 1);
        if (m_OverloadStreak >= kOverloadStrikes && m_RaysPerTick > kRaysPerTickMin)
            Shrink();
        return;
    }

    m_OverloadStreak = 0;
    m_DtEmaMs = m_DtEmaMs > 0.0f ? m_DtEmaMs * (1.0f - kEmaAlpha) + frameDtMs * kEmaAlpha
                                 : frameDtMs;
    if (m_Cooldown > 0)
        --m_Cooldown;
    if (m_DtEmaMs > kShrinkAboveEmaMs && m_RaysPerTick > kRaysPerTickMin)
        Shrink();
    else if (m_Cooldown == 0 && m_DtEmaMs < kGrowBelowEmaMs && m_RaysPerTick < kRaysPerTickMax)
        m_RaysPerTick = std::min(kRaysPerTickMax, m_RaysPerTick + kGrowStepRays);
}

void DDGISolveBudget::OnRestResume()
{
    m_RaysPerTick = std::min(m_RaysPerTick, kRaysPerTickRestResume);
    m_DtEmaMs = 0.0f;
    m_Cooldown = std::max(m_Cooldown, kRestResumeCooldownTicks);
}

}  // namespace GameEngine::Engine::Renderer
