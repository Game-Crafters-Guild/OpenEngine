// The noise lattice of the flat cloud layer (atmospheric_cloud_layer.frag), fixed to the world. A position relative
// to the view's render origin over the lattice scale, plus the origin over the same scale: the origin term changes
// only with the view's sector, so the pattern does not step with the eye and holds across a sector crossing.

#ifndef GE_CLOUD_LAYER_LATTICE_GLSL
#define GE_CLOUD_LAYER_LATTICE_GLSL

// The horizontal lattice coordinate (x, z) of relPos, a position relative to a render origin at `origin` in world
// meters, for a lattice of `scale` meters per cell.
vec2 GE_CloudLayerLattice(vec3 relPos, vec3 origin, float scale)
{
    return vec2(relPos.x / scale + origin.x / scale, relPos.z / scale + origin.z / scale);
}

#endif // GE_CLOUD_LAYER_LATTICE_GLSL
