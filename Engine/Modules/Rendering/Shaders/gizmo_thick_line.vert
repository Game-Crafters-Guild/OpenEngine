#version 450

// Editor gizmo lines wider than one pixel (GizmoThickLine): one instance is one line, drawn as a quad of six
// vertices that faces the camera. Positions are relative to the render origin, as in lines.vert.
layout(location = 0) in vec4 aFrom; // xyz = the line's start, w = its half width before the distance scale (meters)
layout(location = 1) in vec4 aTo;   // xyz = the line's end, w = the power of the distance that scales the half width

layout(set = 0, binding = 5) uniform CameraUBO {
#include "Includes/camera_ubo_fields.glsl"
} cam;

layout(push_constant) uniform PC {
    vec4 uColor;
    vec4 uEye; // xyz = the eye, w = the distance that an orthographic view gives every line; 0 = perspective
} pc;

layout(location = 0) out vec4 vColor;

// The shortest cross(line, view) that gives the quad a direction: under it the line is a point or is seen end-on.
const float kDegenerateLengthSquared = 1.0e-8;

void main()
{
    vec3 view = (aFrom.xyz + aTo.xyz) * 0.5 - pc.uEye.xyz;
    vec3 across = cross(aTo.xyz - aFrom.xyz, view);
    float acrossLengthSquared = dot(across, across);

    float viewDistance = pc.uEye.w > 0.0 ? pc.uEye.w : length(view);
    float distanceScale = aTo.w == 0.0 ? 1.0 : (aTo.w == 1.0 ? viewDistance : sqrt(viewDistance));
    vec3 offset = vec3(0.0);
    if (acrossLengthSquared >= kDegenerateLengthSquared)
        offset = across * (aFrom.w * distanceScale / sqrt(acrossLengthSquared));

    // Two triangles: (from - offset, from + offset, to + offset) and (from - offset, to + offset, to - offset).
    bool atEnd = gl_VertexIndex == 2 || gl_VertexIndex == 4 || gl_VertexIndex == 5;
    bool onPlusSide = gl_VertexIndex == 1 || gl_VertexIndex == 2 || gl_VertexIndex == 4;
    vec3 position = (atEnd ? aTo.xyz : aFrom.xyz) + (onPlusSide ? offset : -offset);

    gl_Position = cam.uVPRel * vec4(position, 1.0);
    vColor = pc.uColor;
}
