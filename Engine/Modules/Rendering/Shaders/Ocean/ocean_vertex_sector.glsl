// The sector path of an ocean vertex: the vertex modifier (ocean_vertex_modifier.glsl) and its probe
// (ocean_vertex_sector_probe.comp) call the same code. Requires the Cam block and Includes/vertex_output.glsl.

#ifndef GE_OCEAN_VERTEX_SECTOR_GLSL
#define GE_OCEAN_VERTEX_SECTOR_GLSL

#include "Includes/instance_sector.glsl"

// Hands `pos` (X and Z relative to the view's sector, a world Y) to the adapter in the sector (viewX, 0, viewZ),
// so the adapter makes the relative Y as fl(y - 1024k) once. vPosWS takes the modifier's own world position.
void OceanWriteVertexSectorPath(inout VertexOutput v, vec3 pos)
{
    ivec3 viewSector = ivec3(Cam.uRenderOriginSector.x, 0, Cam.uRenderOriginSector.z);
    v.useSector = true;
    v.sector = viewSector;
    v.position = pos;
    v.worldPosition = vec3(pos.x + float(viewSector.x) * GE_SECTOR_SIZE, pos.y,
                           pos.z + float(viewSector.z) * GE_SECTOR_SIZE);
    v.useWorldPosition = true;
}

#endif
