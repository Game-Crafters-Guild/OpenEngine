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
    // When >= 0, the adapter writes this clip-space z in place of the projected one, so NDC depth is clipDepth / w:
    // a reverse-Z depth with no far plane. Only x, y and w come from the projection then. DefaultVertexOutput
    // sets -1 (keep the projected z).
    float clipDepth;
    // When >= 0 in a perspective view, the adapter raises the projected clip-space z to at least this value: a vertex
    // past the far plane keeps NDC depth minClipDepth / w > 0 and is not clipped, and a nearer vertex keeps its
    // projected z. An orthographic view ignores it. DefaultVertexOutput sets -1 (no floor).
    float minClipDepth;
#ifdef GE_USER_PARTICLE_BUFFER
    vec4 particleAnimation;
    mat3 particleBasis;
    // What an unlit particle's colour and emission are multiplied by: exposure^(weight - 1), the material's
    // Emissive Exposure Weight (GE_EmissiveExposureScale). 1 at weight 1 and for lit particles.
    float particleColorScale;
    // The factor a sprite's colour and emission take beyond its alpha for its near fade and its sub-pixel hold
    // (particle_vertex.glsl), 1 for everything else. The alpha already carries both.
    float particleColorFade;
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
    v.clipDepth = -1.0;
    v.minClipDepth = -1.0;
#ifdef GE_USER_PARTICLE_BUFFER
    v.particleAnimation = vec4(0.0);
    v.particleBasis = mat3(1.0);
    v.particleColorScale = 1.0;
    v.particleColorFade = 1.0;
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
