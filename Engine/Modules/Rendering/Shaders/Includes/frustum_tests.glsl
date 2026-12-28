// Frustum tests over the six planes of Rendering::ExtractFrustumPlanes (left, right, bottom, top, near, far).
// A plane is (unit inward normal, d); p is inside when dot(n, p) + d >= 0. Reverse-Z: near = row3 - row2, far = row2.
// A sphere or box is culled only when wholly outside a plane.
#ifndef GE_FRUSTUM_TESTS_GLSL
#define GE_FRUSTUM_TESTS_GLSL

// The host tests compile this block as C++ (GlslShim.h): literals take `f` and no swizzles.
// GE_SHARED_FRUSTUM_TESTS_BEGIN
// Nonzero results participate in visibility history. The outer band keeps LOD
// selection and fades current without issuing a draw for an offscreen mesh.
const uint kVisibilityLodOnly = 2u;

uint SphereFrustumVisibility(vec3 center, float radius, float drawRadius, vec4 planes[6])
{
    uint visibility = 1u;
    for (int i = 0; i < 6; ++i)
    {
        vec4 plane = planes[i];
        float distanceToPlane = dot(center, vec3(plane.x, plane.y, plane.z)) + plane.w;
        if (distanceToPlane < -radius)
            return 0u;
        if (distanceToPlane < -drawRadius)
            visibility = kVisibilityLodOnly;
    }
    return visibility;
}

// The negation of Rendering::TestAabbFrustum. The box corner farthest along each normal decides:
// when that corner is outside, the whole box is.
bool AabbOutsideFrustum(vec3 boxMin, vec3 boxMax, vec4 planes[6])
{
    for (int i = 0; i < 6; ++i)
    {
        vec4 plane = planes[i];
        float x = plane.x >= 0.0f ? boxMax.x : boxMin.x;
        float y = plane.y >= 0.0f ? boxMax.y : boxMin.y;
        float z = plane.z >= 0.0f ? boxMax.z : boxMin.z;
        if (dot(vec3(plane.x, plane.y, plane.z), vec3(x, y, z)) + plane.w < 0.0f)
            return true;
    }
    return false;
}

// The six planes of Rendering::ExtractFrustumPlanes, in its order, from a column-major view-projection.
// They are not normalized, unlike the unit planes that the tests above take: a sign test reads them
// as they are, and SphereFrustumVisibility needs unit planes.
void FrustumPlanesFromViewProjection(mat4 viewProjection, out vec4 planes[6])
{
    vec4 column0 = viewProjection[0];
    vec4 column1 = viewProjection[1];
    vec4 column2 = viewProjection[2];
    vec4 column3 = viewProjection[3];
    planes[0] = vec4(column0.w + column0.x, column1.w + column1.x, column2.w + column2.x, column3.w + column3.x);
    planes[1] = vec4(column0.w - column0.x, column1.w - column1.x, column2.w - column2.x, column3.w - column3.x);
    planes[2] = vec4(column0.w + column0.y, column1.w + column1.y, column2.w + column2.y, column3.w + column3.y);
    planes[3] = vec4(column0.w - column0.y, column1.w - column1.y, column2.w - column2.y, column3.w - column3.y);
    planes[4] = vec4(column0.w - column0.z, column1.w - column1.z, column2.w - column2.z, column3.w - column3.z);
    planes[5] = vec4(column0.z, column1.z, column2.z, column3.z);
}
// GE_SHARED_FRUSTUM_TESTS_END

#endif
