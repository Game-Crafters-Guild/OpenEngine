// Shared by the two steps of the terrain shadow bake. A line is a row of tiles: terrain_shadow_scan.comp writes the
// carry of every caster from each tile's start on, terrain_shadow_bake.comp scans each tile alone and adds the next
// tile's. barrier() orders `shared` memory alone, so the carries pass between the two dispatches.

layout(set = 0, binding = 0, std140) uniform TerrainShadowBakeParams
{
    // The grid in the terrain's local frame (its corner at the origin): GE_TerrainShadowGrid.
    vec4 uCenterTerrain;  // x, y = grid centre X, Z; z, w = terrain extent X, Z
    vec4 uSunTexel;       // x, y = sun horizontal direction X, Z; z = tan(elevation); w = texel (m)
    vec4 uRange;          // x = u of sample 0, y = v of line 0, z = samples per line, w = lines
    vec4 uBake;           // x = first line this dispatch bakes; y = metres per normalized height;
                          // z = tan of the sun disc's lower edge's elevation; w = the line past its last
    vec4 uCasters;        // x, y = the extent X, Z that casts (the authored size, inside the lattice)
};

// The height source: the height texture, or with GE_TERRAIN_SHADOW_PAGED the height page cache.
layout(set = 0, binding = 1) uniform sampler2D uHeight;

float gHeightScale = 1.0;
vec2 gTerrainSize = vec2(1.0);

vec2 GE_TerrainShadowReadClearance(vec2 gridCoord)
{
    return vec2(0.0); // the bake writes the map; it never reads it
}

float GE_TerrainShadowReadMapGround(vec2 gridCoord)
{
    return 0.0; // the bake writes the stored ground; it never reads it
}

#ifdef GE_TERRAIN_SHADOW_PAGED
#include "CBT/cbt_page.glsl"

// This frame's slot of the terrain's page-table ring, the one the CBT draw binds: the field's header,
// one CBTPageLevel per level, one arrival fade per cache slot, then the height table's words.
layout(std430, set = 0, binding = 4) readonly buffer TerrainShadowPageSlot
{
    uint uPageSlotWords[];
};

// cbt_page.glsl's taps over the slot, as the CBT draw defines them over its ring slot (cbt_layout.glsl).
uint CBT_PageTableWord(uint index)
{
    return uPageSlotWords[CBT_PAGE_FADE_OFFSET + uPageSlotWords[4u] + index];
}

float CBT_PageSlotFade(uint slot)
{
    return uintBitsToFloat(uPageSlotWords[CBT_PAGE_FADE_OFFSET + slot]);
}

// The draw's update counts the walks that find no page; the bake reads the same table.
void CBT_PageUnresolved()
{
}

CBTPageLevel CBT_PageLevelShape(uint level)
{
    uint at = CBT_PAGE_HEADER_WORDS + 4u * level;
    CBTPageLevel shape;
    shape.FirstEntry = uPageSlotWords[at];
    shape.PagesX = uPageSlotWords[at + 1u];
    shape.PagesZ = uPageSlotWords[at + 2u];
    shape.Pad = 0u;
    return shape;
}

float CBT_PageCacheBilinear(float texelX, float texelZ)
{
    return textureLod(uHeight, CBT_PageCacheUV(texelX, texelZ, vec2(textureSize(uHeight, 0))), 0.0).r;
}

CBTPageField PageFieldOfSlot()
{
    CBTPageField field;
    field.Level0SamplesX = uPageSlotWords[0];
    field.Level0SamplesZ = uPageSlotWords[1];
    field.LevelCount = uPageSlotWords[2];
    field.SlotsPerRow = uPageSlotWords[3];
    field.FloorLevel = uPageSlotWords[5];
    field.TierCount = uPageSlotWords[6];
    field.DirectoryOffset = uPageSlotWords[7];
    field.Pad = 0u;
    return field;
}

CBTPageField gPageField;

// The terrain's height at (x, z) in its local frame, clamped to its edge: CBT_SampleHeight's paged
// resolve at level 0 (the finest resident page, else its first resident ancestor) without the base.
float GE_TerrainShadowReadGround(float x, float z)
{
    vec2 terrainUV = clamp(vec2(x, z) / gTerrainSize, 0.0, 1.0);
    return CBT_PageSample(terrainUV.x, terrainUV.y, 0.0, gPageField) * gHeightScale;
}
#else
// The terrain's height at (x, z) in its local frame, clamped to its edge: CBT_SampleHeight's
// lattice sample (cbt_atlas.glsl CBT_LatticeTextureUV) without the base height.
float GE_TerrainShadowReadGround(float x, float z)
{
    vec2 dim = vec2(textureSize(uHeight, 0));
    vec2 terrainUV = clamp(vec2(x, z) / gTerrainSize, 0.0, 1.0);
    return textureLod(uHeight, (terrainUV * (dim - 1.0) + 0.5) / dim, 0.0).r * gHeightScale;
}
#endif

#define GE_TERRAIN_SHADOW_READS_TERRAIN 1
#include "Includes/terrain_shadow.glsl"

// A tile is as many samples of one line as the second step scans together; a line holds up to 4096 samples.
const uint kTileSamples = 64u;
const uint kTilesPerLine = 64u;

// Where the carry of tile `tile` of `line` lies: that of every caster from the tile's first sample on, seen from there.
uint CarrySlot(uint line, uint tile)
{
    return line * kTilesPerLine + tile;
}

// Sets up the height reads and returns the grid.
GE_TerrainShadowGrid BeginBake()
{
    gHeightScale = uBake.y;
    gTerrainSize = uCenterTerrain.zw;
#ifdef GE_TERRAIN_SHADOW_PAGED
    gPageField = PageFieldOfSlot();
#endif
    GE_TerrainShadowGrid g;
    g.CenterX = uCenterTerrain.x;
    g.CenterZ = uCenterTerrain.y;
    g.TerrainX = 0.0;
    g.TerrainZ = 0.0;
    // The caster test's extent: a tiled terrain casts inside its authored size, not its whole lattice.
    g.TerrainSizeX = uCasters.x;
    g.TerrainSizeZ = uCasters.y;
    g.SunX = uSunTexel.x;
    g.SunZ = uSunTexel.y;
    g.TanElevation = uSunTexel.z;
    g.Texel = uSunTexel.w;
    g.UMin = uRange.x;
    g.VMin = uRange.y;
    g.SamplesU = uRange.z;
    g.SamplesV = uRange.w;
    return g;
}

shared vec4 sCarry[256];

// The suffix maximum of `count` carries that lie `spacing` samples apart, in sCarry from `first`. Returns the one from
// `index` on, whose own carry is `carry`; sCarry[first + index] then holds the one from index + 1 on.
// Every thread moves by the same offset, so in each step one thread alone reads and writes a slot.
vec4 SuffixCarry(GE_TerrainShadowGrid g, uint first, uint index, uint count, uint spacing, vec4 carry)
{
    uint slot = index;
    sCarry[first + slot] = carry;
    barrier();
    for (uint offset = 1u; offset < count; offset <<= 1u)
    {
        slot = (slot + offset) % count;
        if (index + offset < count)
            carry = GE_TerrainShadowHigherCarry(
                carry, GE_TerrainShadowCarryDownwind(g, sCarry[first + slot], float(offset * spacing), uBake.z));
        sCarry[first + slot] = carry;
        barrier();
    }
    return carry;
}
