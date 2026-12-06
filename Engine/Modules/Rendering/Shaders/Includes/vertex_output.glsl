// Shared struct for the extended vertex modifier contract.
// When HAS_VERTEX_OUTPUT_MODIFIER is defined, the vertex modifier implements:
//   void ModifyVertex(inout VertexOutput v, InstanceData inst);
// instead of the simple:
//   vec3 ModifyVertex(vec3 position, InstanceData inst);
// The extended modifier may take `inout InstanceData inst` to set inst.flags.
//
// The modifier takes full ownership of vertex inputs and fills position,
// normal, and UV from scratch. Used by terrain, water, and other procedural
// geometry that doesn't use standard mesh vertex attributes.

#ifndef GE_VERTEX_OUTPUT_GLSL
#define GE_VERTEX_OUTPUT_GLSL

struct VertexOutput
{
    vec3 position;   // position (local-space for standard path, world-space for vertex output modifiers; sector-local when useSector)
    vec3 normal;     // normal (local-space for standard path, world-space for vertex output modifiers)
    vec2 uv0;        // primary UV
    vec4 custom0;    // user-defined data passed to surface shader (e.g., terrain heightmap params)
    // With useSector, position is relative to this vertex's 1024 m sector and the adapter projects it
    // through GE_ClipFromSectorLocal (CBT terrain, the ocean). DefaultVertexOutput leaves it off, so a
    // modifier that does not set it (water, the CBT slots without a sector) projects through GE_ClipFromWorld.
    ivec3 sector;
    bool useSector;
    // The modifier's own world position for the fragment stage (vPosWS) on the sector path. The
    // recomposed sector + position loses the low bits of a world Y that is far from the sector's Y
    // origin. DefaultVertexOutput leaves it off; it has no effect when useSector is false.
    vec3 worldPosition;
    bool useWorldPosition;
#ifdef GE_USER_PARTICLE_BUFFER
    vec4 particleAnimation;
    mat3 particleBasis;
    // What an unlit particle's colour and emission are multiplied by: the reciprocal of the view's
    // exposure. 1 for lit particles, which stay scene-linear.
    float particleColorScale;
    // The near-camera fade of a sprite (particle_billboard.glsl), 1 for everything else. Already in
    // custom0.a; the surface also applies it where a blend draws colour regardless of alpha.
    float particleNearFade;
#endif
};

VertexOutput DefaultVertexOutput()
{
    VertexOutput v;
    v.position = vec3(0.0);
    v.normal = vec3(0.0, 1.0, 0.0);
    v.uv0 = vec2(0.0);
    v.custom0 = vec4(1.0);
    v.sector = ivec3(0);
    v.useSector = false;
    v.worldPosition = vec3(0.0);
    v.useWorldPosition = false;
#ifdef GE_USER_PARTICLE_BUFFER
    v.particleAnimation = vec4(0.0);
    v.particleBasis = mat3(1.0);
    v.particleColorScale = 1.0;
    v.particleNearFade = 1.0;
#endif
    return v;
}

// The world position that the fragment stage reads for a vertex on the sector path: the modifier's
// own when it sets one, else the sector + position that GE_ClipFromSectorLocal recomposed.
vec3 GE_SectorVertexWorldPosition(VertexOutput v, vec3 recomposedWorld)
{
    return v.useWorldPosition ? v.worldPosition : recomposedWorld;
}

#endif // GE_VERTEX_OUTPUT_GLSL
