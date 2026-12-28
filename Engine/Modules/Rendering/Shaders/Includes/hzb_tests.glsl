// Occlusion tests against the depth pyramid (View.HZB, reduced by hzb_reduce.glsl). Reverse-Z: a texel holds the
// farthest depth of its footprint, so a bound whose nearest point is in front of that depth can be visible.
// A test returns true when the bound can be visible: the caller keeps it.
#ifndef GE_HZB_TESTS_GLSL
#define GE_HZB_TESTS_GLSL

// The host tests compile this block as C++ (GlslShim.h): literals take `f` and no swizzles.
// GE_SHARED_HZB_TESTS_BEGIN
// The slopes (axis / z) of the two planes through the eye that touch a sphere on one view axis, low then high.
// `axisCoord` and `viewZ` are the view-space center on that axis and on Z. The sphere is wholly in front of the
// eye (viewZ > radius), so both denominators are positive.
vec2 SphereTangentSlopes(float axisCoord, float viewZ, float radius)
{
    float root = sqrt(axisCoord * axisCoord + viewZ * viewZ - radius * radius);
    float low = (root * axisCoord - radius * viewZ) / (root * viewZ + radius * axisCoord);
    float high = (root * axisCoord + radius * viewZ) / (root * viewZ - radius * axisCoord);
    return vec2(low, high);
}

// True when a bound whose rectangle in pyramid UV (v down) is [uvMin, uvMax] and whose nearest reverse-Z depth is
// `nearestDepth` can be in front of the farthest depth under that rectangle. `hzb` is read with texelFetch at an
// explicit level below `mipCount`.
bool RectPassesHzb(vec2 uvMin, vec2 uvMax, float nearestDepth, uint mipCount, sampler2D hzb)
{
    // The rectangle in level-0 texels, half a texel wider on each side: the temporal jitter moves the depth that
    // built the pyramid by up to half a texel from the unjittered projection that culls.
    ivec2 hzbSize = textureSize(hzb, 0);
    int texelMinX = clamp(int(floor(clamp(uvMin.x, 0.0f, 1.0f) * float(hzbSize.x) - 0.5f)), 0, hzbSize.x - 1);
    int texelMaxX = clamp(int(floor(clamp(uvMax.x, 0.0f, 1.0f) * float(hzbSize.x) + 0.5f)), 0, hzbSize.x - 1);
    int texelMinY = clamp(int(floor(clamp(uvMin.y, 0.0f, 1.0f) * float(hzbSize.y) - 0.5f)), 0, hzbSize.y - 1);
    int texelMaxY = clamp(int(floor(clamp(uvMax.y, 0.0f, 1.0f) * float(hzbSize.y) + 0.5f)), 0, hzbSize.y - 1);

    // Texel i of level k holds level-0 texels [i * 2^k, (i + 1) * 2^k), and the last texel of a level also holds
    // the rest of an extent that is not a power of two. The level is the smallest one at which the rectangle
    // touches at most two texels on each axis. The level stops at the last level of the pyramid.
    int lastLevel = max(int(mipCount) - 1, 0);
    int level = 0;
    while (level < lastLevel && ((texelMaxX >> level) - (texelMinX >> level) > 1 ||
                                 (texelMaxY >> level) - (texelMinY >> level) > 1))
        level++;
    ivec2 levelSize = textureSize(hzb, level);
    int levelMinX = min(texelMinX >> level, levelSize.x - 1);
    int levelMaxX = min(texelMaxX >> level, levelSize.x - 1);
    int levelMinY = min(texelMinY >> level, levelSize.y - 1);
    int levelMaxY = min(texelMaxY >> level, levelSize.y - 1);

    // One read at each corner of the rectangle; the smallest value is the farthest occluder.
    float farthestDepth = texelFetch(hzb, ivec2(levelMinX, levelMinY), level).x;
    farthestDepth = min(farthestDepth, texelFetch(hzb, ivec2(levelMaxX, levelMinY), level).x);
    farthestDepth = min(farthestDepth, texelFetch(hzb, ivec2(levelMinX, levelMaxY), level).x);
    farthestDepth = min(farthestDepth, texelFetch(hzb, ivec2(levelMaxX, levelMaxY), level).x);
    return nearestDepth >= farthestDepth;
}

// `center` is in the frame of `viewMatrix`. `projMatrix` projected the depth that built `hzb`.
// A sphere that reaches the near plane is kept.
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

    float ndcMinX;
    float ndcMaxX;
    float ndcMinY;
    float ndcMaxY;
    if (projMatrix[2][3] != 0.0f)
    {
        // Perspective: the rectangle spans the planes that touch the sphere. It encloses the sphere at every
        // angle from the view axis. A slope s on X is at NDC ndcCenter.x + projScaleX * (s - x / z), and Y alike.
        vec2 slopesX = SphereTangentSlopes(viewCenter.x, viewZ, radius);
        vec2 slopesY = SphereTangentSlopes(viewCenter.y, viewZ, radius);
        float lowX = ndcCenter.x + projScaleX * (slopesX.x - viewCenter.x / viewZ);
        float highX = ndcCenter.x + projScaleX * (slopesX.y - viewCenter.x / viewZ);
        float lowY = ndcCenter.y + projScaleY * (slopesY.x - viewCenter.y / viewZ);
        float highY = ndcCenter.y + projScaleY * (slopesY.y - viewCenter.y / viewZ);
        ndcMinX = min(lowX, highX);
        ndcMaxX = max(lowX, highX);
        ndcMinY = min(lowY, highY);
        ndcMaxY = max(lowY, highY);
    }
    else
    {
        // Orthographic bounds do not shrink with distance from the camera.
        float ndcRadiusX = radius * abs(projScaleX) / clip.w;
        float ndcRadiusY = radius * abs(projScaleY) / clip.w;
        ndcMinX = ndcCenter.x - ndcRadiusX;
        ndcMaxX = ndcCenter.x + ndcRadiusX;
        ndcMinY = ndcCenter.y - ndcRadiusY;
        ndcMaxY = ndcCenter.y + ndcRadiusY;
    }

    // The UV rectangle takes the negative-viewport Y flip of the depth that built the pyramid.
    // The flip swaps min and max on the Y axis.
    vec2 uvMin = vec2(ndcMinX * 0.5f + 0.5f, 0.5f - 0.5f * ndcMaxY);
    vec2 uvMax = vec2(ndcMaxX * 0.5f + 0.5f, 0.5f - 0.5f * ndcMinY);

    // The nearest point of the sphere has the smallest view Z, so the largest reverse-Z depth.
    vec4 nearestClip = projMatrix * vec4(viewCenter.x, viewCenter.y, viewZ - radius, 1.0f);
    float nearestNdcZ = nearestClip.z / nearestClip.w;
    return RectPassesHzb(uvMin, uvMax, nearestNdcZ, mipCount, hzb);
}
// GE_SHARED_HZB_TESTS_END

#endif
