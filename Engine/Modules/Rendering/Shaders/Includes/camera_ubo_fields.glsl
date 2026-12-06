// CameraUBO std140 field list — the single GLSL source for the per-view camera
// block bound at set 0, binding 5 (224 B). Included INSIDE the block body so
// each consumer keeps its own instance name:
//
//     layout(set = 0, binding = 5) uniform CameraUBO {
//     #include "Includes/camera_ubo_fields.glsl"   // from Shaders/*.vert
//     } Cam;
//
// (Adapters in Shaders/Adapters/ include it as "../Includes/camera_ubo_fields.glsl".)
//
// The device-diagnostic fixtures ubo_nudge.vert / ubo_sample.frag deliberately
// keep a standalone copy — they are isolated UBO-binding smoke tests, not part
// of the render path this block feeds.
//
// The block holds no full-world field: positions are relative to the render origin, the eye's
// own sector. C++ mirror: the first kCameraDataGpuBytes of Rendering::CameraData.
    mat4 uP;
    // View and view-proj relative to the render origin, built on the CPU from the double eye.
    mat4 uVRel;
    mat4 uVPRel;
    ivec4 uRenderOriginSector; // xyz = render origin sector; w = sector size (meters)
    // Shadow pass data, zero for every other pass: xyz = the cascade's light direction in world
    // space; w < 0 selects the distance depth of an area-light shadow, and -w is its far plane.
    vec4 uShadowPass;
