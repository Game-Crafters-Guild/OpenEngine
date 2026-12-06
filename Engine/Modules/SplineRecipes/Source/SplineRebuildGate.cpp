#include "SplineRecipes/SplineRebuildGate.h"

#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"

#include <cstring>

namespace GameEngine::SplineRecipes
{

bool SplineObservedInputs::operator==(const SplineObservedInputs& other) const
{
    return Valid == other.Valid && SplineVersion == other.SplineVersion &&
           DataIndex == other.DataIndex && DataGeneration == other.DataGeneration && Anchor == other.Anchor &&
           std::memcmp(FrameMatrix.Data(), other.FrameMatrix.Data(), sizeof(float32) * 16u) == 0;
}

SplineObservedInputs ObserveSpline(const SplineECS::SplineService& splineService,
                                   uint32 dataIndex,
                                   uint32 dataGeneration,
                                   const Mathematics::WorldPosition& anchor,
                                   const Mathematics::Matrix4x4& frameMatrix)
{
    SplineObservedInputs inputs;
    if (const auto* data = splineService.GetSplineData(SplineECS::SplineHandle(dataIndex, dataGeneration)))
    {
        inputs.SplineVersion = data->Version;
        inputs.Valid = data->IsValid();
    }
    inputs.DataIndex = dataIndex;
    inputs.DataGeneration = dataGeneration;
    inputs.Anchor = anchor;
    inputs.FrameMatrix = frameMatrix;
    return inputs;
}

} // namespace GameEngine::SplineRecipes
