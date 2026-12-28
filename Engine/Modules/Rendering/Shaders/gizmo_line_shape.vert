#version 450

// Editor gizmo line shapes (GizmoLineShape): a line list in shape units, drawn once for each instance. The instance
// places the shape relative to the render origin, as in lines.vert.
layout(location = 0) in vec3 aPoint;     // shape units
layout(location = 1) in vec4 aAxisX;     // xyz = the shape's x axis in meters, w = the center's x
layout(location = 2) in vec4 aAxisY;     // xyz = the shape's y axis in meters, w = the center's y
layout(location = 3) in vec4 aAxisZ;     // xyz = the shape's z axis in meters, w = the center's z
layout(location = 4) in vec4 aColor;

layout(set = 0, binding = 5) uniform CameraUBO {
#include "Includes/camera_ubo_fields.glsl"
} cam;

layout(push_constant) uniform PC {
    vec4 uColor; // multiplies the instance's color
} pc;

layout(location = 0) out vec4 vColor;

void main()
{
    vec3 center = vec3(aAxisX.w, aAxisY.w, aAxisZ.w);
    vec3 position = center + aAxisX.xyz * aPoint.x + aAxisY.xyz * aPoint.y + aAxisZ.xyz * aPoint.z;
    gl_Position = cam.uVPRel * vec4(position, 1.0);
    vColor = aColor * pc.uColor;
}
