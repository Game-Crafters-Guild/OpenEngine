#include <gtest/gtest.h>

#include "DebugServer/Terrain/TerrainStrokeTarget.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "TerrainECS/TerrainService.h"

#include <nlohmann/json.hpp>

#include <bit>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace
{
using GameEngine::Editor::DescribePlanetDabRefusal;
using GameEngine::Editor::ResolveStrokeTarget;
using GameEngine::Editor::SlerpDir;
using GameEngine::Editor::StrokeDabTarget;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using json = nlohmann::json;

// A planet at the world origin, and a planar terrain (no planet center).
const std::optional<WorldPosition> kSpherical = WorldPosition{};
const std::optional<WorldPosition> kPlanar = std::nullopt;
// A planet whose entity is away from the world origin.
const WorldPosition kFarPlanetCenter{8192.0, 0.0, -4096.0};

// The defect these lock: `terrain_sculpt_dab` reported a successful stroke that wrote nothing
// and left no undo entry, with `dabPoints` full of nulls. A stroke endpoint at the planet
// center normalizes to NaN, and every guard between resolution and the sculpt is a
// `length < epsilon` test — all of which NaN passes, because NaN compares false against
// everything. The endpoint has to be rejected where it is read.

TEST(TerrainStrokeTargetTests, PlanetCentrePositionIsRejected)
{
    const json params = {{"pos", {0.0f, 0.0f, 0.0f}}};
    WorldPosition out{1.0, 1.0, 1.0};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kSpherical, out, err));
    EXPECT_NE(err.find("planet center"), std::string::npos)
        << "the error must name what is wrong with the position, got: " << err;
}

// The same resolver call resolves the stroke's END point, so the guard has to cover it too —
// a zero `end_pos` is what reaches the slerp and produces the NaN target.
TEST(TerrainStrokeTargetTests, PlanetCentreEndPositionIsRejected)
{
    const json params = {{"end_pos", {0.0f, 0.0f, 0.0f}}};
    WorldPosition out{1.0, 1.0, 1.0};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "end_pos", "end_dir", kSpherical, out, err));
    EXPECT_NE(err.find("end_pos"), std::string::npos)
        << "the error must name the key the caller supplied, got: " << err;
}

// The discriminating case. A planar terrain has no center singularity: the world origin is an
// ordinary position over it, so an ungated restore of the planet-only guard would break
// sculpting there.
TEST(TerrainStrokeTargetTests, WorldOriginIsAValidPlanarPosition)
{
    const json params = {{"pos", {0.0f, 0.0f, 0.0f}}};
    WorldPosition out{7.0, 7.0, 7.0};
    std::string err;

    ASSERT_TRUE(ResolveStrokeTarget(params, "pos", "dir", kPlanar, out, err)) << err;
    EXPECT_TRUE(err.empty());
    EXPECT_DOUBLE_EQ(out.X, 0.0);
    EXPECT_DOUBLE_EQ(out.Y, 0.0);
    EXPECT_DOUBLE_EQ(out.Z, 0.0);
}

// Zero is not the only vector a `length < epsilon` test waves through: `inf < epsilon` is
// false for the same reason `0 < epsilon` is, so a non-finite endpoint reaches the sculpt as
// a NaN target exactly as the planet center did. A JSON number outside float range is how one
// arrives: the parse keeps it a number, and a later narrowing to float makes it inf. The reader
// refuses a number past the float range, so no narrowing after it sees one.
//
// Unlike the planet center, this is not domain-specific: neither terrain shape has a
// non-finite point, so the rejection is ungated.
TEST(TerrainStrokeTargetTests, NonFinitePositionIsRejectedOnBothDomains)
{
    const json params = json::parse(R"({"pos":[1e39,0,0]})");
    ASSERT_TRUE(params["pos"][0].is_number())
        << "a number too large for float must still parse as a number, or this test is not "
           "reaching the guard at all";
    ASSERT_FALSE(std::isfinite(params["pos"][0].get<float>()))
        << "1e39 must overflow float for this to be the non-finite case";

    for (const std::optional<WorldPosition>& planet : {kPlanar, kSpherical})
    {
        const bool spherical = planet.has_value();
        WorldPosition out{7.0, 7.0, 7.0};
        std::string err;

        EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", planet, out, err))
            << "spherical=" << spherical;
        EXPECT_NE(err.find("not finite"), std::string::npos)
            << "the error must name what is wrong with the position, spherical=" << spherical
            << ", got: " << err;
    }
}

// The far end of a two-point stroke goes through the same resolver, and it is the end that
// reaches SlerpDir -- so a non-finite `end_pos` is the one that propagates.
TEST(TerrainStrokeTargetTests, NonFiniteEndPositionIsRejectedOnBothDomains)
{
    const json params = json::parse(R"({"end_pos":[0,-1e39,0]})");

    for (const std::optional<WorldPosition>& planet : {kPlanar, kSpherical})
    {
        const bool spherical = planet.has_value();
        WorldPosition out{7.0, 7.0, 7.0};
        std::string err;

        EXPECT_FALSE(ResolveStrokeTarget(params, "end_pos", "end_dir", planet, out, err))
            << "spherical=" << spherical;
        EXPECT_NE(err.find("end_pos"), std::string::npos)
            << "the error must name the key the caller supplied, spherical=" << spherical
            << ", got: " << err;
        EXPECT_NE(err.find("not finite"), std::string::npos)
            << "spherical=" << spherical << ", got: " << err;
    }
}

// isfinite, not isinf: a NaN component is equally unusable and equally invisible to a length
// test, so an implementation that only rejected infinities would still let one through.
TEST(TerrainStrokeTargetTests, NaNPositionIsRejected)
{
    json params = json::object();
    params["pos"] = {std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0};
    ASSERT_TRUE(params["pos"][0].is_number());
    ASSERT_TRUE(std::isnan(params["pos"][0].get<float>()));

    WorldPosition out{7.0, 7.0, 7.0};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kSpherical, out, err));
    EXPECT_NE(err.find("not finite"), std::string::npos) << err;
}

// The direction branch reads through the same parse and defends itself with the same length
// test, so it has the same hole: the zero vector fails that test and a non-finite one passes.
TEST(TerrainStrokeTargetTests, NonFiniteDirectionIsRejected)
{
    const json params = json::parse(R"({"dir":[0,1e39,0]})");
    WorldPosition out{7.0, 7.0, 7.0};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kSpherical, out, err));
    EXPECT_NE(err.find("not finite"), std::string::npos) << err;
}

TEST(TerrainStrokeTargetTests, PositionPassesThroughOnBothDomains)
{
    const json params = {{"pos", {1.0f, 2.0f, 3.0f}}};
    for (const std::optional<WorldPosition>& planet : {kPlanar, kSpherical})
    {
        WorldPosition out{};
        std::string err;
        ASSERT_TRUE(ResolveStrokeTarget(params, "pos", "dir", planet, out, err)) << err;
        EXPECT_DOUBLE_EQ(out.X, 1.0);
        EXPECT_DOUBLE_EQ(out.Y, 2.0);
        EXPECT_DOUBLE_EQ(out.Z, 3.0);
    }
}

// A planar stroke 300 km out reads its position in double: the target is the point the request names, within
// 1 mm, not its 32-bit value 15.6 mm away.
TEST(TerrainStrokeTargetTests, APosition300KmOutReadsBackWithinOneMillimeter)
{
    const json params = json::parse(R"({"pos":[300000.012,0,300000.007]})");
    WorldPosition out{};
    std::string err;

    ASSERT_TRUE(ResolveStrokeTarget(params, "pos", "dir", kPlanar, out, err)) << err;
    EXPECT_NEAR(out.X, 300000.012, 1.0e-3);
    EXPECT_NEAR(out.Y, 0.0, 1.0e-3);
    EXPECT_NEAR(out.Z, 300000.007, 1.0e-3);
}

// The middle dab of a planar stroke 10 m long, 300 km out, lands on the line within 1 mm: the dab moves along the
// stroke in double, not on the 31.25 mm lattice of a 32-bit world value.
TEST(TerrainStrokeTargetTests, TheMiddleDabOfAStroke300KmOutLiesOnItsLineWithinOneMillimeter)
{
    const WorldPosition start{300000.012, 0.0, 300000.007};
    const WorldPosition end{300010.012, 0.0, 300000.007};
    const WorldPosition middle = StrokeDabTarget(start, end, true, kPlanar, 0.5);
    EXPECT_NEAR(middle.X, 300005.012, 1.0e-3);
    EXPECT_NEAR(middle.Y, 0.0, 1.0e-3);
    EXPECT_NEAR(middle.Z, 300000.007, 1.0e-3);
}

TEST(TerrainStrokeTargetTests, ZeroDirectionIsRejected)
{
    const json params = {{"dir", {0.0f, 0.0f, 0.0f}}};
    WorldPosition out{1.0, 1.0, 1.0};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kSpherical, out, err));
    EXPECT_NE(err.find("zero vector"), std::string::npos)
        << "a zero direction must be rejected on its own branch, got: " << err;
}

TEST(TerrainStrokeTargetTests, SurfaceDirectionMeansNothingOnAPlanarTerrain)
{
    const json params = {{"dir", {0.0f, 1.0f, 0.0f}}};
    WorldPosition out{};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kPlanar, out, err));
    EXPECT_NE(err.find("pos"), std::string::npos)
        << "the error must say which key to pass instead, got: " << err;
}

TEST(TerrainStrokeTargetTests, NeitherKeyPresentLeavesTheErrorEmpty)
{
    const json params = json::object();
    WorldPosition out{};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kSpherical, out, err));
    EXPECT_TRUE(err.empty()) << "an absent key is the caller's default, not a malformed request";
}

TEST(TerrainStrokeTargetTests, MalformedVectorIsReported)
{
    const json params = {{"pos", {1.0f, 2.0f}}};
    WorldPosition out{};
    std::string err;

    EXPECT_FALSE(ResolveStrokeTarget(params, "pos", "dir", kSpherical, out, err));
    EXPECT_NE(err.find("[x,y,z]"), std::string::npos) << err;
}

// A planet whose entity stands at (8192, 0, -4096): its center is refused as a position, a direction names the point
// that far from the center, and a two-point stroke slerps the directions from the center, within 1 mm.
TEST(TerrainStrokeTargetTests, APlanetAwayFromTheOriginTakesItsTargetsFromItsCenter)
{
    std::string err;
    WorldPosition out{};
    const json atCenter = {{"pos", {kFarPlanetCenter.X, kFarPlanetCenter.Y, kFarPlanetCenter.Z}}};
    EXPECT_FALSE(ResolveStrokeTarget(atCenter, "pos", "dir", kFarPlanetCenter, out, err))
        << "the planet's center was taken as a surface point";

    err.clear();
    const json up = {{"dir", {0.0, 1.0, 0.0}}};
    ASSERT_TRUE(ResolveStrokeTarget(up, "pos", "dir", kFarPlanetCenter, out, err)) << err;
    EXPECT_NEAR(out.X, kFarPlanetCenter.X, 1.0e-3);
    EXPECT_NEAR(out.Y, kFarPlanetCenter.Y + 1.0, 1.0e-3);
    EXPECT_NEAR(out.Z, kFarPlanetCenter.Z, 1.0e-3);

    // From straight up to straight east of the center: the middle dab is 45 degrees between them, one meter out.
    const WorldPosition start = kFarPlanetCenter + Vector3(0.0f, 2000.0f, 0.0f);
    const WorldPosition end = kFarPlanetCenter + Vector3(2000.0f, 0.0f, 0.0f);
    const WorldPosition middle = StrokeDabTarget(start, end, true, kFarPlanetCenter, 0.5);
    const double half = std::sqrt(0.5);
    EXPECT_NEAR(middle.X, kFarPlanetCenter.X + half, 1.0e-3);
    EXPECT_NEAR(middle.Y, kFarPlanetCenter.Y + half, 1.0e-3);
    EXPECT_NEAR(middle.Z, kFarPlanetCenter.Z, 1.0e-3);
}

// A planet at the origin keeps the bits it had when every planet was centered there: a direction resolves to
// itself, and a dab target is the slerp of the 32-bit directions, widened.
TEST(TerrainStrokeTargetTests, APlanetAtTheOriginKeepsItsTargetBits)
{
    const auto sameBits = [](double a, double b) { return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b); };
    const json dir = json::parse(R"({"dir":[0.3,0.8,-0.52]})");
    WorldPosition out{};
    std::string err;
    ASSERT_TRUE(ResolveStrokeTarget(dir, "pos", "dir", kSpherical, out, err)) << err;
    EXPECT_TRUE(sameBits(out.X, 0.3) && sameBits(out.Y, 0.8) && sameBits(out.Z, -0.52));

    const WorldPosition start{1200.25, 1500.5, -300.75};
    const WorldPosition end{-800.5, 1700.125, 950.0};
    for (const double t : {0.0, 0.125, 0.5, 0.875, 1.0})
    {
        const WorldPosition target = StrokeDabTarget(start, end, true, kSpherical, t);
        const Vector3 expected = SlerpDir((start - WorldPosition{}).Normalize(), (end - WorldPosition{}).Normalize(),
                                          static_cast<float>(t));
        EXPECT_TRUE(sameBits(target.X, expected.x) && sameBits(target.Y, expected.y) && sameBits(target.Z, expected.z))
            << "t=" << t;
    }
}

// Why the guard sits at resolution rather than downstream: the interpolator cannot defend
// itself. Its own coincident/antipodal early-out is `s < epsilon`, which a NaN passes, so a
// zero endpoint comes out the far side non-finite and every later length check passes too.
TEST(TerrainStrokeTargetTests, SlerpOfAZeroEndpointIsNonFinite)
{
    const Vector3 zero{0.0f, 0.0f, 0.0f};
    const Vector3 good{0.0f, 1.0f, 0.0f};

    const Vector3 normalized = zero.Normalize();
    EXPECT_FALSE(std::isfinite(normalized.x))
        << "normalizing a zero vector must not silently yield a usable direction";

    const Vector3 mid = SlerpDir(normalized, good, 0.5f);
    EXPECT_FALSE(std::isfinite(mid.x) && std::isfinite(mid.y) && std::isfinite(mid.z))
        << "SlerpDir cannot rescue a non-finite input — the rejection belongs upstream";
    EXPECT_FALSE(mid.Length() < 1e-6f)
        << "and a non-finite result passes the downstream length guards, which is the whole trap";
}

// A planet that holds a sculpt saved for another radius refuses a dab: `terrain_sculpt_dab` replies with
// this text and no dab applied. At one sample a meter, a 1025-sample face fits a radius of 647 m to 651 m.
TEST(TerrainStrokeTargetTests, APlanetDabIsRefusedWhileTheHeldSculptIsOfAnotherRadius)
{
    using namespace GameEngine;
    using TerrainECS::TerrainService;
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    TerrainService& service = TerrainService::Get();
    const ECS::EntityHandle kPlanet(7, 1);
    constexpr uint32 kSavedFaceSamples = 1025u;
    service.WritePlanetPageLayer(kPlanet, PageStreaming::BuildPageStoreLevels(kSavedFaceSamples, kSavedFaceSamples), 0u,
                                 PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, std::vector<float32>(4u, 1.0f));
    service.MarkPlanetHeightLayerSaved(kPlanet, GUID::Generate(), service.FindPlanetPageOverlay(kPlanet)->SculptVersion);
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.SamplesPerMeter = 1.0f;

    terrain.PlanetRadius = 649.0f;
    EXPECT_EQ(DescribePlanetDabRefusal(service, kPlanet, terrain), "");
    terrain.PlanetRadius = 1300.0f;
    EXPECT_NE(DescribePlanetDabRefusal(service, kPlanet, terrain).find("Planet Radius from 647\xC2\xA0m to 651\xC2\xA0m"),
              std::string::npos);
    TerrainService::Shutdown();
}
} // namespace
