// ABI mirror: Particles/Rendering/ParticleRenderData.h (128 bytes, std430).
vec4 positionSize;
vec4 velocityAngle;
vec4 color;
vec4 axisX;
vec4 axisY;
vec4 axisZ;
vec4 animation;
uvec4 metadata; // material, alignment | geometry << 16, the sector packed in two words
