#include "Terrain/TerrainBrush/TerrainBrushSettings.h"

#include "Terrain/TerrainTypes.h"

#include <algorithm>

namespace GameEngine::Editor::SceneTools
{

void TerrainBrushSettings::SetMode(TerrainBrushMode mode)
{
    if ((mode == TerrainBrushMode::Paint) != (m_Mode == TerrainBrushMode::Paint))
        m_NewZoneRequested = false;
    if ((mode == TerrainBrushMode::Paint) != m_PinnedPaint)
        ClearPin();
    m_Mode = mode;
}

void TerrainBrushSettings::PinZone(ECS::EntityHandle zone, ECS::EntityHandleRun run)
{
    m_PinnedZone = zone;
    m_PinnedRun = run;
    m_PinnedPaint = !IsSculpt();
    m_PinnedLayer = m_PaintLayer;
}

ECS::EntityHandle TerrainBrushSettings::GetPinnedZone(ECS::EntityHandleRun run) const
{
    return run.IsValid() && run == m_PinnedRun ? m_PinnedZone : ECS::EntityHandle{};
}

void TerrainBrushSettings::SetRadius(float meters)
{
    m_Radius = std::clamp(meters, kMinRadius, kMaxRadius);
}

void TerrainBrushSettings::StepRadius(int steps)
{
    SetRadius(m_Radius + static_cast<float>(steps) * kRadiusStep);
}

void TerrainBrushSettings::SetStrength(float strength)
{
    if (IsSculpt())
        m_SculptStrength = std::clamp(strength, kMinSculptStrength, kMaxSculptStrength);
    else
        m_PaintOpacity = std::clamp(strength, kMinPaintOpacity, kMaxPaintOpacity);
}

void TerrainBrushSettings::StepStrength(int steps)
{
    const float step = IsSculpt() ? kSculptStrengthStep : kPaintOpacityStep;
    SetStrength(GetStrength() + static_cast<float>(steps) * step);
}

void TerrainBrushSettings::SetPaintLayer(uint32_t layer)
{
    m_PaintLayer = std::min(layer, Terrain::kMaxTerrainMaterialLayers - 1u);
    if (m_PinnedPaint && m_PaintLayer != m_PinnedLayer)
        ClearPin();
}

void TerrainBrushSettings::KeepToSurface(TerrainStrokeSurface surface)
{
    if (surface == TerrainStrokeSurface::Planet && m_Mode == TerrainBrushMode::Paint)
        SetMode(TerrainBrushMode::Raise);
}

bool TerrainBrushSettings::ApplyKey(uint32_t keyCode, TerrainStrokeSurface surface)
{
    if (keyCode == static_cast<uint32_t>(kPaintKey) && surface == TerrainStrokeSurface::Planet)
        return false;
    switch (keyCode)
    {
    case kRaiseKey: SetMode(TerrainBrushMode::Raise); return true;
    case kLowerKey: SetMode(TerrainBrushMode::Lower); return true;
    case kPaintKey: SetMode(TerrainBrushMode::Paint); return true;
    case kSmallerKey: StepRadius(-1); return true;
    case kLargerKey: StepRadius(1); return true;
    case kWeakerKey: StepStrength(-1); return true;
    case kStrongerKey: StepStrength(1); return true;
    default: return false;
    }
}

} // namespace GameEngine::Editor::SceneTools
