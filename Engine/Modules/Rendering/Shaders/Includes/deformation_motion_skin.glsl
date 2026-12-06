// Last frame's skin pose for the composed motion variant of a skinned mesh (GE_MOTION_VECTORS, SKINNED,
// GE_INSTANCED). Include it before bone_palette.glsl.

#ifndef GE_DEFORMATION_MOTION_SKIN_GLSL
#define GE_DEFORMATION_MOTION_SKIN_GLSL

// Last frame's palette atlas ring, in the bone_palette.glsl layout.
layout(set = 0, binding = 58, std430) restrict readonly buffer DeformationMotionPrevBonePalette
{
    vec4 rows[];
} PrevBonePaletteAtlas;

// x = global instance index, y = bone-slot offset in PrevBonePaletteAtlas. Sorted by x, each x once.
// Mirrors Pipeline::PreviousSkinPose.
layout(set = 0, binding = 59, std430) restrict readonly buffer DeformationMotionPreviousSkinPoses
{
    uvec2 uMotionPreviousSkinPoses[];
} MotionPreviousSkinPoses;

#define GE_BONE_PALETTE_PREV_READABLE

// Binary search of the sorted list: true and the offset when the instance had a pose last frame.
bool ge_FindPreviousSkinPaletteOffset(uint instanceIndex, out uint offset)
{
    uint low = 0u;
    uint high = uint(MotionPreviousSkinPoses.uMotionPreviousSkinPoses.length());
    while (low < high)
    {
        uint middle = (low + high) / 2u;
        uvec2 pose = MotionPreviousSkinPoses.uMotionPreviousSkinPoses[middle];
        if (pose.x == instanceIndex)
        {
            offset = pose.y;
            return true;
        }
        if (pose.x < instanceIndex)
            low = middle + 1u;
        else
            high = middle;
    }
    offset = 0u;
    return false;
}

#endif // GE_DEFORMATION_MOTION_SKIN_GLSL
