// Occlusion tests against the depth pyramid (View.HZB, reduced by hzb_reduce.glsl). Reverse-Z: a texel holds the
// farthest depth of its footprint, so a bound whose nearest point is in front of that depth can be visible.
// A test returns true when the bound can be visible: the caller keeps it.
#ifndef GE_HZB_TESTS_GLSL
#define GE_HZB_TESTS_GLSL

// The host tests compile this block as C++ (GlslShim.h): literals take `f` and no swizzles.
// GE_SHARED_HZB_TESTS_BEGIN
// `center` is in the frame of `viewMatrix`. `projMatrix` projected the depth that built `hzb`, which is sampled
// point-clamp at an explicit level below `mipCount`. A sphere that reaches the near plane is kept.
bool SpherePassesHzb(vec3 center, float radius, mat4 viewMatrix, mat4 projMatrix, float nearPlane, uint mipCount,
                     sampler2D hzb)
{
    // View space (LH, +Z forward).
    vec4 viewPosition = viewMatrix * vec4(center, 1.0f);
    vec3 viewCenter = vec3(viewPosition.x, viewPosition.y, viewPosition.z);
    float viewZ = viewCenter.z;

    // A sphere that reaches the near plane can reach behind the camera, where w <= 0 and the projection folds:
    // its bound is not reliable, so the sphere is kept.
    if (viewZ - radius <= nearPlane)
        return true;

    float projScaleX = projMatrix[0][0];
    float projScaleY = projMatrix[1][1];

    // Homogeneous projection: clip.w is viewZ for perspective and 1 for orthographic.
    vec4 clip = projMatrix * vec4(viewCenter, 1.0f);
    vec2 ndcCenter = vec2(clip.x, clip.y) / clip.w;

    // Orthographic bounds do not shrink with distance from the camera.
    float ndcRadiusX = radius * abs(projScaleX) / clip.w;
    float ndcRadiusY = radius * abs(projScaleY) / clip.w;

    vec2 ndcMin = clamp(ndcCenter - vec2(ndcRadiusX, ndcRadiusY), vec2(-1.0f, -1.0f), vec2(1.0f, 1.0f));
    vec2 ndcMax = clamp(ndcCenter + vec2(ndcRadiusX, ndcRadiusY), vec2(-1.0f, -1.0f), vec2(1.0f, 1.0f));

    // The UV rectangle takes the negative-viewport Y flip of the depth that built the pyramid.
    // The flip swaps min and max on the Y axis.
    float uvMinX = ndcMin.x * 0.5f + 0.5f;
    float uvMaxX = ndcMax.x * 0.5f + 0.5f;
    float uvMinY = 0.5f - 0.5f * ndcMax.y;
    float uvMaxY = 0.5f - 0.5f * ndcMin.y;

    // The level is ceil(log2) of the larger side of the rectangle in level-0 texels, so the rectangle covers one
    // or two texels of it. The level stops at the last level of the pyramid.
    ivec2 hzbSize = textureSize(hzb, 0);
    float rectWidth = (uvMaxX - uvMinX) * float(hzbSize.x);
    float rectHeight = (uvMaxY - uvMinY) * float(hzbSize.y);
    float largerSide = max(rectWidth, rectHeight);
    int mip = int(ceil(log2(max(largerSide, 1.0f))));
    mip = clamp(mip, 0, max(int(mipCount) - 1, 0));
    float lod = float(mip);

    // One read at each corner of the rectangle; the smallest value is the farthest occluder.
    float farthestDepth = textureLod(hzb, vec2(uvMinX, uvMinY), lod).x;
    farthestDepth = min(farthestDepth, textureLod(hzb, vec2(uvMaxX, uvMinY), lod).x);
    farthestDepth = min(farthestDepth, textureLod(hzb, vec2(uvMinX, uvMaxY), lod).x);
    farthestDepth = min(farthestDepth, textureLod(hzb, vec2(uvMaxX, uvMaxY), lod).x);

    // The nearest point of the sphere has the smallest view Z, so the largest reverse-Z depth.
    vec4 nearestClip = projMatrix * vec4(viewCenter.x, viewCenter.y, viewZ - radius, 1.0f);
    float nearestNdcZ = nearestClip.z / nearestClip.w;

    // Kept when the nearest point can be in front of the farthest occluder.
    return nearestNdcZ >= farthestDepth;
}
// GE_SHARED_HZB_TESTS_END

#endif
