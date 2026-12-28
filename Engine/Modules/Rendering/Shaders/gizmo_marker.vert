#version 450

// Editor gizmo markers (GizmoMarker): one instance is a solid cube or sphere on the world axes, generated from the
// vertex index. Positions are relative to the render origin, as in lines.vert.
layout(location = 0) in vec4 aMarker; // xyz = the center, w = the cube's half extent or the sphere's radius (meters)

layout(set = 0, binding = 5) uniform CameraUBO {
#include "Includes/camera_ubo_fields.glsl"
} cam;

layout(push_constant) uniform PC {
    vec4 uColor;
    vec4 uShape; // x = GizmoMarkerShape: 0 cube, 1 sphere
} pc;

layout(location = 0) out vec4 vColor;

// The sphere's tessellation: kGizmoSphereMarkerVertices restates kSphereRings * kSphereSegments * 6, and
// kGizmoCubeMarkerVertices the cube's 36. Change them together.
const int kSphereRings = 8;
const int kSphereSegments = 16;
const float kPi = 3.14159265;

// Corner `index` (0 to 5) of a quad's two triangles, as (u, v) in {0, 1}; arithmetic, not an indexed constant array.
vec2 QuadCorner(int index)
{
    float u = (index == 1 || index == 2 || index == 5) ? 1.0 : 0.0;
    float v = (index == 1 || index == 4 || index == 5) ? 1.0 : 0.0;
    return vec2(u, v);
}

vec3 SpherePoint(int quad, vec2 corner)
{
    float polar = kPi * (float(quad / kSphereSegments) + corner.y) / float(kSphereRings);
    float azimuth = 2.0 * kPi * (float(quad % kSphereSegments) + corner.x) / float(kSphereSegments);
    return vec3(sin(polar) * cos(azimuth), cos(polar), sin(polar) * sin(azimuth));
}

// The unit vector along axis `axis` (0 x, 1 y, 2 z).
vec3 UnitAxis(int axis)
{
    return vec3(axis == 0 ? 1.0 : 0.0, axis == 1 ? 1.0 : 0.0, axis == 2 ? 1.0 : 0.0);
}

// Face `quad` of the cube: its normal axis and side, and the two axes that span it.
vec3 CubePoint(int quad, vec2 corner)
{
    int axis = quad / 2;
    vec2 facePoint = corner * 2.0 - 1.0;
    return UnitAxis(axis) * (quad % 2 == 0 ? 1.0 : -1.0) + UnitAxis((axis + 1) % 3) * facePoint.x +
           UnitAxis((axis + 2) % 3) * facePoint.y;
}

void main()
{
    int quad = gl_VertexIndex / 6;
    vec2 corner = QuadCorner(gl_VertexIndex % 6);
    vec3 unitPoint = pc.uShape.x > 0.5 ? SpherePoint(quad, corner) : CubePoint(quad, corner);
    gl_Position = cam.uVPRel * vec4(aMarker.xyz + unitPoint * aMarker.w, 1.0);
    vColor = pc.uColor;
}
