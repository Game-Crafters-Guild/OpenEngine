// The normal of a steep terrain face as the fragment reads it, run on the host through GlslShim.h: the surface pages'
// steep-face blend (cbt_surface.glsl, GE_SHARED_STEEP_FACE_NORMAL) and the level-0 normal map's texel
// (cbt_atlas.glsl, GE_SHARED_TERRAIN_NORMAL_TEXEL). The face is a round plateau on a lattice. A surface page stores
// its baked normal's x and z in 8 bits; the level-0 map stores the texel of its baked slope in float16.

#include <gtest/gtest.h>

#include "GlslShim.h"
#include "Mathematics/Angle.h"
#include "Mathematics/HalfFloat.h"
#include "Terrain/Heightfield.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace
{
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;

namespace Shader
{
using GameEngine::GlslShim::max;
using GameEngine::GlslShim::mix;
using GameEngine::GlslShim::normalize;
using GameEngine::GlslShim::smoothstep;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;
#include "CBTTerrainNormalTexelExtracted.h"
#include "CBTSteepFaceNormalExtracted.h"
} // namespace Shader

using GameEngine::Mathematics::ToDegrees;
using GameEngine::Mathematics::ToRadians;

// The plateau: 200 m high inside a 60 m radius, with a 10 m smoothstep falloff outside it (the modifier
// volume's shape weight). Its steepest slope is atan(1.5 x 200 / 10) = 88.1 degrees.
constexpr float kPlateauHeightM = 200.0f;
constexpr float kPlateauRadiusM = 60.0f;
constexpr float kPlateauFalloffM = 10.0f;
constexpr int kLatticeHalf = 210;

// The arc the tests read: 40 m of the face at its mid height, sampled every 0.125 m from 20 degrees
// round from +X, so the arc crosses the lattice at every angle between 20 and 58 degrees.
constexpr float kArcLengthM = 40.0f;
constexpr float kArcStepM = 0.125f;
constexpr float kArcStartRadians = ToRadians(20.0f);

enum class StoredNormal
{
    PageBytes,  // a surface page: the normal's x and z as unsigned bytes
    MapFloat16, // the level-0 normal map: the texel of the slope (CBT_EncodeTerrainNormal) as float16
};

float PlateauHeight(float x, float z, float falloffM)
{
    const float distanceFromEdge = kPlateauRadiusM - std::sqrt(x * x + z * z);
    if (distanceFromEdge > 0.0f)
        return kPlateauHeightM;
    const float t = std::clamp(1.0f + distanceFromEdge / falloffM, 0.0f, 1.0f);
    return kPlateauHeightM * t * t * (3.0f - 2.0f * t);
}

float StoreAndLoad(float value, StoredNormal format)
{
    if (format == StoredNormal::MapFloat16)
        return GameEngine::Mathematics::HalfToFloat(GameEngine::Mathematics::FloatToHalf(value));
    constexpr float kByteMax = 255.0f;
    const float byte = std::round(std::clamp(value * 0.5f + 0.5f, 0.0f, 1.0f) * kByteMax);
    return byte / kByteMax * 2.0f - 1.0f;
}

// A plateau's lattice: its sample spacing in meters, and the height scale that turns a stored height into meters
// (the terrain's HeightScale; the heightfield holds heights divided by it).
struct Lattice
{
    float SpacingM;
    float HeightScale;
};

constexpr Lattice kMeterLattice{1.0f, 1.0f};

// The plateau's lattice, its baked normals as stored, and the two normals of a point on it.
class SteepFace
{
public:
    SteepFace(StoredNormal format, Lattice lattice, float falloffM = kPlateauFalloffM)
        : m_Format(format), m_Lattice(lattice), m_Field(kSide, kSide), m_StoredX(kSide * kSide),
          m_StoredZ(kSide * kSide)
    {
        for (int32_t z = 0; z < kSideIndices; ++z)
            for (int32_t x = 0; x < kSideIndices; ++x)
                m_Field.SetSample(static_cast<uint32_t>(x), static_cast<uint32_t>(z),
                                  PlateauHeight(WorldOf(x), WorldOf(z), falloffM) / m_Lattice.HeightScale);
        for (int32_t z = 0; z < kSideIndices; ++z)
        {
            for (int32_t x = 0; x < kSideIndices; ++x)
            {
                const vec2 stored = StoredTexel(x, z);
                m_StoredX[z * kSide + x] = StoreAndLoad(stored.x, format);
                m_StoredZ[z * kSide + x] = StoreAndLoad(stored.y, format);
            }
        }
    }

    // The world coordinate of lattice index `index`, and the index of the lattice point nearest world `w`.
    float WorldOf(int32_t index) const { return static_cast<float>(index - kLatticeHalf) * m_Lattice.SpacingM; }
    int32_t NearestIndex(float w) const { return static_cast<int32_t>(std::lround(LatticeOf(w))); }

    // The slope (dh/dx, dh/dz) and the normal that the terrain bakes at lattice point (x, z), in float. The
    // level-0 map's bake divides the spacing by the height scale (GenerateNormalmapFromHeightfield).
    vec2 BakedSlope(int32_t x, int32_t z) const
    {
        const float spacing = m_Lattice.SpacingM / m_Lattice.HeightScale;
        const auto slope = m_Field.ComputeSlopeWithNeighbor(x, z, spacing, spacing, nullptr, nullptr, nullptr, nullptr);
        return vec2(slope.x, slope.y);
    }
    vec3 BakedNormal(int32_t x, int32_t z) const
    {
        const float spacing = m_Lattice.SpacingM / m_Lattice.HeightScale;
        const auto normal = m_Field.ComputeNormal(x, z, spacing, spacing);
        return vec3(normal.x, normal.y, normal.z);
    }

    // The map normal at world (x, z), as the fragment reads it: a page's bilinear x and z with y rebuilt, or the
    // level-0 map's bilinear texel decoded (CBT_DecodeTerrainNormal).
    vec3 MapNormal(float x, float z) const
    {
        const float sx = Bilinear(m_StoredX, x, z);
        const float sz = Bilinear(m_StoredZ, x, z);
        if (m_Format == StoredNormal::MapFloat16)
            return Shader::CBT_DecodeTerrainNormal(vec2(sx, sz));
        const float ny = std::sqrt(std::max(1.0f - sx * sx - sz * sz, 0.0f));
        return Shader::normalize(vec3(sx, ny, sz));
    }

    StoredNormal Format() const { return m_Format; }

    // The height normal at world (x, z): the shader's difference of the bilinear heights one sample to each side.
    vec3 HeightNormal(float x, float z) const
    {
        const float step = m_Lattice.SpacingM;
        return Shader::CBT_HeightCrossNormal(Height(x + step, z), Height(x - step, z), Height(x, z + step),
                                             Height(x, z - step), 2.0f * step, 2.0f * step, m_Lattice.HeightScale);
    }

private:
    static constexpr uint32_t kSide = 2 * kLatticeHalf + 1;
    static constexpr int32_t kSideIndices = static_cast<int32_t>(kSide);

    // What lattice point (x, z) stores before its rounding: a page the normal's x and z, the level-0 map the texel
    // of the slope.
    vec2 StoredTexel(int32_t x, int32_t z) const
    {
        if (m_Format == StoredNormal::MapFloat16)
            return Shader::CBT_EncodeTerrainNormal(BakedSlope(x, z));
        const vec3 normal = BakedNormal(x, z);
        return vec2(normal.x, normal.z);
    }

    float LatticeOf(float w) const { return w / m_Lattice.SpacingM + static_cast<float>(kLatticeHalf); }

    float Bilinear(const std::vector<float>& field, float x, float z) const
    {
        const float lx = LatticeOf(x);
        const float lz = LatticeOf(z);
        const auto cx = static_cast<uint32_t>(std::floor(lx));
        const auto cz = static_cast<uint32_t>(std::floor(lz));
        const float fx = lx - static_cast<float>(cx);
        const float fz = lz - static_cast<float>(cz);
        const float h00 = field[cz * kSide + cx];
        const float h10 = field[cz * kSide + cx + 1];
        const float h01 = field[(cz + 1) * kSide + cx];
        const float h11 = field[(cz + 1) * kSide + cx + 1];
        const float bottom = h00 + (h10 - h00) * fx;
        const float top = h01 + (h11 - h01) * fx;
        return bottom + (top - bottom) * fz;
    }

    // The stored height at world (x, z): bilinear, in meters divided by the height scale.
    float Height(float x, float z) const
    {
        return m_Field.SampleBilinear(LatticeOf(x) / static_cast<float>(kSide - 1),
                                      LatticeOf(z) / static_cast<float>(kSide - 1));
    }

    StoredNormal m_Format;
    Lattice m_Lattice;
    GameEngine::Terrain::HeightfieldData m_Field;
    std::vector<float> m_StoredX;
    std::vector<float> m_StoredZ;
};

float TiltDegrees(const vec3& normal)
{
    return ToDegrees(std::acos(std::clamp(normal.y, -1.0f, 1.0f)));
}

float DegreesApart(const vec3& a, const vec3& b)
{
    return ToDegrees(std::acos(std::clamp(a.x * b.x + a.y * b.y + a.z * b.z, -1.0f, 1.0f)));
}

// The shading normal as the fragment forms it: the level-0 map's normal alone; a page's map normal alone at weight 0,
// else its blend with the height normal.
vec3 ShadingNormal(const SteepFace& face, float x, float z)
{
    const vec3 map = face.MapNormal(x, z);
    if (face.Format() == StoredNormal::MapFloat16)
        return map;
    const float weight = Shader::CBT_SteepFaceWeight(map.y);
    if (weight <= 0.0f)
        return map;
    return Shader::CBT_SteepFaceNormal(map, face.HeightNormal(x, z), weight);
}

// The tilt of the shading normal along the arc of the face at mid height: its largest minus its smallest.
float TiltSpreadAlongTheFace(StoredNormal format)
{
    const SteepFace face(format, kMeterLattice);
    const float radius = kPlateauRadiusM + 0.5f * kPlateauFalloffM;
    float lowest = 90.0f;
    float highest = 0.0f;
    for (float s = 0.0f; s < kArcLengthM; s += kArcStepM)
    {
        const float angle = kArcStartRadians + s / radius;
        const float tilt = TiltDegrees(ShadingNormal(face, radius * std::cos(angle), radius * std::sin(angle)));
        lowest = std::min(lowest, tilt);
        highest = std::max(highest, tilt);
    }
    return highest - lowest;
}

// A smooth round face has one tilt at one height. The stored x and z put the rebuilt y on a coarse grid
// near 90 degrees, so a map-shaded face swings by degrees from one texel column to the next (about 5
// degrees from the page bytes, 0.7 degrees from float16): a stripe for each column.
constexpr float kMaxTiltSpreadDegrees = 0.25f;

TEST(CBTSteepFaceNormal, ARoundSteepFaceFromSurfacePagesShadesWithOneTiltAlongItsColumns)
{
    EXPECT_LT(TiltSpreadAlongTheFace(StoredNormal::PageBytes), kMaxTiltSpreadDegrees);
}

TEST(CBTSteepFaceNormal, ARoundSteepFaceFromTheUnifiedMapShadesWithOneTiltAlongItsColumns)
{
    EXPECT_LT(TiltSpreadAlongTheFace(StoredNormal::MapFloat16), kMaxTiltSpreadDegrees);
}

// A steep face's shading normal points as the baked normal does, at a spacing and a height scale other than 1,
// on every side of the face: a flipped axis lights the wrong side of a cliff, and a wrong scale changes its tilt.
TEST(CBTSteepFaceNormal, ASteepFacePointsAsTheBakeAtAnySpacingAndHeightScale)
{
    constexpr Lattice kCoarseLattice{2.5f, 400.0f};
    constexpr float kMaxDegreesFromTheBake = 0.25f;
    const SteepFace face(StoredNormal::MapFloat16, kCoarseLattice);
    const float radius = kPlateauRadiusM + 0.5f * kPlateauFalloffM;
    for (int tenths = 0; tenths < 3600; ++tenths)
    {
        const float angle = ToRadians(static_cast<float>(tenths) * 0.1f);
        const int32_t x = face.NearestIndex(radius * std::cos(angle));
        const int32_t z = face.NearestIndex(radius * std::sin(angle));
        const vec3 baked = face.BakedNormal(x, z);
        ASSERT_GT(TiltDegrees(baked), 80.0f) << "the point is not on the face";
        EXPECT_LT(DegreesApart(ShadingNormal(face, face.WorldOf(x), face.WorldOf(z)), baked), kMaxDegreesFromTheBake)
            << "at " << static_cast<float>(tenths) * 0.1f << " degrees round from +X";
    }
}

// The level-0 map read between its texels points as the drawn surface does, on faces of 65 to 88 degrees and from the
// top of each face to its foot: a filtered texel is the slope of the bilinear heights, so the read is the height
// normal (CBT_HeightCrossNormal of the bilinear heights one sample to each side) to within float16.
TEST(CBTSteepFaceNormal, TheLevel0MapReadsTheHeightNormalBetweenItsTexels)
{
    constexpr float kMaxDegreesFromTheHeights = 0.05f;
    constexpr float kRadiansPerStep = 0.0037f;
    for (const float steepestDegrees : {65.0f, 80.0f, 85.0f, 88.0f})
    {
        const float falloffM = 1.5f * kPlateauHeightM / std::tan(ToRadians(steepestDegrees));
        const SteepFace face(StoredNormal::MapFloat16, kMeterLattice, falloffM);
        float worst = 0.0f;
        for (const float across : {0.2f, 0.35f, 0.5f, 0.65f, 0.8f})
        {
            const float radius = kPlateauRadiusM + across * falloffM;
            for (int step = 0; step < 400; ++step)
            {
                const float angle = kArcStartRadians + static_cast<float>(step) * kRadiansPerStep;
                const float x = radius * std::cos(angle);
                const float z = radius * std::sin(angle);
                worst = std::max(worst, DegreesApart(face.MapNormal(x, z), face.HeightNormal(x, z)));
            }
        }
        EXPECT_LT(worst, kMaxDegreesFromTheHeights) << "the " << steepestDegrees << "-degree face";
    }
}

// A map normal at 60 degrees or gentler takes no share of the heights: the fragment reads no height and
// keeps the map normal bit for bit.
TEST(CBTSteepFaceNormal, GentleGroundTakesNoShareOfTheHeights)
{
    int checked = 0;
    for (int tenths = 0; tenths <= 600; ++tenths)
    {
        const float up = std::cos(ToRadians(static_cast<float>(tenths) * 0.1f));
        if (up < Shader::kCBTSteepFaceStartUp)
            continue;
        EXPECT_EQ(Shader::CBT_SteepFaceWeight(up), 0.0f) << "slope " << static_cast<float>(tenths) * 0.1f;
        ++checked;
    }
    EXPECT_GT(checked, 590);
    EXPECT_EQ(Shader::CBT_SteepFaceWeight(Shader::kCBTSteepFaceFullUp), 1.0f);
}

// The band starts without a step: just past 60 degrees the shading normal is within a hundredth of a degree
// of the map normal, even where the height normal differs from it by 20 degrees.
TEST(CBTSteepFaceNormal, TheSteepBandStartsWithoutAStep)
{
    const float slope = std::acos(Shader::kCBTSteepFaceStartUp) + 0.0005f;
    const vec3 map(std::sin(slope), std::cos(slope), 0.0f);
    const float apart = slope + ToRadians(20.0f);
    const vec3 heights(std::sin(apart), std::cos(apart), 0.0f);
    const float weight = Shader::CBT_SteepFaceWeight(map.y);
    ASSERT_GT(weight, 0.0f);
    EXPECT_LT(DegreesApart(Shader::CBT_SteepFaceNormal(map, heights, weight), map), 0.01f);
}

} // namespace
