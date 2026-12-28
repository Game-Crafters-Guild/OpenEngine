// The per-material deformation margin both culling kernels widen an instance's
// sphere by (Rendering/Core/CullDeformationMargins.h). Include after
// `struct GPUInstance`, with GE_CULL_DEFORMATION_MARGIN_BINDING defined to the
// kernel's binding.
//
// The margin is a distance in the mesh's local space (the vertex modifier's
// @deformationEnvelope); a skinned row adds its pose reach (normalMatrixCol1.w,
// local metres). The transform's longest basis vector carries both to world
// space: R + (margin + reach) x largest axis scale, the axis scales being the
// lengths of the transform's columns. A row with no margin and no reach keeps R
// exactly. The scatter reads neither: level selection stays on boundingRadius.
layout(set = 0, binding = GE_CULL_DEFORMATION_MARGIN_BINDING, std430) restrict readonly buffer DeformationMarginBuffer {
    float deformationMargins[];
};

float DeformedCullRadius(GPUInstance instance)
{
    uint materialIndex = instance.materialIndex;
    float margin = materialIndex < uint(deformationMargins.length()) ? deformationMargins[materialIndex] : 0.0;
    float reach = max(margin, 0.0) + max(instance.normalMatrixCol1.w, 0.0);
    if (!(reach > 0.0))
        return instance.boundingRadius;
    float axisScale = max(length(instance.transform[0].xyz),
                          max(length(instance.transform[1].xyz), length(instance.transform[2].xyz)));
    return instance.boundingRadius + reach * axisScale;
}
