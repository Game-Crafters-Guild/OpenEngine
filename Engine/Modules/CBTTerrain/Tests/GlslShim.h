#pragma once

// Minimal GLSL type + builtin shim, so a block of shader source can be compiled as C++ and
// exercised on the host. It serves every block that ExtractShaderBlock.cmake lifts verbatim out of
// the shipped shaders (grep GE_SHARED_ for the current set, across the terrain, grass and shared
// surface includes) and carries only what those blocks use, so an unfamiliar construct in a newly
// extracted block is expected to need a small addition here.
//
// It carries NO SWIZZLES, deliberately: `.xy` and `.rg` cannot be data members without union
// punning, and a shim that fakes them would be a second implementation of the thing under test.
// A block written to be extracted is written component-wise instead.
//
// The semantics that have to match, or the host result stops standing for the shader's:
//   * mat2 and mat4 are COLUMN-major, exactly as in GLSL: mat2(a, b, c, d) has columns (a, b) and (c, d).
//   * every scalar is float32. The shared block suffixes its float literals `f` so neither
//     compiler promotes an expression to double; an unsuffixed literal narrows and MSVC's C4244
//     turns it into a build error here, which is the intended signal.
//   * % on int is C++'s remainder, which is SPIR-V's OpSRem — the same operation GLSL emits, and
//     the same one GLSL leaves undefined for negative operands. Shader code that needs a total
//     residue does the fold itself; this shim does not paper over it.
//   * uint arithmetic wraps modulo 2^32 in both languages.

#include "Mathematics/MulAdd.h"
#include "Mathematics/Transcendental.h"

#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>

namespace GameEngine::GlslShim
{

using uint = std::uint32_t;

struct vec2;

struct ivec2
{
    int x = 0;
    int y = 0;

    ivec2() = default;
    ivec2(int inX, int inY) : x(inX), y(inY) {}
    explicit ivec2(const vec2& v); // GLSL ivec2(vec2): truncates toward zero

    friend ivec2 operator+(ivec2 a, ivec2 b) { return {a.x + b.x, a.y + b.y}; }
    friend bool operator==(ivec2 a, ivec2 b) { return a.x == b.x && a.y == b.y; }
    friend bool operator!=(ivec2 a, ivec2 b) { return !(a == b); }
};

struct uvec2
{
    uint x = 0u;
    uint y = 0u;

    uvec2() = default;
    uvec2(uint inX, uint inY) : x(inX), y(inY) {}
};

struct vec2
{
    float x = 0.0f;
    float y = 0.0f;

    vec2() = default;
    vec2(float inX, float inY) : x(inX), y(inY) {}
    explicit vec2(ivec2 v) : x(static_cast<float>(v.x)), y(static_cast<float>(v.y)) {}

    vec2& operator*=(float s)
    {
        x *= s;
        y *= s;
        return *this;
    }

    friend vec2 operator+(vec2 a, vec2 b) { return {a.x + b.x, a.y + b.y}; }
    friend vec2 operator-(vec2 a, vec2 b) { return {a.x - b.x, a.y - b.y}; }
    friend vec2 operator*(vec2 a, float s) { return {a.x * s, a.y * s}; }
    friend vec2 operator*(float s, vec2 a) { return {a.x * s, a.y * s}; }
    friend vec2 operator/(vec2 a, float s) { return {a.x / s, a.y / s}; }
    // GLSL broadcasts a scalar across the vector in the mixed forms. The tangent-normal decode
    // relies on it: `s.xy * 2.0f - 1.0f` subtracts 1 from BOTH components, not just x.
    friend vec2 operator-(vec2 a, float s) { return {a.x - s, a.y - s}; }
    friend vec2 operator+(vec2 a, float s) { return {a.x + s, a.y + s}; }
};

inline float dot(vec2 a, vec2 b) { return a.x * b.x + a.y * b.y; }
inline float length(vec2 v) { return std::sqrt(dot(v, v)); }

inline ivec2::ivec2(const vec2& v) : x(static_cast<int>(v.x)), y(static_cast<int>(v.y)) {}

// GLSL names a color's components r, g and b: each shares its storage with x, y or z.
struct vec3
{
    union
    {
        float x = 0.0f;
        float r;
    };
    union
    {
        float y = 0.0f;
        float g;
    };
    union
    {
        float z = 0.0f;
        float b;
    };

    vec3() = default;
    explicit vec3(float value) : x(value), y(value), z(value) {}
    vec3(float inX, float inY, float inZ) : x(inX), y(inY), z(inZ) {}
    vec3(vec2 xy, float inZ) : x(xy.x), y(xy.y), z(inZ) {}

    vec3& operator-=(float s)
    {
        x -= s;
        y -= s;
        z -= s;
        return *this;
    }
    vec3& operator*=(float s)
    {
        x *= s;
        y *= s;
        z *= s;
        return *this;
    }
};
inline float dot(const vec3& a, const vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline vec3 operator+(const vec3& a, const vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline vec3 operator-(const vec3& a, const vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline vec3 operator*(const vec3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline vec3 operator*(float s, const vec3& a) { return a * s; }
// GLSL broadcasts the scalar: the Fresnel term's `1.0f - F0` subtracts each component from 1.
inline vec3 operator-(float s, const vec3& a) { return {s - a.x, s - a.y, s - a.z}; }
// GLSL's vec3 * vec3 is component-wise.
inline vec3 operator*(const vec3& a, const vec3& b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline vec3 operator+(const vec3& a, float s) { return {a.x + s, a.y + s, a.z + s}; }
inline vec3 operator-(const vec3& a, float s) { return {a.x - s, a.y - s, a.z - s}; }
inline vec3 operator/(const vec3& a, float s) { return {a.x / s, a.y / s, a.z / s}; }
inline vec3 normalize(const vec3& v)
{
    const float len = std::sqrt(dot(v, v));
    // GLSL leaves normalize(0) undefined, so a shader that reaches it has a bug. Assert rather than
    // substitute a plausible value, for the same reason vec4::operator[] asserts on a bad index: a
    // silent fallback here would reproduce the bug as a believable number.
    assert(len > 0.0f);
    return {v.x / len, v.y / len, v.z / len};
}
inline vec3 mix(const vec3& a, const vec3& b, float t) { return a * (1.0f - t) + b * t; }
inline float mix(float a, float b, float t) { return a * (1.0f - t) + b * t; }
inline float length(const vec3& v) { return std::sqrt(dot(v, v)); }
inline vec3 cross(const vec3& a, const vec3& b)
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

// vec4 exists for the blend-selection block, whose whole point is dynamic component indexing:
// weights[i] both reads and WRITES, so operator[] returns a reference. GLSL indexes a vector with
// an int and leaves an out-of-range index undefined; this asserts instead, because a shader bug
// that silently read a neighbouring component would otherwise reproduce here as a plausible number.
//
// The components must stay adjacent and in declaration order for (&x)[i] to be the right component.
struct vec4
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 0.0f;

    vec4() = default;
    explicit vec4(float broadcast) : x(broadcast), y(broadcast), z(broadcast), w(broadcast) {}
    vec4(float inX, float inY, float inZ, float inW) : x(inX), y(inY), z(inZ), w(inW) {}
    // GLSL's vec4(vec3, float): how a sampled RGB texel reaches the tangent-normal decode.
    vec4(const vec3& xyz, float inW) : x(xyz.x), y(xyz.y), z(xyz.z), w(inW) {}

    float& operator[](int i)
    {
        assert(i >= 0 && i < 4);
        return (&x)[i];
    }
    float operator[](int i) const
    {
        assert(i >= 0 && i < 4);
        return (&x)[i];
    }

    friend vec4 operator/(const vec4& a, float s) { return {a.x / s, a.y / s, a.z / s, a.w / s}; }
};

struct mat2
{
    // Columns, as GLSL stores them.
    vec2 c0;
    vec2 c1;

    mat2() = default;
    mat2(float m00, float m01, float m10, float m11) : c0(m00, m01), c1(m10, m11) {}

    friend vec2 operator*(const mat2& m, vec2 v) { return {m.c0.x * v.x + m.c1.x * v.y, m.c0.y * v.x + m.c1.y * v.y}; }
};

struct mat3
{
    // Columns, as GLSL stores them: the constructor takes column 0 first.
    vec3 c0;
    vec3 c1;
    vec3 c2;

    mat3(float m00, float m01, float m02, float m10, float m11, float m12, float m20, float m21, float m22)
        : c0(m00, m01, m02), c1(m10, m11, m12), c2(m20, m21, m22)
    {
    }

    // GLSL mat3 * vec3: the columns weighted by the components.
    friend vec3 operator*(const mat3& m, const vec3& v) { return m.c0 * v.x + m.c1 * v.y + m.c2 * v.z; }
};

// COLUMN-major, as GLSL stores it: m[c] is column c and m[c][r] its row r, so a column-major float[16]
// (Mathematics::Matrix4x4::Data()) gives the columns in order. The columns must stay adjacent for (&c0)[i].
struct mat4
{
    vec4 c0;
    vec4 c1;
    vec4 c2;
    vec4 c3;

    mat4() = default;
    mat4(const vec4& column0, const vec4& column1, const vec4& column2, const vec4& column3)
        : c0(column0), c1(column1), c2(column2), c3(column3)
    {
    }

    vec4& operator[](int column)
    {
        assert(column >= 0 && column < 4);
        return (&c0)[column];
    }
    const vec4& operator[](int column) const
    {
        assert(column >= 0 && column < 4);
        return (&c0)[column];
    }

    // GLSL mat4 * vec4: the columns weighted by the components, summed from column 0.
    friend vec4 operator*(const mat4& matrix, const vec4& vector)
    {
        return {matrix.c0.x * vector.x + matrix.c1.x * vector.y + matrix.c2.x * vector.z + matrix.c3.x * vector.w,
                matrix.c0.y * vector.x + matrix.c1.y * vector.y + matrix.c2.y * vector.z + matrix.c3.y * vector.w,
                matrix.c0.z * vector.x + matrix.c1.z * vector.y + matrix.c2.z * vector.z + matrix.c3.z * vector.w,
                matrix.c0.w * vector.x + matrix.c1.w * vector.y + matrix.c2.w * vector.z + matrix.c3.w * vector.w};
    }
};

// GLSL fma() rounds once here, as the C++ code it mirrors does through Math::MulAdd.
inline float fma(float a, float b, float c) { return Math::MulAdd(a, b, c); }
inline float floor(float v) { return std::floor(v); }
inline vec2 floor(vec2 v) { return {std::floor(v.x), std::floor(v.y)}; }
inline float fract(float v) { return v - std::floor(v); }
inline vec2 fract(vec2 v) { return {fract(v.x), fract(v.y)}; }
inline float step(float edge, float v) { return v < edge ? 0.0f : 1.0f; }
// GLSL max(a, b) is `a < b ? b : a` — it returns a when either operand is NaN, unlike std::fmax.
inline float max(float a, float b) { return a < b ? b : a; }
// GLSL max(vec3, float) takes each component against the scalar.
inline vec3 max(const vec3& v, float s) { return {max(v.x, s), max(v.y, s), max(v.z, s)}; }
inline vec3 max(const vec3& a, const vec3& b) { return {max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)}; }
// GLSL max(vec4, vec4) takes each component pair.
inline vec4 max(const vec4& a, const vec4& b) { return {max(a.x, b.x), max(a.y, b.y), max(a.z, b.z), max(a.w, b.w)}; }
// GLSL min(a, b) is `b < a ? b : a`, the mirror of max, and likewise returns a on a NaN operand.
inline float min(float a, float b) { return b < a ? b : a; }
inline uint min(uint a, uint b) { return b < a ? b : a; }
inline int min(int a, int b) { return b < a ? b : a; }
inline int max(int a, int b) { return a < b ? b : a; }
// GLSL clamp(x, lo, hi) is min(max(x, lo), hi). It agrees with std::clamp on every finite input
// AND on NaN — both pass it through — which is what lets an extracted block be compared bit for
// bit against a std::clamp-based C++ mirror rather than approximately.
inline float clamp(float v, float lo, float hi) { return min(max(v, lo), hi); }
// GLSL clamp(vec2, vec2, vec2) clamps each component between its own bounds.
inline vec2 clamp(vec2 v, vec2 lo, vec2 hi) { return {clamp(v.x, lo.x, hi.x), clamp(v.y, lo.y, hi.y)}; }
inline vec3 clamp(const vec3& v, const vec3& lo, const vec3& hi)
{
    return {clamp(v.x, lo.x, hi.x), clamp(v.y, lo.y, hi.y), clamp(v.z, lo.z, hi.z)};
}
inline vec3 clamp(const vec3& v, float lo, float hi) { return {clamp(v.x, lo, hi), clamp(v.y, lo, hi), clamp(v.z, lo, hi)}; }
inline float distance(const vec3& a, const vec3& b) { return length(a - b); }
inline int clamp(int v, int lo, int hi) { return min(max(v, lo), hi); }
inline float sqrt(float v) { return std::sqrt(v); }
inline float pow(float x, float y) { return std::pow(x, y); }
inline vec3 pow(vec3 x, vec3 y) { return {pow(x.x, y.x), pow(x.y, y.y), pow(x.z, y.z)}; }
inline float ceil(float v) { return std::ceil(v); }
inline float log2(float v) { return std::log2(v); }
inline vec3 log2(const vec3& v) { return {std::log2(v.x), std::log2(v.y), std::log2(v.z)}; }
inline float exp2(float v) { return std::exp2(v); }
// GLSL smoothstep: the Hermite ramp over [edge0, edge1], clamped outside it.
inline float smoothstep(float edge0, float edge1, float x)
{
    const float t = clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
inline float acos(float v) { return std::acos(v); }
// GLSL has both arities: atan(y_over_x) is the principal value in [-pi/2, pi/2], atan(y, x) is the
// full-circle form Math::Atan2 computes. GLSL leaves atan(0, 0) undefined, so a block that can reach
// the origin guards the call instead of relying on Math::Atan2 answering 0 there.
inline float atan(float v) { return Math::Atan(v); }
inline float atan(float y, float x) { return Math::Atan2(y, x); }
inline int abs(int v) { return v < 0 ? -v : v; }
inline float abs(float v) { return std::fabs(v); }
// GLSL mod() is floored, unlike std::fmod which truncates. They agree only for a non-negative
// dividend, and the hex rotation feeds it negative angles.
inline float mod(float v, float m) { return v - m * std::floor(v / m); }
// sin, cos and atan are the engine's own: the CPU code that a block mirrors calls them, so both
// sides give the same bits.
inline float sin(float v) { return Math::Sin(v); }
inline vec2 sin(vec2 v) { return {Math::Sin(v.x), Math::Sin(v.y)}; }
inline float cos(float v) { return Math::Cos(v); }
// GLSL floatBitsToUint / uintBitsToFloat: bit-exact reinterpretation.
inline uint floatBitsToUint(float v) { return std::bit_cast<uint>(v); }
inline float uintBitsToFloat(uint v) { return std::bit_cast<float>(v); }
// GLSL unpackUnorm4x8: four unsigned bytes -> [0, 1] floats.
inline vec4 unpackUnorm4x8(uint p)
{
    constexpr float kInv255 = 1.0f / 255.0f;
    return {static_cast<float>(p & 0xFFu) * kInv255, static_cast<float>((p >> 8u) & 0xFFu) * kInv255,
            static_cast<float>((p >> 16u) & 0xFFu) * kInv255, static_cast<float>((p >> 24u) & 0xFFu) * kInv255};
}
// GLSL imulExtended: the 64-bit two's complement product of two ints, as its high and low words.
inline void imulExtended(int x, int y, int& msb, int& lsb)
{
    const std::int64_t product = static_cast<std::int64_t>(x) * static_cast<std::int64_t>(y);
    msb = static_cast<int>(product >> 32);
    lsb = static_cast<int>(static_cast<std::uint32_t>(product));
}

} // namespace GameEngine::GlslShim
