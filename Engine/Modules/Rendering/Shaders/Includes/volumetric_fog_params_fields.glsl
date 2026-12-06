// The fields of the volumetric fog's parameter block (FogGpuParams in
// VolumetricFogRenderer.cpp mirrors them, std140). Declared by the VolumetricFog
// module's passes (volumetric_fog_common.glsl) and by the forward passes that fog
// what they draw (volumetric_fog_forward.glsl); the includer writes the block
// around them. Every position and matrix is relative to the view's render origin
// (RenderOrigin.h): the fog works in that frame and needs no origin of its own.
    mat4 uInvViewProj;
    mat4 uView;
    vec4 uCameraPos;
    vec4 uSunDirection;
    vec4 uSunColor;
    vec4 uAmbientColor; // rgb=flat-ambient fallback tint, w=IBL intensity scale
    vec4 uAlbedoDensity;
    vec4 uEmissionAnisotropy;
    vec4 uHeightParams; // x=baseHeight, y=heightFalloff, z=localLightHistoryPressure, w=isGlobal
    vec4 uNoiseParams;
    vec4 uNoiseVelocityTime;
    vec4 uNoiseChannelWeights;
    vec4 uDensityParams; // x=global noise threshold, y=threshold softness, z=orthographic, w=iblEnabled
    vec4 uVolumeParams;
    vec4 uGridParams;
    vec4 uJitterParams; // x=frame, y=historyValid, z=renderWidth, w=renderHeight
    vec4 uFogExtraParams; // x=compositeDepthBias, y=shadowBias, z=skyFade (far fog->sky feather), w=emissionGridActive
    mat4 uPrevViewProj; // the previous frame's, moved into this frame's render origin sector
    vec4 uPrevCameraPos; // the previous frame's eye, relative to this frame's render origin
    vec4 uNoiseOriginPhase; // xyz = fract(render origin / noise scale), the phase of the periodic density noise
    vec4 uIblUp; // xyz = the up the irradiance cube's sky and ground are read along (the sky bake eye's up, +Y on a flat planet)
