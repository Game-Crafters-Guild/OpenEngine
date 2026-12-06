#pragma once

#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"

namespace GameEngine::Components {

struct SkyScalarDayKeys;

void ApplyHeightFogPreset(HeightFogEffect& effect, HeightFogPreset preset);

float ComputeHeightFogNightBlend(float timeOfDayHours);

void ApplyHeightFogTimeOfDay(HeightFogEffect& effect, float timeOfDayHours);
void ApplyHeightFogTimeOfDay(HeightFogEffect& effect, float timeOfDayHours, const SkyScalarDayKeys& dayKeyTimesHours);

void LerpHeightFogEffect(const HeightFogEffect& a, const HeightFogEffect& b, float t, HeightFogEffect& out);

} // namespace GameEngine::Components
