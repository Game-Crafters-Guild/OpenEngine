// The ocean's seabed cover of one view (Ocean/OceanSeabedVisibility.h OceanSeabedCover): the test that a bound lies
// where the water shows nothing of it to the view. Every input is in one frame (world, or relative to one origin).
#ifndef GE_OCEAN_SEABED_COVER_GLSL
#define GE_OCEAN_SEABED_COVER_GLSL

// The host tests compile this block as C++ (GlslShim.h): literals take `f` and no swizzles.
// GE_SHARED_OCEAN_SEABED_COVER_BEGIN
// The least eye-depth path under the floor to a point `depth` m of eye depth ahead and `drop` m under the eye, from a
// surface fragment that can read it: the fragment's ray drops at least drop / depth less `reachSlope` a meter of eye
// depth, and meets the surface no deeper than the floor, `aboveFloor` m under the eye. Negative when no ray drops.
float OceanSeabedCoverPointPath(float depth, float drop, float aboveFloor, float reachSlope)
{
    float rise = drop - reachSlope * depth;
    return rise > 0.0f ? depth - aboveFloor * depth / rise : -1.0f;
}

// True when every point of the box [lo, hi] under floorY that a surface fragment can read lies hiddenPathM of eye
// depth past it. The path rises with the drop and is concave in the eye depth, so the box's top bounds the box at its
// least and most eye depth; a read lies on a ray of the view, so no read is nearer than drop / steepestDrop (0: none).
bool OceanSeabedCoverHidesBox(vec3 eye, vec3 viewAxis, vec3 lo, vec3 hi, float floorY, float hiddenPathM,
                              float reachSlope, float steepestDrop)
{
    if (!(hiddenPathM > 0.0f) || !(hi.y < floorY) || !(eye.y > floorY))
        return false;
    float leastDepth = 3.0e38f;
    float mostDepth = -3.0e38f;
    for (int corner = 0; corner < 8; ++corner)
    {
        vec3 p = vec3((corner & 1) != 0 ? hi.x : lo.x, (corner & 2) != 0 ? hi.y : lo.y, (corner & 4) != 0 ? hi.z : lo.z);
        float depth = dot(viewAxis, p - eye);
        leastDepth = min(leastDepth, depth);
        mostDepth = max(mostDepth, depth);
    }
    if (!(mostDepth > 0.0f))
        return false;
    float drop = eye.y - hi.y;
    if (steepestDrop > 0.0f)
        leastDepth = max(leastDepth, drop / steepestDrop);
    if (leastDepth > mostDepth)
        return true; // no ray of the view meets the box
    if (!(leastDepth > 0.0f))
        return false;
    float aboveFloor = eye.y - floorY;
    return OceanSeabedCoverPointPath(leastDepth, drop, aboveFloor, reachSlope) >= hiddenPathM &&
           OceanSeabedCoverPointPath(mostDepth, drop, aboveFloor, reachSlope) >= hiddenPathM;
}
// GE_SHARED_OCEAN_SEABED_COVER_END

#endif
