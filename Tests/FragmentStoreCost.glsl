#version 460
// The passes of FragmentStoreCostGpuTests: full-target layers in one instanced draw (FRAGMENT_STORE_VERTEX), and a
// fragment that shades from a read-only buffer. FRAGMENT_STORE_SHADER picks how it declares and uses the marks.

#if defined(FRAGMENT_STORE_VERTEX)

layout(location = 0) flat out uint outLayer;

// Reverse-Z: instance 0 is the nearest layer, so each later instance fails the depth test where an earlier one drew.
void main()
{
    vec2 corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    outLayer = uint(gl_InstanceIndex);
    gl_Position = vec4(corner * 2.0 - 1.0, 1.0 - float(gl_InstanceIndex + 1) / 64.0, 1.0);
}

#else

// The shaders (mirror kShaderVariants in FragmentStoreCostGpuTests.cpp).
#define FRAGMENT_STORE_BASE 0
#define FRAGMENT_STORE_DECLARED 1
#define FRAGMENT_STORE_DECLARED_EARLY_TESTS 2

#if FRAGMENT_STORE_SHADER == FRAGMENT_STORE_DECLARED_EARLY_TESTS
layout(early_fragment_tests) in;
#endif

// Mirror FragmentStoreParams in FragmentStoreCostGpuTests.cpp.
layout(push_constant) uniform FragmentStoreParams
{
    uint UsesMarks; // 0: the branch that reads (base) or stores (other shaders) the pixel's mark does not run
    uint MarkMask;  // the marks hold MarkMask + 1 words
    uint TargetSide;
} pc;

layout(location = 0) flat in uint inLayer;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0, std430) readonly buffer ShadingInputs { vec4 inputs[]; };
// Besides the early tests above, the base shader differs from the others in this qualifier and the store below.
#if FRAGMENT_STORE_SHADER == FRAGMENT_STORE_BASE
layout(set = 0, binding = 1, std430) readonly buffer Marks { uint marks[]; };
#else
layout(set = 0, binding = 1, std430) buffer Marks { uint marks[]; };
#endif

// Mirror kShadingInputs - 1 in FragmentStoreCostGpuTests.cpp.
const uint kInputMask = 4095u;
const uint kReads = 16u;

void main()
{
    uvec2 pixel = uvec2(gl_FragCoord.xy);
    uint index = (pixel.x * 7u + pixel.y * 131u) & kInputMask;
    vec4 shade = vec4(0.0);
    // A chain of dependent reads, each index from the value before it.
    for (uint read = 0u; read < kReads; ++read)
    {
        vec4 value = inputs[index];
        shade = shade * 0.5 + value * value.wzyx;
        index = (index + uint(value.w * 64.0) + 1u) & kInputMask;
    }
    uint mark = (pixel.y * pc.TargetSide + pixel.x) & pc.MarkMask;
    if (pc.UsesMarks != 0u)
    {
#if FRAGMENT_STORE_SHADER == FRAGMENT_STORE_BASE
        shade.x += float(marks[mark]);
#else
        marks[mark] = inLayer + 1u;
#endif
    }
    // Alpha holds the layer, so a readback shows which layer each pixel kept.
    outColor = vec4(shade.xyz, float(inLayer) / 255.0);
}

#endif
