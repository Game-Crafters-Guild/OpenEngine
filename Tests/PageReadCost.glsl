#version 460
// The passes of PageReadCostGpuTests: a full-screen triangle (PAGE_READ_VERTEX), and a fragment that reads one
// height of a paged field through cbt_page.glsl, or the same texel directly. PAGE_READ_FORM picks the fragment.
#extension GL_GOOGLE_include_directive : require

#if defined(PAGE_READ_VERTEX)

void main()
{
    vec2 corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}

#else

// The forms (mirror PageReadForm in PageReadCostGpuTests.cpp).
#define PAGE_READ_FLOOR 0
#define PAGE_READ_DIRECT 1
#define PAGE_READ_TABLE_IN_BUFFER 2
#define PAGE_READ_TABLE_IN_TEXTURE 3
#define PAGE_READ_TABLE_IN_TEXTURE_HEADER_IN_BUFFER 4

layout(location = 0) out float outHeight;

// Mirror PageReadParams in PageReadCostGpuTests.cpp.
layout(push_constant) uniform PageReadParams
{
    uint Pattern; // 0: a pixel reads its own level-0 texel; 1: the texel of a permutation of the pixels
    uint TargetSide;
    uint BufferBase; // the table buffer's region: its first word
    uint TableBase;  // the table texture's region: its first word
    uint FadeBase;   // the table texture's first slot fade
    uint SlotMultiplier;
    uint PagesPerSide;
    uint SlotsPerRow;
    uint Level0Samples;
} pc;

#include "cbt_page.glsl"

#if PAGE_READ_FORM == PAGE_READ_FLOOR

// The floor reads nothing: no form's cache tap is called.
float CBT_PageCacheBilinear(float texelX, float texelZ)
{
    return 0.0;
}

#else

layout(set = 0, binding = 0) uniform sampler2D uPageCache;

float CBT_PageCacheBilinear(float texelX, float texelZ)
{
    return textureLod(uPageCache, CBT_PageCacheUV(texelX, texelZ, vec2(textureSize(uPageCache, 0))), 0.0).r;
}

#endif

void CBT_PageUnresolved()
{
}

#if PAGE_READ_FORM == PAGE_READ_FLOOR || PAGE_READ_FORM == PAGE_READ_DIRECT

// No table: the field and the slot come from the parameters and the page index.
uint CBT_PageTableWord(uint index)
{
    return CBT_PAGE_NO_PAGE;
}

float CBT_PageSlotFade(uint slot)
{
    return 1.0;
}

CBTPageLevel CBT_PageLevelShape(uint level)
{
    return CBTPageLevel(0u, pc.PagesPerSide, pc.PagesPerSide, 0u);
}

CBTPageField PageReadField()
{
    return CBTPageField(pc.Level0Samples, pc.Level0Samples, 1u, pc.SlotsPerRow, 0u, 0u, 0u, 0u);
}

#else

#if PAGE_READ_FORM == PAGE_READ_TABLE_IN_BUFFER || PAGE_READ_FORM == PAGE_READ_TABLE_IN_TEXTURE_HEADER_IN_BUFFER

// The terrain fragment's taps (cbt_surface_pages.glsl): the words of a page-table ring slot in a storage buffer.
layout(std430, set = 0, binding = 1) readonly buffer PageTableWords
{
    uint Words[];
} gPageTable;

uint PageReadBufferWord(uint index)
{
    return gPageTable.Words[index];
}

#endif

#if PAGE_READ_FORM == PAGE_READ_TABLE_IN_TEXTURE || PAGE_READ_FORM == PAGE_READ_TABLE_IN_TEXTURE_HEADER_IN_BUFFER

// The table as one R32_UINT texture of 2^PAGE_READ_TABLE_WIDTH_SHIFT words a row: the header and the level shapes
// at the region's base, the entries after them, the fades at their own base.
#define PAGE_READ_TABLE_WIDTH_SHIFT 10u
#if PAGE_READ_FORM == PAGE_READ_TABLE_IN_TEXTURE
layout(set = 0, binding = 1) uniform usampler2D uPageTable;
#else
layout(set = 0, binding = 2) uniform usampler2D uPageTable;
#endif

uint PageReadTextureWord(uint index)
{
    uint mask = (1u << PAGE_READ_TABLE_WIDTH_SHIFT) - 1u;
    return texelFetch(uPageTable, ivec2(int(index & mask), int(index >> PAGE_READ_TABLE_WIDTH_SHIFT)), 0).r;
}

#endif

#if PAGE_READ_FORM == PAGE_READ_TABLE_IN_BUFFER

uint PageReadHeaderWord(uint word)
{
    return PageReadBufferWord(pc.BufferBase + word);
}

uint CBT_PageTableWord(uint index)
{
    return PageReadBufferWord(pc.BufferBase + CBT_PAGE_FADE_OFFSET + PageReadHeaderWord(4u) + index);
}

float CBT_PageSlotFade(uint slot)
{
    return uintBitsToFloat(PageReadBufferWord(pc.BufferBase + CBT_PAGE_FADE_OFFSET + slot));
}

#else

// The texture form reads its header from the texture; its arm reads the header from the buffer as today's form
// does, so the two differ by the header's reads only.
uint PageReadHeaderWord(uint word)
{
#if PAGE_READ_FORM == PAGE_READ_TABLE_IN_TEXTURE
    return PageReadTextureWord(pc.TableBase + word);
#else
    return PageReadBufferWord(pc.BufferBase + word);
#endif
}

uint CBT_PageTableWord(uint index)
{
    return PageReadTextureWord(pc.TableBase + CBT_PAGE_FADE_OFFSET + index);
}

float CBT_PageSlotFade(uint slot)
{
    return uintBitsToFloat(PageReadTextureWord(pc.FadeBase + slot));
}

#endif

CBTPageLevel CBT_PageLevelShape(uint level)
{
    uint at = CBT_PAGE_HEADER_WORDS + 4u * level;
    return CBTPageLevel(PageReadHeaderWord(at), PageReadHeaderWord(at + 1u), PageReadHeaderWord(at + 2u), 0u);
}

// The field from the region's header, as CBT_PageFieldOfFrame reads it.
CBTPageField PageReadField()
{
    return CBTPageField(PageReadHeaderWord(0u), PageReadHeaderWord(1u), PageReadHeaderWord(2u), PageReadHeaderWord(3u),
                        PageReadHeaderWord(5u), PageReadHeaderWord(6u), PageReadHeaderWord(7u), 0u);
}

#endif

// Odd, so pixel x PAGE_READ_PIXEL_PERMUTATION mod the pixel count (a power of two) is a permutation of the pixels.
#define PAGE_READ_PIXEL_PERMUTATION 2654435761u

void main()
{
    uint texelX = uint(gl_FragCoord.x);
    uint texelZ = uint(gl_FragCoord.y);
    if (pc.Pattern == 1u)
    {
        uint permuted =
            ((texelZ * pc.TargetSide + texelX) * PAGE_READ_PIXEL_PERMUTATION) & (pc.TargetSide * pc.TargetSide - 1u);
        texelX = permuted % pc.TargetSide;
        texelZ = permuted / pc.TargetSide;
    }
    CBTPageField field = PageReadField();
    CBTPagePoint point = CBT_PagePointAtUV((float(texelX) + 0.5) / float(pc.TargetSide),
                                           (float(texelZ) + 0.5) / float(pc.TargetSide), field);
#if PAGE_READ_FORM == PAGE_READ_FLOOR
    // The pattern's and the point's arithmetic, and a value that changes per pixel, with no read.
    outHeight = float(point.TexelZ * pc.Level0Samples + point.TexelX) + point.FractionX;
#elif PAGE_READ_FORM == PAGE_READ_DIRECT
    uint page = (point.TexelZ >> CBT_PAGE_OWNED_SHIFT) * pc.PagesPerSide + (point.TexelX >> CBT_PAGE_OWNED_SHIFT);
    uint slot = (page * pc.SlotMultiplier) & (pc.PagesPerSide * pc.PagesPerSide - 1u);
    outHeight = CBT_PageSampleSlot(point, 0u, slot, field);
#else
    outHeight = CBT_PageSamplePoint(point, 0.0, field);
#endif
}

#endif
