#include "Ocean/OceanQuery.h"

#include "OceanQuerySector.h"
#include "OceanWaveSample.h"

namespace GameEngine::Ocean
{

OceanSurfaceSample SampleOceanSurfaceAnalytic(const OceanParamsGPU& params, const Mathematics::WorldPosition& point,
                                              float32 normalEpsilon)
{
    const OceanQuerySectorPoint split = SplitOceanQueryPoint(point);
    const OceanGerstnerSectorPhases phases =
        ComputeOceanGerstnerSectorPhases(params, split.SectorOriginX, split.SectorOriginZ);
    float32 height = params.SeaLevel;
    float32 normalX = 0.0f;
    float32 normalY = 1.0f;
    float32 normalZ = 0.0f;
    SampleOceanHeightAndNormal(params, phases, split.LocalX, split.LocalZ, height, normalX, normalY, normalZ,
                               normalEpsilon);
    OceanSurfaceSample sample =
        MakeOceanSurfaceSample(params, split, height, normalX, normalY, normalZ, OceanQuerySource::AnalyticGerstner);
    SampleOceanHorizontalDisplacement(params, phases, split.LocalX, split.LocalZ, sample.DisplacementWS[0],
                                      sample.DisplacementWS[2]);
    sample.PositionWS = ComposeOceanQueryPosition(split, split.LocalX + sample.DisplacementWS[0], height,
                                                  split.LocalZ + sample.DisplacementWS[2]);
    return sample;
}

void SampleOceanSurfaceAnalyticBatch(const OceanParamsGPU& params, const Mathematics::WorldPosition* points,
                                     uint32 count, OceanSurfaceSample* outSamples, float32 normalEpsilon)
{
    if (!points || !outSamples)
        return;
    for (uint32 i = 0; i < count; ++i)
        outSamples[i] = SampleOceanSurfaceAnalytic(params, points[i], normalEpsilon);
}

} // namespace GameEngine::Ocean
