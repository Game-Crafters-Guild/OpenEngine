#ifndef GE_OCTAHEDRAL_FRAMES_GLSL
#define GE_OCTAHEDRAL_FRAMES_GLSL

// The frames of a far representation: an N x N octahedral grid of views over the whole sphere. Frame
// (column, row) looks from GE_OctDecode of its grid center, a direction in the model's frame (left-handed,
// +Y up) from the model's center toward the eye. The host tests lift the GE_SHARED block verbatim.

#include "octahedral_normal.glsl"

// GE_SHARED_OCTAHEDRAL_FRAMES_BEGIN
// Above this |forward.y| a frame takes +Z, not +Y, as the reference for its up axis.
const float kFarFrameUpReferenceLimit = 0.999f;

// The three frames that show a model seen along one direction, and their weights. The weights are
// barycentric in the frame grid: each is in [0, 1] and they sum to 1.
struct GE_FarFrameBlend
{
    ivec2 frame0;
    ivec2 frame1;
    ivec2 frame2;
    vec3 weights;
};

// The axes of a frame's view, left-handed: forward points from the eye toward the model.
struct GE_FarFrameAxes
{
    vec3 right;
    vec3 up;
    vec3 forward;
};

// The direction from the model's center toward the eye of frame (column, row) of a frameCount x
// frameCount grid.
vec3 GE_FarFrameDirection(ivec2 frame, int frameCount)
{
    float count = float(frameCount);
    return GE_OctDecode(vec2((float(frame.x) + 0.5f) / count, (float(frame.y) + 0.5f) / count));
}

// The frames and weights for a direction from the model's center toward the eye. frameCount >= 2.
// A direction in the half cell along the grid's edge takes the edge frames (the grid clamps).
GE_FarFrameBlend GE_FarFrameBlendFor(vec3 direction, int frameCount)
{
    vec2 encoded = GE_OctEncode(direction);
    float count = float(frameCount);
    float lastFrame = count - 1.0f;
    float gridX = clamp(encoded.x * count - 0.5f, 0.0f, lastFrame);
    float gridY = clamp(encoded.y * count - 0.5f, 0.0f, lastFrame);
    float cellX = min(floor(gridX), lastFrame - 1.0f);
    float cellY = min(floor(gridY), lastFrame - 1.0f);
    float fractionX = gridX - cellX;
    float fractionY = gridY - cellY;
    ivec2 cell = ivec2(int(cellX), int(cellY));

    GE_FarFrameBlend blend;
    if (fractionX + fractionY < 1.0f)
    {
        blend.frame0 = cell;
        blend.frame1 = cell + ivec2(1, 0);
        blend.frame2 = cell + ivec2(0, 1);
        blend.weights = vec3(1.0f - fractionX - fractionY, fractionX, fractionY);
    }
    else
    {
        blend.frame0 = cell + ivec2(1, 1);
        blend.frame1 = cell + ivec2(0, 1);
        blend.frame2 = cell + ivec2(1, 0);
        blend.weights = vec3(fractionX + fractionY - 1.0f, 1.0f - fractionX, 1.0f - fractionY);
    }
    return blend;
}

// The three frames of a blend as one float, for a flat varying: each frame's row * frameCount + column,
// in base kFarFramePackBase. For frameCount <= 16 the value is an exact integer below 2^24. OctahedralFramesTests
// asserts that kFarFormFrameCount^2 <= kFarFramePackBase.
const uint kFarFramePackBase = 256u;

float GE_FarPackFrames(GE_FarFrameBlend blend, int frameCount)
{
    uint index0 = uint(blend.frame0.y * frameCount + blend.frame0.x);
    uint index1 = uint(blend.frame1.y * frameCount + blend.frame1.x);
    uint index2 = uint(blend.frame2.y * frameCount + blend.frame2.x);
    return float(index0 + kFarFramePackBase * (index1 + kFarFramePackBase * index2));
}

// Frame `slot` (0, 1 or 2) of a value of GE_FarPackFrames. The value converts with uint() and no rounding
// term: above 2^23 a float holds only integers, and adding 0.5 rounds an odd value up to the next one.
ivec2 GE_FarUnpackFrame(float packed, int slot, int frameCount)
{
    uint code = uint(packed);
    uint divisor = slot == 0 ? 1u : (slot == 1 ? kFarFramePackBase : kFarFramePackBase * kFarFramePackBase);
    uint index = (code / divisor) % kFarFramePackBase;
    return ivec2(int(index % uint(frameCount)), int(index / uint(frameCount)));
}

// The view axes of the frame whose eye lies along `direction` (unit length).
GE_FarFrameAxes GE_FarFrameAxesFor(vec3 direction)
{
    GE_FarFrameAxes axes;
    axes.forward = direction * -1.0f;
    vec3 reference = abs(axes.forward.y) > kFarFrameUpReferenceLimit ? vec3(0.0f, 0.0f, 1.0f)
                                                                      : vec3(0.0f, 1.0f, 0.0f);
    axes.right = normalize(cross(reference, axes.forward));
    axes.up = cross(axes.forward, axes.right);
    return axes;
}

// A world direction in the model's frame. The columns are the instance's normal matrix,
// transpose(inverse(M)), so its transpose is inverse(M): the result holds for any scale.
vec3 GE_FarModelDirection(vec3 worldDirection, vec3 normalColumn0, vec3 normalColumn1, vec3 normalColumn2)
{
    return normalize(vec3(dot(normalColumn0, worldDirection), dot(normalColumn1, worldDirection),
                          dot(normalColumn2, worldDirection)));
}
// GE_SHARED_OCTAHEDRAL_FRAMES_END

#endif // GE_OCTAHEDRAL_FRAMES_GLSL
