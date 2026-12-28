// EZ Tree wind vertex modifier.
// Native C++/GLSL integration derived from EZ-Tree authored wind options.
// EZ-Tree upstream: MIT License, Copyright (c) 2024 Daniel Greenheck.
//
// Each term of TreeWindPosition (Includes/tree_wind.glsl) is bounded by its largest weight.
// For W = length(windStrength.xyz), trunk .32 W, branch .35 W, flutter .34 x 1.45 W and
// lift .12 x .34 W sum to at most 1.204 W, regardless of direction.
// @deformationEnvelope 1.21 scaledBy=windStrength

#include "Includes/tree_wind.glsl"

vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return TreeWindPosition(position, Mat.uParams1, Mat.uParams2,
                            inst.deformationTimeSeconds, float(inst.instanceIndex));
}
