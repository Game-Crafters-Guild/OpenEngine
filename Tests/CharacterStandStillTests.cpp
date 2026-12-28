#include <gtest/gtest.h>

#include "CharacterTestWorld.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector3F64.h"
#include "Memory/AllocationCountScope.h"
#include "Physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

// A kinematic character that wants to stand still, and what must still move it.
namespace
{
using namespace GameEngine::Physics;
using GameEngine::Mathematics::ToRadians;
using GameEngine::Mathematics::Vector3F64;
using GameEngine::TestUtils::AddSlopePlane;
using GameEngine::TestUtils::SmallDeterministicSettings;
using GameEngine::TestUtils::StandingCapsule;
using GameEngine::TestUtils::StepWalking;

constexpr float32 kStepSeconds = 1.0f / 60.0f;
constexpr double kGravity = 9.81;

Quaternion TurnAboutZ(float32 degrees)
{
    return Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), ToRadians(degrees));
}

constexpr float32 kNoGravity = 0.0f; // the gravity scale of a loose body that stays in the air

BodyHandle AddBox(PhysicsWorld& world, MotionType motion, const WorldPosition& centre, const Vector3& halfExtents,
                  const Quaternion& rotation = Quaternion::Identity(), float32 mass = 1.0f,
                  float32 linearDamping = BodySettings{}.linearDamping, float32 gravityScale = 1.0f)
{
    BoxShapeDef box{};
    box.halfExtents = halfExtents;
    BodySettings body{};
    body.shape = world.CreateShape(box);
    body.motionType = motion;
    body.layer = (motion == MotionType::Static) ? Layers::Static : Layers::Dynamic;
    body.position = centre;
    body.rotation = rotation;
    body.mass = mass;
    body.gravityScale = gravityScale;
    body.linearDamping = linearDamping;
    const BodyHandle handle = world.CreateBody(body);
    EXPECT_TRUE(handle.IsValid());
    return handle;
}

void AddTrigger(PhysicsWorld& world, const WorldPosition& centre, const Vector3& halfExtents)
{
    BoxShapeDef box{};
    box.halfExtents = halfExtents;
    BodySettings body{};
    body.shape = world.CreateShape(box);
    body.motionType = MotionType::Static;
    body.layer = Layers::Trigger;
    body.isSensor = true;
    body.position = centre;
    EXPECT_TRUE(world.CreateBody(body).IsValid());
}

CharacterHandle AddCharacter(PhysicsWorld& world, const WorldPosition& position)
{
    CharacterSettings settings = StandingCapsule(Vector3(0.0f, 0.0f, 0.0f));
    settings.position = position;
    const CharacterHandle character = world.CreateCharacter(settings);
    EXPECT_TRUE(character.IsValid());
    return character;
}

// A kinematic box behind the character (toward -X). Its front face has the given slope and starts 1 cm from the lower
// sphere of the capsule.
BodyHandle AddPusher(PhysicsWorld& world, float32 faceDegrees, const WorldPosition& character)
{
    constexpr float32 kHalfThickness = 0.5f;
    constexpr float32 kSkin = 0.02f; // m, between the capsule and its ground
    const float32 radius = StandingCapsule(Vector3(0.0f, 0.0f, 0.0f)).radius;
    const Vector3 normal(std::sin(ToRadians(faceDegrees)), std::cos(ToRadians(faceDegrees)), 0.0f);
    const WorldPosition centre = character + Vector3(0.0f, radius + kSkin, 0.0f) +
                                 normal * -(kHalfThickness + radius + kSkin + 0.01f);
    return AddBox(world, MotionType::Kinematic, centre, Vector3(3.0f, kHalfThickness, 2.0f), TurnAboutZ(-faceDegrees));
}

// One step in which no character wants to move.
void StepStanding(PhysicsWorld& world, const std::vector<CharacterHandle>& characters)
{
    for (const CharacterHandle character : characters)
    {
        const Vector3 velocity = world.GetCharacterLinearVelocity(character);
        world.SetCharacterLinearVelocity(character, Vector3(0.0f, velocity.y, 0.0f));
    }
    world.Step(kStepSeconds, 1);
}

void AddPlane(PhysicsWorld& world, const Vector3& normal)
{
    PlaneShapeDef plane{};
    plane.normal = normal;
    BodySettings ground{};
    ground.shape = world.CreateShape(plane);
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ASSERT_TRUE(world.CreateBody(ground).IsValid());
}

// Two planes that meet in a groove along Z. Both sides have the same angle, and the bottom falls 20 degrees.
void AddGroove(PhysicsWorld& world, float32 sideDegrees)
{
    const float32 side = ToRadians(sideDegrees);
    const float32 fall = ToRadians(20.0f);
    for (const float32 sign : {-1.0f, 1.0f})
        AddPlane(world, Vector3(sign * std::sin(side), std::cos(side) * std::cos(fall), std::cos(side) * std::sin(fall)));
}

// A height field of 64 x 64 samples, 1.5 m apart, with bumps of 0.18 m. The offset is in the space of the shape.
void AddUnevenGround(PhysicsWorld& world, const Vector3& offset)
{
    constexpr uint32 kSamples = 64;
    HeightFieldShapeDef land{};
    land.SampleCount = kSamples;
    land.Offset = offset;
    land.Scale = Vector3(1.5f, 1.0f, 1.5f);
    for (uint32 z = 0; z < kSamples; ++z)
        for (uint32 x = 0; x < kSamples; ++x)
            land.Samples.push_back(0.11f * std::sin(1.7f * static_cast<float32>(x)) +
                                   0.07f * std::cos(2.3f * static_cast<float32>(z) + static_cast<float32>(x)));
    BodySettings ground{};
    ground.shape = world.CreateShape(land);
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ASSERT_TRUE(world.CreateBody(ground).IsValid());
}

// 200 places 1 m above the uneven ground of the given offset.
std::vector<WorldPosition> PlacesOnUnevenGround(const Vector3& offset)
{
    std::vector<WorldPosition> places;
    for (int i = 0; i < 200; ++i)
        places.push_back(WorldPosition::FromVector3(offset) +
                         Vector3F64(2.7 + std::fmod(4.43 * i, 83.0), 1.0, 2.4 + std::fmod(2.87 * i, 84.0)));
    return places;
}

// Lets a character at each place land for 3 s, then expects no step over the largest one, a grounded character and no
// call of operator new in 120 steps. The characters of one world do not touch each other.
void ExpectEachStandsStill(PhysicsWorld& world, const std::vector<WorldPosition>& places, float32 largestStep = 0.0f)
{
    std::vector<CharacterHandle> characters;
    for (const WorldPosition& place : places)
        characters.push_back(AddCharacter(world, place));
    for (int i = 0; i < 180; ++i)
        StepStanding(world, characters);

    std::vector<WorldPosition> rest;
    for (const CharacterHandle character : characters)
        rest.push_back(world.GetCharacterTransform(character).position);
    std::vector<int> changes(places.size());
    std::vector<int> airborneSteps(places.size());
    std::vector<float32> furthest(places.size());
    std::vector<WorldPosition> last = rest;
    GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    for (int step = 0; step < 120; ++step)
    {
        StepStanding(world, characters);
        for (std::size_t i = 0; i < characters.size(); ++i)
        {
            const WorldPosition now = world.GetCharacterTransform(characters[i]).position;
            changes[i] += (now == last[i] || (now - last[i]).Length() <= largestStep) ? 0 : 1;
            airborneSteps[i] += world.IsCharacterGrounded(characters[i]) ? 0 : 1;
            furthest[i] = std::max(furthest[i], (now - rest[i]).Length());
            last[i] = now;
        }
    }
    EXPECT_EQ(scope.Count(), 0u) << "a step of standing characters called operator new";
    for (std::size_t i = 0; i < places.size(); ++i)
    {
        EXPECT_EQ(changes[i], 0) << "place " << i << " at " << rest[i].X << ", " << rest[i].Z << " moved up to "
                                 << furthest[i] * 1.0e6f << " um from its rest";
        EXPECT_EQ(airborneSteps[i], 0) << "place " << i;
    }
}
} // namespace

// A camera under a standing character shows the same picture in each frame only when no bit of the position changes.
TEST(CharacterStandStill, KeepsItsExactPlaceOnUnevenGround)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const Vector3 offset(-60.0f, 4.0f, -600.0f);
    AddUnevenGround(world, offset);
    ExpectEachStandsStill(world, PlacesOnUnevenGround(offset));
}

// The terrain puts its heights into the shape. There, the distance to a contact has the rounding of a float: 0.06 mm
// at 1 km and 0.24 mm at 3 km. The character must not go up and down by it, but it can settle by some nanometers.
TEST(CharacterStandStill, StandsStillOnGroundHighInItsShape)
{
    for (const float32 height : {1000.0f, 3000.0f})
    {
        SCOPED_TRACE(height);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const Vector3 offset(-60.0f, height, -600.0f);
        AddUnevenGround(world, offset);
        ExpectEachStandsStill(world, PlacesOnUnevenGround(offset), 1.0e-6f);
    }
}

// The gravity of a project can have a sideways part. Ground holds a standing character against it.
TEST(CharacterStandStill, KeepsItsExactPlaceUnderSidewaysGravity)
{
    PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Vector3(0.5f, -9.81f, 0.3f);
    {
        SCOPED_TRACE("level ground");
        PhysicsWorld world(settings, nullptr);
        ASSERT_TRUE(AddSlopePlane(world, 0.0f).IsValid());
        ExpectEachStandsStill(world, {WorldPosition{0.0, 0.05, 0.0}});
    }
    {
        SCOPED_TRACE("uneven ground");
        PhysicsWorld world(settings, nullptr);
        const Vector3 offset(-60.0f, 4.0f, -600.0f);
        AddUnevenGround(world, offset);
        ExpectEachStandsStill(world, PlacesOnUnevenGround(offset));
    }
}

// The surface under a capsule on an edge faces up, but the contact normal leans: gravity must not turn into a slide.
TEST(CharacterStandStill, KeepsItsExactPlaceOnEdgesSlopesAndInAGroove)
{
    {
        SCOPED_TRACE("three stairs of 0.2 m");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        AddBox(world, MotionType::Static, WorldPosition{0.0, -0.5, 0.0}, Vector3(8.0f, 0.5f, 2.0f));
        for (int stair = 0; stair < 3; ++stair)
            AddBox(world, MotionType::Static, WorldPosition{1.0 + 0.3 * stair, 0.1 + 0.2 * stair, 0.0},
                   Vector3(1.0f, 0.1f, 2.0f));
        std::vector<WorldPosition> places;
        for (int i = 0; i < 20; ++i)
            places.push_back(WorldPosition{-0.2 + 0.05 * i, 1.2, 0.1});
        ExpectEachStandsStill(world, places);
    }
    {
        SCOPED_TRACE("the seam of two level boxes, and their rims up to 0.24 m past the edge");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        AddBox(world, MotionType::Static, WorldPosition{-2.0, -0.5, 0.0}, Vector3(2.0f, 0.5f, 2.0f));
        AddBox(world, MotionType::Static, WorldPosition{2.0, -0.5, 0.0}, Vector3(2.0f, 0.5f, 2.0f));
        std::vector<WorldPosition> places;
        for (int i = 0; i < 20; ++i)
            places.push_back(WorldPosition{-0.5 + 0.05 * i, 0.05, 0.03 * i});
        for (int i = 0; i < 7; ++i)
            places.push_back(WorldPosition{4.0 + 0.04 * i, 0.03, 0.0});
        ExpectEachStandsStill(world, places);
    }
    for (const float32 degrees : {3.0f, 44.0f})
    {
        SCOPED_TRACE(degrees);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        ASSERT_TRUE(AddSlopePlane(world, degrees).IsValid());
        ExpectEachStandsStill(world, {WorldPosition{0.0, 0.1, 0.0}});
    }
    {
        SCOPED_TRACE("a groove of two walkable sides");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        AddGroove(world, 30.0f);
        ExpectEachStandsStill(world, {WorldPosition{0.0, 0.3, 0.0}});
    }
}

// A surface steeper than the maximum slope gives no rest: the character slips off a rim whose contact is
// too steep, slides freely down a slope, and two such sides do not hold it in a groove whose bottom falls.
TEST(CharacterStandStill, SlidesOnGroundSteeperThanTheMaximumSlope)
{
    {
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        // The face of the sheet looks up, so the surface normal at its edge is walkable and the contact normal is not.
        MeshShapeDef sheet{};
        sheet.vertices = {Vector3(-2.0f, 0.0f, -4.0f), Vector3(2.0f, 0.0f, -4.0f), Vector3(-2.0f, 0.0f, 4.0f),
                          Vector3(2.0f, 0.0f, 4.0f)};
        sheet.indices = {0u, 2u, 1u, 1u, 2u, 3u};
        BodySettings ground{};
        ground.shape = world.CreateShape(sheet);
        ground.motionType = MotionType::Static;
        ground.layer = Layers::Static;
        ASSERT_TRUE(world.CreateBody(ground).IsValid());
        const CharacterHandle character = AddCharacter(world, WorldPosition{2.32, -0.1, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        const double start = world.GetCharacterTransform(character).position.Y;
        StepWalking(world, character, 0.0f, 1.0f);
        EXPECT_LT(world.GetCharacterTransform(character).position.Y, start - 0.1) << "the rim holds the character";
    }
    for (const MotionType motion : {MotionType::Static, MotionType::Kinematic})
    {
        SCOPED_TRACE(motion == MotionType::Static ? "a fixed slope" : "a kinematic slope at rest");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const Quaternion slope = TurnAboutZ(46.0f);
        AddBox(world, motion, WorldPosition{} + slope.Rotate(Vector3(0.0f, -0.5f, 0.0f)), Vector3(200.0f, 0.5f, 6.0f), slope);
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.1, 0.0});
        StepWalking(world, character, 0.0f, 4.0f);
        const WorldPosition start = world.GetCharacterTransform(character).position;
        StepWalking(world, character, 0.0f, 2.0f);
        const double freeSlide = 0.5 * kGravity * std::sin(ToRadians(46.0f)) * (6.0 * 6.0 - 4.0 * 4.0);
        EXPECT_NEAR((world.GetCharacterTransform(character).position - start).Length(), freeSlide, 0.02 * freeSlide);
        EXPECT_FALSE(world.IsCharacterGrounded(character));
    }
    {
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        AddGroove(world, 60.0f);
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 1.0, 0.0});
        StepWalking(world, character, 0.0f, 2.0f);
        const WorldPosition start = world.GetCharacterTransform(character).position;
        StepWalking(world, character, 0.0f, 1.0f);
        EXPECT_GT((world.GetCharacterTransform(character).position - start).Length(), 5.0f) << "the groove holds the character";
        EXPECT_FALSE(world.IsCharacterGrounded(character));
    }
}

// The body under the character has no velocity: an edit of the ground or a teleport of the body puts it elsewhere.
TEST(CharacterStandStill, FollowsStillGroundThatIsPutLowerOrHigherAndFallsWhenItIsGone)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle ground = AddBox(world, MotionType::Static, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.0, 0.0});
    StepWalking(world, character, 0.0f, kStepSeconds);
    EXPECT_TRUE(world.IsCharacterGrounded(character)) << "a character made on the ground is not grounded after its first step";

    double top = 0.0;
    const auto putGroundAndStep = [&](double newTop)
    {
        top = newTop;
        Transform pose{};
        pose.position = WorldPosition{0.0, top - 0.5, 0.0};
        world.SetBodyTransform(ground, pose);
        StepWalking(world, character, 0.0f, kStepSeconds);
        EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, top, 1.0e-5);
        EXPECT_TRUE(world.IsCharacterGrounded(character));
    };
    for (int i = 0; i < 20; ++i)
        putGroundAndStep(top - 0.0002);
    for (int i = 0; i < 20; ++i)
        putGroundAndStep(top + 0.002);
    putGroundAndStep(top - 0.0005);
    putGroundAndStep(top + 0.1);
    putGroundAndStep(top - 0.35);

    world.DestroyBody(ground);
    const double before = world.GetCharacterTransform(character).position.Y;
    StepWalking(world, character, 0.0f, kStepSeconds);
    EXPECT_FALSE(world.IsCharacterGrounded(character));
    EXPECT_NEAR(before - world.GetCharacterTransform(character).position.Y, kGravity * kStepSeconds * kStepSeconds, 1.0e-5);
}

// Ground that rises by an edit has no velocity. The character stays up to 0.5 mm in it, however long it rises.
TEST(CharacterStandStill, StaysWithGroundThatIsRaisedSlowly)
{
    for (const double rise : {0.02e-3, 0.1e-3, 0.4e-3})
    {
        SCOPED_TRACE(rise);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle ground = AddBox(world, MotionType::Static, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        for (int i = 1; i <= 600; ++i)
        {
            Transform pose{};
            pose.position = WorldPosition{0.0, rise * i - 0.5, 0.0};
            world.SetBodyTransform(ground, pose);
            StepWalking(world, character, 0.0f, kStepSeconds);
            const double depth = rise * i - world.GetCharacterTransform(character).position.Y;
            ASSERT_GT(depth, -2.0e-5) << "step " << i;
            ASSERT_LT(depth, 0.51e-3) << "step " << i;
            ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
        }
    }
}

// A side of 60 degrees holds no character, also when a walkable side is some millimeters below it. The turn is the
// angle between the two sides, seen from above.
TEST(CharacterStandStill, IsNotGroundedOnASteepSideAfterATeleportFromItsRest)
{
    const Vector3 steep(std::sin(ToRadians(60.0f)), std::cos(ToRadians(60.0f)), 0.0f);
    for (const float32 turn : {90.0f, 120.0f})
        for (const double gap : {0.002, 0.005})
        {
            SCOPED_TRACE(testing::Message() << "a turn of " << turn << " degrees, a gap of " << gap << " m");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const float32 lean = std::sin(ToRadians(30.0f));
            const Vector3 walkable(lean * std::cos(ToRadians(turn)), std::cos(ToRadians(30.0f)),
                                   lean * std::sin(ToRadians(turn)));
            AddPlane(world, steep);
            AddPlane(world, walkable);
            AddBox(world, MotionType::Static, WorldPosition{100.0, 200.0, 100.0}, Vector3(5.0f, 0.5f, 5.0f));
            const CharacterHandle character = AddCharacter(world, WorldPosition{100.0, 200.52, 100.0});
            StepWalking(world, character, 0.0f, 0.5f);
            ASSERT_TRUE(world.IsCharacterGrounded(character));

            // The middle of the lower sphere at z = 0: 0.5 mm from its contact with the steep side, and the gap from
            // its contact with the walkable side.
            const double toSteep = 0.4205;
            const double toWalkable = 0.42 + gap;
            const double determinant = steep.x * walkable.y - steep.y * walkable.x;
            const double x = (toSteep * walkable.y - steep.y * toWalkable) / determinant;
            const double y = (steep.x * toWalkable - walkable.x * toSteep) / determinant;
            world.SetCharacterLinearVelocity(character, Vector3(0.0f, 0.0f, 0.0f));
            world.SetCharacterPosition(character, WorldPosition{x, y - 0.42, 0.0});

            EXPECT_FALSE(world.IsCharacterGrounded(character));
        }
}

// The way of the first step from rest is the way that the velocity asks for, along the slope, down to 1 cm/s.
TEST(CharacterStandStill, MovesFromItsRestAsFarAsItsVelocityAsks)
{
    for (const float32 degrees : {0.0f, 30.0f})
        for (const float32 speed : {2.0f, 0.01f})
        {
            SCOPED_TRACE(testing::Message() << speed << " m/s on a slope of " << degrees << " degrees");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            ASSERT_TRUE(AddSlopePlane(world, degrees).IsValid());
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.1, 0.0});
            StepWalking(world, character, 0.0f, 2.0f);
            const WorldPosition rest = world.GetCharacterTransform(character).position;

            StepWalking(world, character, speed, kStepSeconds);

            const WorldPosition moved = world.GetCharacterTransform(character).position;
            const double cosine = std::cos(ToRadians(degrees));
            const double sine = std::sin(ToRadians(degrees));
            const double way = speed * kStepSeconds * cosine;
            EXPECT_NEAR(moved.X - rest.X, way * cosine, 1.0e-7);
            EXPECT_NEAR(moved.Y - rest.Y, way * sine, 1.0e-7);
        }
}

// A platform that goes down keeps the character on it.
TEST(CharacterStandStill, RidesAPlatformDown)
{
    for (const float32 speed : {0.01f, 1.0f, 10.0f})
    {
        SCOPED_TRACE(speed);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle platform =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        for (int i = 0; i < 120; ++i)
        {
            world.SetLinearVelocity(platform, Vector3(0.0f, -speed, 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
            const double top = world.GetBodyTransform(platform).position.Y + 0.5;
            ASSERT_NEAR(world.GetCharacterTransform(character).position.Y, top, 2.0e-4) << "step " << i;
            ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
        }
    }
}

// A door, a leaning face too steep to stand on, and a door that pushes up a slope: the character moves by the way of
// the body in each step, not by jumps and stops.
TEST(CharacterStandStill, MovesEvenlyWithABodyThatPushesIt)
{
    struct Push
    {
        float32 FloorDegrees;
        float32 FaceDegrees;
        float32 Speed;          // m/s
        float32 LargestJump;    // m, the difference between the way of the character and of the body in one step
        float32 Walk = 0.0f;    // m/s, toward the body when it is negative
    };
    for (const Push& push : {Push{0.0f, 90.0f, 0.01f, 0.00025f}, Push{20.0f, 90.0f, 0.01f, 0.00025f},
                             Push{0.0f, 60.0f, 0.5f, 0.0015f}, Push{0.0f, 60.0f, 2.0f, 0.0015f},
                             Push{0.0f, 75.0f, 0.5f, 0.0015f}, Push{0.0f, 75.0f, 2.0f, 0.0015f},
                             Push{0.0f, 70.0f, 5.0f, 0.0015f, -2.0f}, Push{0.0f, 60.0f, 5.0f, 0.0015f, -2.0f}})
    {
        SCOPED_TRACE(testing::Message() << "a face of " << push.FaceDegrees << " degrees at " << push.Speed
                                        << " m/s on a floor of " << push.FloorDegrees << " degrees, walk " << push.Walk);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        ASSERT_TRUE(AddSlopePlane(world, push.FloorDegrees).IsValid());
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        const BodyHandle pusher =
            AddPusher(world, push.FaceDegrees, world.GetCharacterTransform(character).position);
        // The first steps close the gap of 1 cm.
        const int closingSteps = static_cast<int>(0.02f / (push.Speed * kStepSeconds)) + 2;
        double last = 0.0;
        for (int i = 0; i < closingSteps + 120; ++i)
        {
            world.SetLinearVelocity(pusher, Vector3(push.Speed, 0.0f, 0.0f));
            StepWalking(world, character, push.Walk, kStepSeconds);
            const double now = world.GetCharacterTransform(character).position.X;
            if (i >= closingSteps)
                ASSERT_NEAR(now - last, push.Speed * kStepSeconds, push.LargestJump) << "step " << i;
            last = now;
        }
    }
}

// A jump takes the character off its floor and back to it while the wall pushes. In the air it slides along the face: with a
// wall of 5 m/s that leans back by 30 degrees, a slide without friction goes 1.82 m up.
TEST(CharacterStandStill, JumpsAndLandsInFrontOfALeaningWallThatPushesIt)
{
    constexpr float32 kFaceDegrees = 60.0f;
    constexpr float32 kLargestHeight = 1.9f;
    constexpr float32 kLargestError = 0.005f;
    constexpr int kJumpStep = 30, kSteps = 180, kStepsAfterLanding = 40;
    const Vector3 normal(std::sin(ToRadians(kFaceDegrees)), std::cos(ToRadians(kFaceDegrees)), 0.0f);
    for (const float32 speed : {1.0f, 5.0f})
    {
        SCOPED_TRACE(testing::Message() << "a wall of " << speed << " m/s");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        ASSERT_TRUE(AddSlopePlane(world, 0.0f).IsValid());
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        const WorldPosition start = world.GetCharacterTransform(character).position;
        const BodyHandle wall = AddPusher(world, kFaceDegrees, start);
        world.SetLinearVelocity(wall, Vector3(speed, 0.0f, 0.0f));
        const auto getPlaceBeforeWall = [&]
        { return world.GetCharacterTransform(character).position - world.GetBodyTransform(wall).position; };
        Vector3 placeAtJump(0.0f, 0.0f, 0.0f);
        for (int i = 0; i < kSteps; ++i)
        {
            if (i == kJumpStep)
            {
                placeAtJump = getPlaceBeforeWall();
                world.SetCharacterLinearVelocity(character, Vector3(0.0f, 4.0f, 0.0f));
                world.Step(kStepSeconds);
            }
            else
                StepWalking(world, character, 0.0f, kStepSeconds);
            if (i < kJumpStep)
                continue;
            const Vector3 way = getPlaceBeforeWall() - placeAtJump;
            ASSERT_GT(Vector3::Dot(way, normal), -kLargestError) << "in the wall at step " << i;
            ASSERT_LT(way.y, kLargestHeight) << "step " << i;
            if (i < kSteps - kStepsAfterLanding)
                continue;
            ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
            ASSERT_LT(way.Length(), kLargestError) << "step " << i;
        }
    }
}

// A moving wall that touches the character pushes it as far as it goes itself, for a push of one step too.
TEST(CharacterStandStill, EndsWhereTheWallThatPushesItEnds)
{
    constexpr float32 kReachOfSkin = 0.42f; // m, from the axis of the character to a body that touches it
    constexpr float32 kLargestError = 0.005f;
    struct Push
    {
        float32 HalfThickness; // m
        float32 Speed;         // m/s
        int Steps;
    };
    for (const Push& push :
         {Push{0.1f, 1.0f, 1}, Push{0.1f, 1.0f, 15}, Push{0.1f, 5.0f, 1}, Push{0.1f, 5.0f, 2}, Push{0.1f, 5.0f, 60},
          Push{0.1f, 20.0f, 1}, Push{0.1f, 20.0f, 60}, Push{2.0f, 27.0f, 1}, Push{2.0f, 27.0f, 60}})
    {
        SCOPED_TRACE(testing::Message() << push.Steps << " steps with " << push.Speed << " m/s, half a thickness of "
                                        << push.HalfThickness << " m");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        ASSERT_TRUE(AddSlopePlane(world, 0.0f).IsValid());
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        const double start = world.GetCharacterTransform(character).position.X;
        const BodyHandle wall = AddBox(world, MotionType::Kinematic,
                                       WorldPosition{start - kReachOfSkin - push.HalfThickness, 1.5, 0.0},
                                       Vector3(push.HalfThickness, 1.4f, 2.0f));
        world.SetLinearVelocity(wall, Vector3(push.Speed, 0.0f, 0.0f));
        for (int i = 0; i < push.Steps; ++i)
            StepWalking(world, character, 0.0f, kStepSeconds);
        world.SetLinearVelocity(wall, Vector3(0.0f, 0.0f, 0.0f));
        StepWalking(world, character, 0.0f, 0.5f);
        EXPECT_NEAR(world.GetCharacterTransform(character).position.X - start, push.Steps * push.Speed * kStepSeconds,
                    kLargestError);
    }
}

// The floor holds the character, and a slow walkable ramp that slides against it pushes it along the floor.
TEST(CharacterStandStill, StaysOnTheFloorBeforeASlowRamp)
{
    constexpr float32 kRampSpeed = 0.03f;
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddSlopePlane(world, 0.0f).IsValid());
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
    StepWalking(world, character, 0.0f, 1.0f);
    const WorldPosition start = world.GetCharacterTransform(character).position;
    const BodyHandle ramp = AddPusher(world, 30.0f, start);
    for (int i = 0; i < 600; ++i)
    {
        world.SetLinearVelocity(ramp, Vector3(kRampSpeed, 0.0f, 0.0f));
        StepWalking(world, character, 0.0f, kStepSeconds);
    }
    const WorldPosition end = world.GetCharacterTransform(character).position;
    EXPECT_NEAR(end.X - start.X, 0.28, 0.01);
    EXPECT_NEAR(end.Y - start.Y, 0.0, 0.001) << "the ramp lifts the character";
}

// The contact on a rim leans, as in the test of the still rims. The place on the deck is what must stay.
TEST(CharacterStandStill, KeepsItsPlaceOnTheRimOfADeckThatMoves)
{
    for (const float32 degreesPerSecond : {0.0f, 30.0f})
    {
        SCOPED_TRACE(degreesPerSecond);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(6.0f, 0.5f, 2.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.03, 2.16});
        const auto getPlaceOnDeck = [&]
        {
            const Transform pose = world.GetBodyTransform(deck);
            const Vector3F64 offset = world.GetCharacterTransform(character).position.ExactOffsetFrom(pose.position);
            return pose.rotation.Conjugated().Rotate(static_cast<Vector3>(offset));
        };
        StepWalking(world, character, 0.0f, 1.0f);
        const Vector3 start = getPlaceOnDeck();
        for (int i = 0; i < 600; ++i)
        {
            world.SetLinearVelocity(deck, Vector3(3.0f, 0.0f, 0.0f));
            world.SetAngularVelocity(deck, Vector3(0.0f, ToRadians(degreesPerSecond), 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
        }
        EXPECT_TRUE(world.IsCharacterGrounded(character));
        EXPECT_LT((getPlaceOnDeck() - start).Length(), 0.02f);
    }
}

// A slope that moves takes the character with it, along its whole way and not only along its normal.
TEST(CharacterStandStill, RidesASlopeThatMoves)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle slope = AddBox(world, MotionType::Kinematic, WorldPosition{0.0, 0.0, 0.0}, Vector3(8.0f, 0.5f, 4.0f),
                                    TurnAboutZ(20.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.8, 0.0});
    StepWalking(world, character, 0.0f, 2.0f);
    const WorldPosition start = world.GetCharacterTransform(character).position;
    constexpr int kSteps = 240;
    for (int i = 0; i < kSteps; ++i)
    {
        world.SetLinearVelocity(slope, Vector3(0.01f, 0.0f, 0.0f));
        StepWalking(world, character, 0.0f, kStepSeconds);
        ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
    }
    const WorldPosition end = world.GetCharacterTransform(character).position;
    EXPECT_NEAR(end.X - start.X, 0.01 * kSteps * kStepSeconds, 5.0e-5);
    EXPECT_NEAR(end.Y - start.Y, 0.0, 5.0e-5);
}

// At 3 m/s the ramp is 1.8 cm lower under the character after each step. The character is at its place on the ramp in each
// step, and a trigger on the way changes nothing.
TEST(CharacterStandStill, KeepsItsPlaceOnARampThatGoesSideways)
{
    for (const bool hasTrigger : {false, true})
    {
        SCOPED_TRACE(hasTrigger);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle ramp = AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(8.0f, 0.5f, 4.0f),
                                       TurnAboutZ(20.0f));
        if (hasTrigger)
            AddTrigger(world, WorldPosition{}, Vector3(50.0f, 5.0f, 5.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.8, 0.0});
        StepWalking(world, character, 0.0f, 2.0f);
        const auto getPlaceOnRamp = [&]
        {
            return world.GetCharacterTransform(character).position.ExactOffsetFrom(world.GetBodyTransform(ramp).position);
        };
        const Vector3F64 start = getPlaceOnRamp();
        for (int i = 0; i < 120; ++i)
        {
            world.SetLinearVelocity(ramp, Vector3(3.0f, 0.0f, 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
            ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
            ASSERT_NEAR(getPlaceOnRamp().X, start.X, 0.001) << "step " << i;
            ASSERT_NEAR(getPlaceOnRamp().Y, start.Y, 0.001) << "step " << i;
        }
    }
}

// Each piece of the floor is a body, and the rim of the next piece touches the character beside a seam. A wall or a loose
// crate stands right behind it. They go with the floor, so they push nobody.
TEST(CharacterStandStill, KeepsItsPlaceOnATrainWithAFloorOfPieces)
{
    struct Train
    {
        float32 Degrees;                       // the train goes up this slope
        float32 Speed;                         // m/s
        double Place;                          // m along the train from a seam
        std::optional<MotionType> Behind = {}; // a body 1 cm from the skin of the character
    };
    constexpr double kPieceLength = 2.0;
    for (const Train& train :
         {Train{0.0f, 10.0f, 0.1}, Train{0.0f, 27.0f, 0.1}, Train{2.0f, 27.0f, 0.1}, Train{2.0f, 27.0f, -0.1},
          Train{5.0f, 10.0f, 0.0}, Train{5.0f, 10.0f, 0.1}, Train{5.0f, 10.0f, 0.3}, Train{5.0f, 27.0f, 0.1},
          Train{5.0f, 10.0f, 1.0, MotionType::Kinematic}, Train{5.0f, 100.0f, 1.0, MotionType::Kinematic},
          Train{5.0f, 10.0f, 1.0, MotionType::Dynamic}, Train{5.0f, 27.0f, 1.0, MotionType::Dynamic}})
    {
        SCOPED_TRACE(testing::Message() << train.Degrees << " degrees, " << train.Speed << " m/s, " << train.Place
                                        << " m from a seam"
                                        << (!train.Behind                            ? ""
                                            : *train.Behind == MotionType::Dynamic ? ", a crate behind"
                                                                                   : ", a wall behind"));
        const float32 angle = ToRadians(train.Degrees);
        const Vector3 ahead(std::cos(angle), std::sin(angle), 0.0f);
        const Vector3 normal(-std::sin(angle), std::cos(angle), 0.0f);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        std::vector<BodyHandle> pieces;
        for (int i = -2; i <= 2; ++i)
        {
            const Vector3 centre = ahead * static_cast<float32>(kPieceLength * (i + 0.5)) - normal * 0.5f;
            pieces.push_back(AddBox(world, MotionType::Kinematic, WorldPosition::FromVector3(centre),
                                    Vector3(0.5f * static_cast<float32>(kPieceLength), 0.5f, 2.0f),
                                    TurnAboutZ(train.Degrees)));
        }
        const Vector3 feet = ahead * static_cast<float32>(train.Place) + Vector3(0.0f, 0.05f, 0.0f);
        const CharacterHandle character = AddCharacter(world, WorldPosition::FromVector3(feet));
        StepWalking(world, character, 0.0f, 1.0f);
        if (train.Behind)
        {
            constexpr double kHalfThickness = 0.1;
            const CharacterSettings settings = StandingCapsule(Vector3(0.0f, 0.0f, 0.0f));
            const double gap = settings.radius + settings.skinWidth + 0.01;
            const WorldPosition place = world.GetCharacterTransform(character).position;
            pieces.push_back(AddBox(world, *train.Behind,
                                    WorldPosition{place.X - gap - kHalfThickness, place.Y + 1.2, place.Z},
                                    Vector3(static_cast<float32>(kHalfThickness), 1.0f, 2.0f), Quaternion::Identity(), 1.0f,
                                    BodySettings{}.linearDamping, kNoGravity));
        }
        const auto getPlaceOnTrain = [&]
        {
            return world.GetCharacterTransform(character).position.ExactOffsetFrom(world.GetBodyTransform(pieces[0]).position);
        };
        const Vector3F64 start = getPlaceOnTrain();
        double farthest = 0.0;
        for (int i = 0; i < 300; ++i)
        {
            for (const BodyHandle piece : pieces)
                world.SetLinearVelocity(piece, ahead * train.Speed);
            StepWalking(world, character, 0.0f, kStepSeconds);
            farthest = std::max(farthest, (getPlaceOnTrain() - start).Length());
        }
        EXPECT_TRUE(world.IsCharacterGrounded(character));
        EXPECT_LT(farthest, 0.002);
    }
}

constexpr double kFreeWay = 0.01;          // m, from the skin of the character to a body beside it
constexpr double kReach = 0.42 + kFreeWay; // m, from the axis of the character to this body
constexpr float32 kUphillDegrees = 5.0f;

Vector3 GetUphillDirection(float32 degrees = kUphillDegrees)
{
    return Vector3(std::cos(ToRadians(degrees)), std::sin(ToRadians(degrees)), 0.0f);
}

BodyHandle AddWagon(PhysicsWorld& world, float32 degrees = kUphillDegrees)
{
    return AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(8.0f, 0.5f, 4.0f),
                  TurnAboutZ(degrees));
}

// The face of the body is `way` m along X from the axis of the character. It does not touch the wagon.
BodyHandle AddBodyBeside(PhysicsWorld& world, CharacterHandle character, MotionType motion, double way,
                         float32 linearDamping = BodySettings{}.linearDamping)
{
    constexpr double kHalfThickness = 0.1;
    const WorldPosition place = world.GetCharacterTransform(character).position;
    return AddBox(world, motion, WorldPosition{place.X + way + std::copysign(kHalfThickness, way), place.Y + 1.2, place.Z},
                  Vector3(static_cast<float32>(kHalfThickness), 1.0f, 2.0f), Quaternion::Identity(), 1.0f, linearDamping,
                  kNoGravity);
}

// The crate gets the velocity of the wagon before each step, and its damping takes a part of it in the step. So the crate
// stays back, and pushes the character over the free way to the wall. A crate without damping pushes nobody.
TEST(CharacterStandStill, StandsBetweenTheWallAndACrateOfItsWagon)
{
    constexpr int kSteps = 120;
    for (const float32 damping : {0.0f, BodySettings{}.linearDamping})
    {
        for (const float32 speed : {10.0f, 27.0f})
        {
            SCOPED_TRACE(testing::Message() << speed << " m/s, damping " << damping);
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle wagon = AddWagon(world);
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
            StepWalking(world, character, 0.0f, 1.0f);
            const BodyHandle wall = AddBodyBeside(world, character, MotionType::Kinematic, -kReach);
            const BodyHandle crate = AddBodyBeside(world, character, MotionType::Dynamic, kReach, damping);
            const auto getPlaceOnWagon = [&]
            {
                return world.GetCharacterTransform(character).position.ExactOffsetFrom(world.GetBodyTransform(wagon).position);
            };
            const Vector3F64 start = getPlaceOnWagon();
            Vector3F64 last = start;
            double farthest = 0.0;
            double largestStep = 0.0;
            for (int i = 0; i < kSteps; ++i)
            {
                for (const BodyHandle body : {wagon, wall, crate})
                    world.SetLinearVelocity(body, GetUphillDirection() * speed);
                StepWalking(world, character, 0.0f, kStepSeconds);
                const Vector3F64 now = getPlaceOnWagon();
                farthest = std::max(farthest, (now - start).Length());
                largestStep = std::max(largestStep, (now - last).Length());
                last = now;
            }
            const double crateSlowerBy = speed * damping * kStepSeconds; // m/s
            const double crateStaysBack = crateSlowerBy * kSteps * kStepSeconds;
            EXPECT_NEAR(farthest, std::clamp(crateStaysBack - kFreeWay, 0.0, kFreeWay), 0.002);
            EXPECT_LT(largestStep, 0.001);
        }
    }
}

// A wall or a loose crate comes from behind with 1 m/s more than the wagon. It pushes the character along at its own
// speed, and does not throw it ahead.
TEST(CharacterStandStill, IsPushedEvenlyByAFasterBodyBehindItOnItsWagon)
{
    constexpr float32 kWagonSpeed = 10.0f;
    constexpr float32 kPusherSpeed = 11.0f;
    constexpr int kStepsToContact = 5;
    for (const float32 degrees : {0.0f, kUphillDegrees})
    {
        for (const MotionType motion : {MotionType::Kinematic, MotionType::Dynamic})
        {
            SCOPED_TRACE(testing::Message() << (motion == MotionType::Kinematic ? "a wall, " : "a crate, ") << degrees
                                            << " degrees");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle wagon = AddWagon(world, degrees);
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
            StepWalking(world, character, 0.0f, 1.0f);
            const BodyHandle pusher = AddBodyBeside(world, character, motion, -kReach);
            const auto getGap = [&]
            { return world.GetCharacterTransform(character).position.X - world.GetBodyTransform(pusher).position.X; };
            const double gapAtStart = getGap();
            for (int i = 0; i < 120; ++i)
            {
                world.SetLinearVelocity(wagon, GetUphillDirection(degrees) * kWagonSpeed);
                world.SetLinearVelocity(pusher, GetUphillDirection(degrees) * kPusherSpeed);
                StepWalking(world, character, 0.0f, kStepSeconds);
                if (i >= kStepsToContact)
                    ASSERT_NEAR(getGap(), gapAtStart - kFreeWay, 0.01) << "step " << i;
            }
        }
    }
}

TEST(CharacterStandStill, KeepsItsPlaceBesideAnotherCharacterOnItsWagon)
{
    constexpr double kDistance = 0.85; // m, between the axes of two capsules with a radius of 0.4 m
    for (const auto& [x, z] : {std::pair(-kDistance, 0.0), std::pair(kDistance, 0.0), std::pair(0.0, kDistance)})
    {
        SCOPED_TRACE(testing::Message() << "the other one at " << x << ", " << z);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle wagon = AddWagon(world);
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        CharacterSettings settings = StandingCapsule(Vector3(0.0f, 0.0f, 0.0f), CharacterMotor::Dynamic);
        settings.position = WorldPosition{x, 0.05 + x * std::tan(ToRadians(kUphillDegrees)), z};
        const CharacterHandle other = world.CreateCharacter(settings);
        for (int i = 0; i < 60; ++i)
            StepStanding(world, {character, other});
        const auto getPlaceOnWagon = [&](CharacterHandle who)
        { return world.GetCharacterTransform(who).position.ExactOffsetFrom(world.GetBodyTransform(wagon).position); };
        const Vector3F64 start = getPlaceOnWagon(character);
        const Vector3F64 startOfOther = getPlaceOnWagon(other);
        double farthest = 0.0;
        double farthestOfOther = 0.0;
        for (int i = 0; i < 120; ++i)
        {
            world.SetLinearVelocity(wagon, GetUphillDirection() * 10.0f);
            StepStanding(world, {character, other});
            farthest = std::max(farthest, (getPlaceOnWagon(character) - start).Length());
            farthestOfOther = std::max(farthestOfOther, (getPlaceOnWagon(other) - startOfOther).Length());
        }
        EXPECT_LT(farthest, 0.005);
        EXPECT_LT(farthestOfOther, 0.05);
    }
}

// A script can give a velocity along the slope. This is no jump, so behind the top the character walks down a step as always.
TEST(CharacterStandStill, WalksDownAStepBehindARampThatItWalkedUp)
{
    constexpr float32 kDegrees = 20.0f;
    constexpr float32 kStepDown = 0.2f; // m
    constexpr float32 kSpeed = 3.0f;    // m/s
    const float32 slope = ToRadians(kDegrees);
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    // The upper edge of the ramp is at the origin.
    AddBox(world, MotionType::Static,
           WorldPosition{-3.0 * std::cos(slope) + 0.5 * std::sin(slope), -3.0 * std::sin(slope) - 0.5 * std::cos(slope), 0.0},
           Vector3(3.0f, 0.5f, 4.0f), TurnAboutZ(kDegrees));
    AddBox(world, MotionType::Static, WorldPosition{10.0, -kStepDown - 0.5, 0.0}, Vector3(10.0f, 0.5f, 4.0f));
    const CharacterHandle character = world.CreateCharacter(
        StandingCapsule(Vector3(-2.0f, -2.0f * std::tan(slope) + 0.05f, 0.0f), CharacterMotor::Dynamic));
    StepWalking(world, character, 0.0f, 0.25f);
    ASSERT_TRUE(world.IsCharacterGrounded(character));
    for (int i = 0; i < 80; ++i)
    {
        Vector3 velocity = world.GetCharacterLinearVelocity(character);
        const bool isOnRamp = world.GetCharacterTransform(character).position.X < 0.0;
        velocity = isOnRamp ? Vector3(kSpeed * std::cos(slope), kSpeed * std::sin(slope), 0.0f) : Vector3(kSpeed, velocity.y, 0.0f);
        world.SetCharacterLinearVelocity(character, velocity);
        world.Step(kStepSeconds, 1);
        ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
    }
    EXPECT_GT(world.GetCharacterTransform(character).position.X, 1.0);
    EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, -kStepDown, 0.03);
}

// The underside of a wall that leans over the character pushes it aside. The way up goes on, as it does without the wall.
TEST(CharacterStandStill, JumpsHighBesideAWallThatLeansOverIt)
{
    constexpr float32 kLean = 20.0f;     // degrees from upright
    constexpr float32 kJumpSpeed = 5.0f; // m/s
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    AddBox(world, MotionType::Static, WorldPosition{0.0, -0.5, 0.0}, Vector3(10.0f, 0.5f, 10.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
    const Quaternion turn = TurnAboutZ(kLean);
    // The face of the wall starts 2 cm from the head of the character.
    const Vector3 toWall = turn.Rotate(Vector3(1.0f, 0.0f, 0.0f));
    AddBox(world, MotionType::Static, WorldPosition{0.0, 1.4, 0.0} + toWall * 0.92f, Vector3(0.5f, 6.0f, 4.0f), turn);
    StepWalking(world, character, 0.0f, 0.5f);
    world.SetCharacterLinearVelocity(character, Vector3(0.0f, kJumpSpeed, 0.0f));
    double highest = 0.0;
    for (int i = 0; i < 60; ++i)
    {
        StepWalking(world, character, 0.0f, kStepSeconds);
        highest = std::max(highest, world.GetCharacterTransform(character).position.Y);
    }
    EXPECT_GT(highest, 1.0);
}

// The character keeps the speed up that it had on the ramp, and goes a little way over the ramp with it. This is no jump: a
// game shows no fall, and the character can jump in each step.
TEST(CharacterStandStill, StaysOnTheGroundWhenItStopsOrTurnsOnARamp)
{
    constexpr float32 kSpeed = 3.0f; // m/s
    for (const float32 speedAfter : {0.0f, -kSpeed})
    {
        SCOPED_TRACE(testing::Message() << kSpeed << " m/s, then " << speedAfter << " m/s");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        AddSlopePlane(world, 20.0f);
        const CharacterHandle character =
            world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.1f, 0.0f), CharacterMotor::Dynamic));
        StepWalking(world, character, 0.0f, 0.5f);
        StepWalking(world, character, kSpeed, 1.0f);
        for (int i = 0; i < 30; ++i)
        {
            StepWalking(world, character, speedAfter, kStepSeconds);
            ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
        }
    }
}

struct WalkAcross
{
    double Highest = 0.0; // m, over the deck
    WorldPosition End{};  // on the deck
};

// The character walks along X with 2 m/s, to a body of the deck that begins at 1 m and ends at 2.5 m.
WalkAcross WalkAcrossBodyOnDeck(const Vector3& firstDeckVelocity, const Vector3& lastDeckVelocity, float32 bodyHeight)
{
    constexpr int kSteps = 150;
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle deck =
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(8.0f, 0.5f, 4.0f));
    const BodyHandle body = AddBox(world, MotionType::Kinematic, WorldPosition{1.75, 0.5 * bodyHeight, 0.0},
                                   Vector3(0.75f, 0.5f * bodyHeight, 4.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
    StepWalking(world, character, 0.0f, 1.0f);
    const WorldPosition start = world.GetCharacterTransform(character).position;
    WalkAcross walk;
    for (int i = 0; i < kSteps; ++i)
    {
        const Vector3 deckVelocity =
            firstDeckVelocity + (lastDeckVelocity - firstDeckVelocity) * (static_cast<float32>(i) / kSteps);
        world.SetLinearVelocity(deck, deckVelocity);
        world.SetLinearVelocity(body, deckVelocity);
        StepWalking(world, character, 2.0f, kStepSeconds);
        const Vector3F64 deckWay = world.GetBodyTransform(deck).position.ExactOffsetFrom(WorldPosition{0.0, -0.5, 0.0});
        const Vector3F64 way = world.GetCharacterTransform(character).position.ExactOffsetFrom(start) - deckWay;
        walk.End = WorldPosition{way.X, way.Y, way.Z};
        walk.Highest = std::max(walk.Highest, way.Y);
    }
    return walk;
}

// The library looks for a stair when a character does not reach the place that it wanted. The way of the deck must not
// count there.
TEST(CharacterStandStill, WalksUpAndDownAStairOfADeckThatMovesButNotUpAWall)
{
    constexpr float32 kStairHeight = 0.3f;
    // The round foot of the character helps, so it gets up 0.5 m with a maxStepHeight of 0.4 m, on a deck at rest too.
    constexpr float32 kWallHeight = 0.55f;
    struct DeckSpeed
    {
        float32 First;
        float32 Last;
    };
    const Vector3 toTheStair(1.0f, 0.0f, 0.0f);
    const Vector3 toTheSide(0.0f, 0.0f, 1.0f);
    for (const Vector3& direction : {toTheStair, toTheStair * -1.0f, toTheSide})
    {
        for (const DeckSpeed& speed : {DeckSpeed{0.0f, 0.0f}, DeckSpeed{3.0f, 3.0f}, DeckSpeed{10.0f, 10.0f},
                                       DeckSpeed{27.0f, 27.0f}, DeckSpeed{0.0f, 27.0f}})
        {
            SCOPED_TRACE(testing::Message() << speed.First << " to " << speed.Last << " m/s along " << direction.x << ", "
                                            << direction.z);
            const WalkAcross stair = WalkAcrossBodyOnDeck(direction * speed.First, direction * speed.Last, kStairHeight);
            EXPECT_NEAR(stair.Highest, kStairHeight, 0.02);
            EXPECT_NEAR(stair.End.Y, 0.0, 0.01);
            EXPECT_GT(stair.End.X, 4.0);
            const WalkAcross wall = WalkAcrossBodyOnDeck(direction * speed.First, direction * speed.Last, kWallHeight);
            EXPECT_NEAR(wall.Highest, 0.0, 0.01);
            EXPECT_NEAR(wall.End.X, 0.58, 0.01) << "the wall is at 1 m, and the character has 0.42 m";
        }
    }
}

struct LooseBody
{
    bool IsBall = false;         // else a tall box, which the push also turns
    double ToTheSide = 0.0;      // m, from the line on which the character walks
    float32 Velocity = 0.0f;     // m/s, on the deck, away from the character
    bool HasRailBehind = false;
};

constexpr float32 kWalkingSpeed = 2.0f;

struct PushResult
{
    double Way = 0.0;          // m, on the deck
    double LargestSpeed = 0.0; // m/s, on the deck
};

// The character walks for two seconds against a light, loose body that floats over the deck.
PushResult PushOnDeck(const Vector3& deckVelocity, const LooseBody& loose)
{
    constexpr double kHalfThickness = 0.3;
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle deck =
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(8.0f, 0.5f, 4.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
    world.SetLinearVelocity(deck, deckVelocity);
    StepWalking(world, character, 0.0f, 1.0f);

    const WorldPosition place = world.GetCharacterTransform(character).position;
    BodySettings settings{};
    SphereShapeDef sphere{};
    sphere.radius = static_cast<float32>(kHalfThickness);
    BoxShapeDef box{};
    box.halfExtents = Vector3(static_cast<float32>(kHalfThickness), 0.8f, 0.6f);
    settings.shape = loose.IsBall ? world.CreateShape(sphere) : world.CreateShape(box);
    settings.motionType = MotionType::Dynamic;
    settings.layer = Layers::Dynamic;
    settings.position = WorldPosition{place.X + kReach + kHalfThickness, place.Y + 0.9, place.Z + loose.ToTheSide};
    settings.mass = 1.0f;
    settings.gravityScale = 0.0f;
    settings.linearDamping = 0.0f;
    settings.linearVelocity = deckVelocity + Vector3(loose.Velocity, 0.0f, 0.0f);
    const BodyHandle body = world.CreateBody(settings);
    if (loose.HasRailBehind)
        world.SetLinearVelocity(
            AddBodyBeside(world, character, MotionType::Kinematic, kReach + 2.0 * kHalfThickness + kFreeWay), deckVelocity);

    const auto getPlaceOnDeck = [&]
    { return world.GetBodyTransform(body).position.X - world.GetBodyTransform(deck).position.X; };
    const double start = getPlaceOnDeck();
    PushResult result;
    for (int i = 0; i < 120; ++i)
    {
        StepWalking(world, character, kWalkingSpeed, kStepSeconds);
        result.Way = getPlaceOnDeck() - start;
        result.LargestSpeed =
            std::max(result.LargestSpeed, static_cast<double>(world.GetLinearVelocity(body).x - deckVelocity.x));
    }
    return result;
}

// The library pushes a loose body by the difference of two velocities. The one of the deck must not count there, or a body
// that already rolls away gets a push in each step. One push gives the body the speed that the character has along the
// contact, and a ball beside the way is hit at a slant. So the lower limit is a part of the speed of the character.
TEST(CharacterStandStill, PushesALooseBodyOnADeckThatMovesNoHarderThanOnADeckAtRest)
{
    struct Row
    {
        const char* What;
        LooseBody Loose;
    };
    const Vector3 toTheBody(1.0f, 0.0f, 0.0f);
    const Vector3 toTheSide(0.0f, 0.0f, 1.0f);
    constexpr float32 kLeastSpeed = 0.75f * kWalkingSpeed;
    for (const Row& row : {Row{"box", {}}, Row{"ball", {.IsBall = true}},
                           Row{"ball beside the way", {.IsBall = true, .ToTheSide = 0.3}},
                           Row{"box beside the way", {.ToTheSide = 0.3}},
                           Row{"box comes closer", {.Velocity = -1.0f}},
                           Row{"ball comes closer", {.IsBall = true, .Velocity = -1.0f}},
                           Row{"box at a rail", {.HasRailBehind = true}},
                           Row{"ball at a rail", {.IsBall = true, .HasRailBehind = true}}})
    {
        const PushResult atRest = PushOnDeck(Vector3(0.0f, 0.0f, 0.0f), row.Loose);
        SCOPED_TRACE(testing::Message() << row.What << ", at rest " << atRest.Way << " m and " << atRest.LargestSpeed
                                        << " m/s");
        for (const Vector3& direction : {toTheBody, toTheBody * -1.0f, toTheSide, toTheSide * -1.0f})
        {
            for (const float32 speed : {3.0f, 10.0f, 27.0f})
            {
                SCOPED_TRACE(testing::Message() << speed << " m/s along " << direction.x << ", " << direction.z);
                const PushResult result = PushOnDeck(direction * speed, row.Loose);
                EXPECT_LT(result.Way, atRest.Way + 0.02);
                if (row.Loose.HasRailBehind)
                    continue; // The body shakes between the character and the rail, so its speed says nothing.
                EXPECT_LT(result.LargestSpeed, atRest.LargestSpeed + 0.02);
                EXPECT_GT(result.LargestSpeed, kLeastSpeed);
            }
        }
    }
}

// What the character meets on its way over the deck. All of it goes with the deck.
struct WayOverDeck
{
    const char* What;
    std::vector<std::pair<WorldPosition, Vector3>> Boxes{}; // center and half extents
    WorldPosition Start{0.0, 0.05, 0.0};
    int JumpAtStep = -1;
    float32 JumpSpeed = 5.0f; // m/s
    float32 WalkingSpeed = 2.0f; // m/s along X
    float32 SlopeDegrees = 0.0f; // of the deck, which goes along its own slope
};

// The place of the character on the deck after each step.
std::vector<Vector3F64> GoOverDeck(const WayOverDeck& way, const Vector3& deckVelocity)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const Quaternion slope = TurnAboutZ(way.SlopeDegrees);
    std::vector<BodyHandle> deck{
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(8.0f, 0.5f, 4.0f), slope)};
    for (const auto& [center, halfExtents] : way.Boxes)
        deck.push_back(AddBox(world, MotionType::Kinematic, center, halfExtents));
    const CharacterHandle character = AddCharacter(world, way.Start);
    StepWalking(world, character, 0.0f, 1.0f);
    for (const BodyHandle body : deck)
        world.SetLinearVelocity(body, slope.Rotate(deckVelocity));
    std::vector<Vector3F64> places;
    for (int i = 0; i < 120; ++i)
    {
        const float32 fallingSpeed = world.GetCharacterLinearVelocity(character).y;
        world.SetCharacterLinearVelocity(
            character, Vector3(way.WalkingSpeed, i == way.JumpAtStep ? way.JumpSpeed : fallingSpeed, 0.0f));
        world.Step(kStepSeconds);
        places.push_back(world.GetCharacterTransform(character).position.ExactOffsetFrom(
            world.GetBodyTransform(deck.front()).position));
    }
    return places;
}

// A deck that moves is a room as each other: what the character does there does not show that the deck moves.
TEST(CharacterStandStill, GoesOverADeckThatMovesAsOverADeckAtRest)
{
    const std::pair crate{WorldPosition{2.0, 0.25, 0.0}, Vector3(0.5f, 0.25f, 2.0f)};
    const std::pair platform{WorldPosition{-1.0, 0.15, 0.0}, Vector3(1.75f, 0.15f, 2.0f)}; // its edge is at 0.75 m
    const std::pair frontWall{WorldPosition{1.6, 1.5, 0.0}, Vector3(0.1f, 1.5f, 2.0f)};
    const Vector3 ahead(1.0f, 0.0f, 0.0f);
    const Vector3 toTheSide(0.0f, 0.0f, 1.0f);
    const Vector3 aheadAndUp(1.0f, 0.3f, 0.0f);
    const Vector3 aheadAndDown(1.0f, -0.3f, 0.0f);
    const WorldPosition onPlatform{0.0, 0.35, 0.0};
    std::vector<WayOverDeck> ways{WayOverDeck{"off an edge", {platform}, onPlatform},
                                   WayOverDeck{.What = "a jump", .JumpAtStep = 20},
                                   WayOverDeck{.What = "a jump onto a crate", .Boxes = {crate}, .JumpAtStep = 20},
                                   WayOverDeck{.What = "a jump off an edge", .Boxes = {platform}, .Start = onPlatform, .JumpAtStep = 15},
                                   WayOverDeck{.What = "a jump against a wall", .Boxes = {frontWall}, .JumpAtStep = 20}};
    // Each speed gives another moment of the landing.
    for (const float32 slopeDegrees : {5.0f, 15.0f})
        for (const float32 jumpSpeed : {3.0f, 3.7f, 4.4f, 5.0f})
            ways.push_back({.What = "a jump on a slope", .JumpAtStep = 20, .JumpSpeed = jumpSpeed, .SlopeDegrees = slopeDegrees});
    for (const WayOverDeck& way : ways)
    {
        const std::vector<Vector3F64> atRest = GoOverDeck(way, Vector3(0.0f, 0.0f, 0.0f));
        for (const Vector3& direction : {ahead, ahead * -1.0f, toTheSide, aheadAndUp, aheadAndDown})
        {
            for (const float32 speed : {3.0f, 10.0f, 27.0f})
            {
                SCOPED_TRACE(testing::Message() << way.What << " of " << way.SlopeDegrees << " degrees, jump with "
                                                << way.JumpSpeed << " m/s, deck " << speed << " m/s along " << direction.x << ", "
                                                << direction.y << ", " << direction.z);
                const std::vector<Vector3F64> places = GoOverDeck(way, direction * speed);
                double farthest = 0.0;
                for (std::size_t i = 0; i < places.size(); ++i)
                    farthest = std::max(farthest, (places[i] - atRest[i]).Length());
                EXPECT_LT(farthest, 0.005);
            }
        }
    }
}

// The character walks for two seconds to the rear of a deck that goes uphill, at a loose crate. Returns its way on the deck.
double WalkAtCrateOnSlope(float32 deckSpeed, float32 crateMass, double crateToTheSide)
{
    constexpr float32 kSlopeDegrees = 5.0f;
    constexpr float32 kHalfDeck = 0.5f;
    constexpr float32 kHalfCrate = 0.4f;
    const float32 angle = ToRadians(kSlopeDegrees);
    const Vector3 uphill(std::cos(angle), std::sin(angle), 0.0f);
    const Vector3 deckNormal(-std::sin(angle), std::cos(angle), 0.0f);
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle deck = AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(30.0f, kHalfDeck, 4.0f),
                                   TurnAboutZ(kSlopeDegrees));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.55, 0.0});
    StepWalking(world, character, 0.0f, 1.0f);

    BoxShapeDef box{};
    box.halfExtents = Vector3(kHalfCrate, kHalfCrate, kHalfCrate);
    BodySettings crate{};
    crate.shape = world.CreateShape(box);
    crate.motionType = MotionType::Dynamic;
    crate.layer = Layers::Dynamic;
    crate.position = WorldPosition{0.0, 0.0, crateToTheSide} + uphill * -1.2f + deckNormal * (kHalfDeck + kHalfCrate);
    crate.rotation = TurnAboutZ(kSlopeDegrees);
    crate.mass = crateMass;
    crate.linearVelocity = uphill * deckSpeed;
    EXPECT_TRUE(world.CreateBody(crate).IsValid());
    world.SetLinearVelocity(deck, uphill * deckSpeed);
    const auto getPlaceOnDeck = [&]
    { return world.GetCharacterTransform(character).position.ExactOffsetFrom(world.GetBodyTransform(deck).position); };
    const Vector3F64 start = getPlaceOnDeck();
    for (int i = 0; i < 120; ++i)
        StepWalking(world, character, -kWalkingSpeed, kStepSeconds);
    return (getPlaceOnDeck() - start).Length();
}

TEST(CharacterStandStill, KeepsItsDeckAtALooseCrateOnASlope)
{
    struct Crate
    {
        float32 Mass;
        double ToTheSide;
    };
    for (const Crate& crate : {Crate{20.0f, 0.0}, Crate{200.0f, 0.0}, Crate{200.0f, 0.5}})
    {
        const double atRest = WalkAtCrateOnSlope(0.0f, crate.Mass, crate.ToTheSide);
        for (const float32 speed : {3.0f, 10.0f, 27.0f})
        {
            SCOPED_TRACE(testing::Message() << crate.Mass << " kg, " << crate.ToTheSide << " m to the side, " << speed << " m/s");
            EXPECT_NEAR(WalkAtCrateOnSlope(speed, crate.Mass, crate.ToTheSide), atRest, 0.5);
        }
    }
}

// The character walks for two seconds at a light crate on a deck that turns 10 degrees in a second. Returns its way on the
// deck. Such a crate turns and tumbles before it, faster than the character walks.
double WalkAtLightCrateOnDeckThatTurns(const Vector3& direction, double distance)
{
    constexpr double kFromAxis = 8.0;
    constexpr double kHalfCrate = 0.4;
    const float32 turnSpeed = ToRadians(10.0f);
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle deck =
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(30.0f, 0.5f, 30.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{kFromAxis, 0.05, 0.0});
    BoxShapeDef box{};
    box.halfExtents = Vector3(0.4f, 0.4f, 0.4f);
    BodySettings settings{};
    settings.shape = world.CreateShape(box);
    settings.motionType = MotionType::Dynamic;
    settings.layer = Layers::Dynamic;
    settings.position = WorldPosition{kFromAxis + direction.x * distance, kHalfCrate, direction.z * distance};
    settings.mass = 1.0f;
    settings.friction = 0.5f;
    settings.linearDamping = 0.0f;
    const BodyHandle crate = world.CreateBody(settings);
    EXPECT_TRUE(crate.IsValid());
    StepWalking(world, character, 0.0f, 1.0f);

    const Vector3 turn(0.0f, turnSpeed, 0.0f);
    const WorldPosition place = world.GetBodyTransform(crate).position;
    world.SetLinearVelocity(crate, Vector3::Cross(turn, Vector3(static_cast<float32>(place.X), 0.0f, static_cast<float32>(place.Z))));
    world.SetAngularVelocity(crate, turn);
    world.SetAngularVelocity(deck, turn);
    const auto getPlaceOnDeck = [&]
    {
        const auto& onDeck = world.GetBodyTransform(deck);
        const Vector3F64 offset = world.GetCharacterTransform(character).position.ExactOffsetFrom(onDeck.position);
        return onDeck.rotation.Conjugated().Rotate(
            Vector3(static_cast<float32>(offset.X), 0.0f, static_cast<float32>(offset.Z)));
    };
    const Vector3 start = getPlaceOnDeck();
    for (int i = 0; i < 120; ++i)
    {
        const Vector3 walk = world.GetBodyTransform(deck).rotation.Rotate(direction * kWalkingSpeed);
        world.SetCharacterLinearVelocity(character,
                                         Vector3(walk.x, world.GetCharacterLinearVelocity(character).y, walk.z));
        world.Step(kStepSeconds);
    }
    return (getPlaceOnDeck() - start).Length();
}

TEST(CharacterStandStill, IsNotTakenAlongByALightCrateOnADeckThatTurns)
{
    for (const Vector3& direction : {Vector3(1.0f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f)})
        for (int i = 0; i < 8; ++i)
        {
            const double distance = 1.0 + 0.04 * i;
            EXPECT_LT(WalkAtLightCrateOnDeckThatTurns(direction, distance), 4.2)
                << "along " << direction.x << ", " << direction.z << ", crate at " << distance
                << " m; a walk without a crate is 4 m";
        }
}

// The deck stops while the character is in the air. Its front wall is a part of the same body.
TEST(CharacterStandStill, StopsAtTheFrontWallWhenItsDeckStopsUnderAJump)
{
    // At 35 m/s one step is 0.58 m, and the wall is 2 cm thick.
    for (const auto& [speed, wallFace] : {std::pair{3.0f, 1.0}, std::pair{10.0f, 1.0}, std::pair{27.0f, 1.0},
                                          std::pair{35.0f, 1.0}, std::pair{35.0f, 1.15}, std::pair{35.0f, 1.3}})
    {
        SCOPED_TRACE(testing::Message() << speed << " m/s, wall at " << wallFace << " m");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        BoxShapeDef deck{};
        deck.halfExtents = Vector3(8.0f, 0.5f, 4.0f);
        BoxShapeDef wall{};
        wall.halfExtents = Vector3(0.01f, 2.0f, 4.0f);
        CompoundShapeDef cabin{};
        cabin.children.resize(2u);
        cabin.children[0].shape = world.CreateShape(deck);
        cabin.children[0].position = Vector3(0.0f, -0.5f, 0.0f);
        cabin.children[1].shape = world.CreateShape(wall);
        cabin.children[1].position = Vector3(static_cast<float32>(wallFace) + wall.halfExtents.x, 2.0f, 0.0f);
        BodySettings settings{};
        settings.shape = world.CreateShape(cabin);
        settings.motionType = MotionType::Kinematic;
        settings.layer = Layers::Dynamic;
        const BodyHandle body = world.CreateBody(settings);
        ASSERT_TRUE(body.IsValid());
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        world.SetLinearVelocity(body, Vector3(speed, 0.0f, 0.0f));
        StepWalking(world, character, 0.0f, 1.0f);
        world.SetCharacterLinearVelocity(character, Vector3(0.0f, 5.0f, 0.0f));
        world.Step(kStepSeconds);
        ASSERT_FALSE(world.IsCharacterGrounded(character));
        world.SetLinearVelocity(body, Vector3(0.0f, 0.0f, 0.0f));
        double farthest = 0.0;
        for (int i = 0; i < 90; ++i)
        {
            StepWalking(world, character, 0.0f, kStepSeconds);
            farthest = std::max(farthest, world.GetCharacterTransform(character).position.X -
                                              world.GetBodyTransform(body).position.X);
        }
        EXPECT_LT(farthest, wallFace - 0.38);
        EXPECT_TRUE(world.IsCharacterGrounded(character));
    }
}

// A train that brakes or starts while the character is in the air does not take it along: the character keeps the speed
// that the deck had at the jump. From the landing on, it goes with the deck again.
TEST(CharacterStandStill, AJumpKeepsTheSpeedThatItsDeckHadAtTheStart)
{
    struct Deck
    {
        float32 SpeedAtJump;  // m/s
        float32 SpeedInJump;  // m/s, from the next step on
        float32 SlopeDegrees; // the deck goes along its own slope
    };
    for (const Deck& deckMotion : {Deck{10.0f, 0.0f, 0.0f}, Deck{0.0f, 10.0f, 0.0f}, Deck{27.0f, 20.0f, 0.0f},
                                   Deck{10.0f, 0.0f, 5.0f}, Deck{0.0f, 10.0f, 5.0f}})
    {
        SCOPED_TRACE(testing::Message() << deckMotion.SpeedAtJump << " m/s, then " << deckMotion.SpeedInJump
                                        << " m/s, slope of " << deckMotion.SlopeDegrees << " degrees");
        constexpr double kLargestError = 0.001; // m, in one step
        const Vector3 along = TurnAboutZ(deckMotion.SlopeDegrees).Rotate(Vector3(1.0f, 0.0f, 0.0f));
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle deck = AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0},
                                       Vector3(60.0f, 0.5f, 4.0f), TurnAboutZ(deckMotion.SlopeDegrees));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 0.5f);
        world.SetLinearVelocity(deck, along * deckMotion.SpeedAtJump);
        StepWalking(world, character, 0.0f, 0.5f);
        const auto stepAlongX = [&](float32 upSpeed)
        {
            const double before = world.GetCharacterTransform(character).position.X;
            world.SetCharacterLinearVelocity(character, Vector3(0.0f, upSpeed, 0.0f));
            world.Step(kStepSeconds);
            return world.GetCharacterTransform(character).position.X - before;
        };
        stepAlongX(5.0f);
        world.SetLinearVelocity(deck, along * deckMotion.SpeedInJump);
        int stepsInAir = 0;
        for (; stepsInAir < 200; ++stepsInAir)
        {
            const double way = stepAlongX(world.GetCharacterLinearVelocity(character).y);
            if (world.IsCharacterGrounded(character))
                break; // A slope pushes the character to the side in the step of the landing.
            EXPECT_NEAR(way, along.x * deckMotion.SpeedAtJump * kStepSeconds, kLargestError)
                << "step " << stepsInAir << " in the air";
        }
        EXPECT_GT(stepsInAir, 20);
        ASSERT_TRUE(world.IsCharacterGrounded(character));
        for (int i = 0; i < 30; ++i)
            EXPECT_NEAR(stepAlongX(world.GetCharacterLinearVelocity(character).y),
                        along.x * deckMotion.SpeedInJump * kStepSeconds, kLargestError)
                << "step " << i << " after the landing";
    }
}

// One step is 0.58 m, and the wall is 2 cm thick.
TEST(CharacterStandStill, StopsAtAThinWallWhenItJumpsFromAFastDeck)
{
    constexpr float32 kSpeed = 35.0f; // m/s
    for (const double wallPlace : {10.0, 10.15, 10.3, 10.45})
    {
        SCOPED_TRACE(testing::Message() << "wall at " << wallPlace << " m");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(80.0f, 0.5f, 4.0f));
        AddBox(world, MotionType::Static, WorldPosition{wallPlace, 2.1, 0.0}, Vector3(0.01f, 2.0f, 4.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 0.5f);
        world.SetLinearVelocity(deck, Vector3(kSpeed, 0.0f, 0.0f));
        world.Step(kStepSeconds);
        world.SetCharacterLinearVelocity(character, Vector3(0.0f, 5.0f, 0.0f));
        double farthest = 0.0;
        for (int i = 0; i < 90; ++i)
        {
            world.Step(kStepSeconds);
            farthest = std::max(farthest, world.GetCharacterTransform(character).position.X);
        }
        EXPECT_NEAR(farthest, wallPlace - 0.42, 0.02);
    }
}

// The deck goes up with 60 m/s, which is 1 m in a step, and stops with 0.4 m of room over the head of the character. The
// character jumps 18 steps before that. The roof is 2 cm thick.
TEST(CharacterStandStill, StaysUnderAThinRoofWhenItJumpsFromAFastLift)
{
    constexpr float32 kHeight = 1.8f; // m, of the character
    constexpr int kStepsOfLift = 40;
    for (const float32 along : {0.0f, 10.0f}) // m/s. The second deck also goes along a fixed wall that stops the character.
    {
        SCOPED_TRACE(testing::Message() << along << " m/s along");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const Vector3 velocity(along, 60.0f, 0.0f);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(120.0f, 0.5f, 4.0f));
        const double roof = velocity.y * kStepsOfLift * kStepSeconds + kHeight + 0.4f;
        AddBox(world, MotionType::Static, WorldPosition{0.0, roof + 0.01, 0.0}, Vector3(30.0f, 0.01f, 4.0f));
        AddBox(world, MotionType::Static, WorldPosition{1.5, 40.0, 0.0}, Vector3(0.1f, 39.4f, 4.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        world.SetLinearVelocity(deck, velocity);
        for (int i = 0; i < 180; ++i)
        {
            if (i == kStepsOfLift - 18)
                world.SetCharacterLinearVelocity(character, Vector3(0.0f, 4.0f, 0.0f));
            if (i == kStepsOfLift)
                world.SetLinearVelocity(deck, Vector3(along, 0.0f, 0.0f));
            world.Step(kStepSeconds);
        }
        EXPECT_LT(world.GetCharacterTransform(character).position.Y + kHeight, roof + 0.03);
    }
}

constexpr float32 kHalfCrate = 0.4f; // m

struct LeaveOfCrate
{
    Vector3 Walk;
    int JumpAtStep; // -1: no jump
};

// The character stands on a loose crate that goes with its deck, and walks or jumps off it. Returns the horizontal way that
// the character loses in the air, against its walk with the speed that the crate had at the last step under it.
float32 LeaveCrateOnDeck(float32 degrees, float32 speed, float32 crateMass, const LeaveOfCrate& leave)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const Quaternion slope = TurnAboutZ(degrees);
    const Vector3 normal = slope.Rotate(Vector3(0.0f, 1.0f, 0.0f));
    const Vector3 velocity = slope.Rotate(Vector3(speed, 0.0f, 0.0f));
    const BodyHandle deck =
        AddBox(world, MotionType::Kinematic, WorldPosition{} + normal * -0.5f, Vector3(100.0f, 0.5f, 6.0f), slope);
    const BodyHandle crate = AddBox(world, MotionType::Dynamic, WorldPosition{} + normal * kHalfCrate,
                                    Vector3(kHalfCrate, kHalfCrate, kHalfCrate), slope, crateMass);
    const CharacterHandle character = AddCharacter(world, WorldPosition{} + normal * (2.0f * kHalfCrate + 0.05f));
    StepWalking(world, character, 0.0f, 1.0f);
    world.SetLinearVelocity(deck, velocity);
    world.SetLinearVelocity(crate, velocity);
    Vector3 crateVelocity(0.0f, 0.0f, 0.0f);
    Vector3 lostWay(0.0f, 0.0f, 0.0f);
    int stepsInAir = 0;
    for (int i = 0; i < 90; ++i)
    {
        const bool stood = world.IsCharacterGrounded(character);
        const WorldPosition before = world.GetCharacterTransform(character).position;
        const float32 up = i == leave.JumpAtStep ? 4.0f : world.GetCharacterLinearVelocity(character).y;
        world.SetCharacterLinearVelocity(character, Vector3(leave.Walk.x, up, leave.Walk.z));
        world.Step(kStepSeconds);
        if (stood)
            crateVelocity = world.GetLinearVelocity(crate);
        if (world.IsCharacterGrounded(character))
            continue;
        ++stepsInAir;
        const Vector3 way = world.GetCharacterTransform(character).position - before;
        lostWay = lostWay + (crateVelocity + leave.Walk) * kStepSeconds - way;
    }
    EXPECT_GT(stepsInAir, 10);
    return std::hypot(lostWay.x, lostWay.z);
}

// In the air the crate is still beside the character, and already at its new place.
TEST(CharacterStandStill, KeepsTheSpeedOfALooseCrateThatItLeaves)
{
    for (const LeaveOfCrate& leave :
         {LeaveOfCrate{Vector3(-2.0f, 0.0f, 0.0f), -1}, LeaveOfCrate{Vector3(2.0f, 0.0f, 0.0f), -1},
          LeaveOfCrate{Vector3(0.0f, 0.0f, 2.0f), -1}, LeaveOfCrate{Vector3(-2.0f, 0.0f, 0.0f), 4}})
        for (const float32 speed : {3.0f, 10.0f, 27.0f})
            EXPECT_LT(LeaveCrateOnDeck(5.0f, speed, 200.0f, leave), 0.05f)
                << speed << " m/s, walk " << leave.Walk.x << " " << leave.Walk.z << ", jump at step " << leave.JumpAtStep;
}

// The crate brakes, overtakes the character, or goes back, to the side or down after the jump.
TEST(CharacterStandStill, AJumpKeepsTheSpeedThatALooseCrateHadAtTheStart)
{
    const auto wayInAir = [](const Vector3* crateVelocity)
    {
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const Vector3 speed(10.0f, 0.0f, 0.0f);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(100.0f, 0.5f, 6.0f));
        const BodyHandle crate = AddBox(world, MotionType::Dynamic, WorldPosition{0.0, kHalfCrate, 0.0},
                                        Vector3(kHalfCrate, kHalfCrate, kHalfCrate), Quaternion::Identity(), 20.0f);
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 2.0 * kHalfCrate + 0.05, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        world.SetLinearVelocity(deck, speed);
        world.SetLinearVelocity(crate, speed);
        world.Step(kStepSeconds);
        const WorldPosition start = world.GetCharacterTransform(character).position;
        world.SetCharacterLinearVelocity(character, Vector3(0.0f, 4.0f, 0.0f));
        for (int i = 0; i < 30; ++i)
        {
            if (i == 4 && crateVelocity)
                world.SetLinearVelocity(crate, *crateVelocity);
            world.Step(kStepSeconds);
        }
        return world.GetCharacterTransform(character).position - start;
    };
    const Vector3 expected = wayInAir(nullptr);
    for (const Vector3& velocity : {Vector3(0.0f, 0.0f, 0.0f), Vector3(25.0f, 0.0f, 0.0f), Vector3(-5.0f, 0.0f, 0.0f),
                                    Vector3(10.0f, 0.0f, 15.0f), Vector3(10.0f, -10.0f, 0.0f)})
        EXPECT_LT((wayInAir(&velocity) - expected).Length(), 0.01f)
            << "crate at " << velocity.x << " " << velocity.y << " " << velocity.z << " m/s";
}

// The character keeps the speed of the deck in the air, and the pier does not carry it.
TEST(CharacterStandStill, AJumpFromADeckEndsOnTheFixedGroundBesideIt)
{
    for (const float32 speed : {3.0f, 10.0f})
    {
        SCOPED_TRACE(testing::Message() << speed << " m/s");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 2.0f));
        AddBox(world, MotionType::Static, WorldPosition{0.0, -0.5, 14.0}, Vector3(40.0f, 0.5f, 11.9f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 1.0});
        StepWalking(world, character, 0.0f, 0.5f);
        world.SetLinearVelocity(deck, Vector3(speed, 0.0f, 0.0f));
        const auto step = [&](float32 upSpeed)
        {
            world.SetCharacterLinearVelocity(character, Vector3(0.0f, upSpeed, 4.0f));
            world.Step(kStepSeconds);
            return world.GetCharacterTransform(character).position.X;
        };
        double last = step(5.0f);
        int stepsInAir = 0;
        for (; stepsInAir < 90 && !world.IsCharacterGrounded(character); ++stepsInAir)
        {
            const double now = step(world.GetCharacterLinearVelocity(character).y);
            EXPECT_NEAR(now - last, speed * kStepSeconds, 1.0e-3) << "step " << stepsInAir;
            last = now;
        }
        EXPECT_GT(stepsInAir, 50);
        ASSERT_TRUE(world.IsCharacterGrounded(character));
        for (int i = 0; i < 30; ++i)
            EXPECT_NEAR(step(world.GetCharacterLinearVelocity(character).y), last, 1.0e-3) << "step " << i << " on the pier";
    }
}

// The ramp goes on under the character, through a thin wall. The wall is fixed, or a body that a game can move. Such a body
// rests, or it goes the same way more slowly.
TEST(CharacterStandStill, StopsAtAWallWhenItsRampGoesOn)
{
    struct Wall
    {
        const char* What;
        MotionType Motion;
        float32 Speed; // m/s
    };
    constexpr float32 kRampSpeed = 35.0f; // in one step, the axis of the character would come behind the wall
    constexpr double kWallFace = 1.0;
    for (const Wall& wall : {Wall{"fixed", MotionType::Static, 0.0f}, Wall{"at rest", MotionType::Kinematic, 0.0f},
                             Wall{"slower", MotionType::Kinematic, 0.6f * kRampSpeed},
                             Wall{"much slower", MotionType::Kinematic, 1.0f}})
    {
        SCOPED_TRACE(wall.What);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle ramp = AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(8.0f, 0.5f, 4.0f),
                                       TurnAboutZ(20.0f));
        const BodyHandle wallBody =
            AddBox(world, wall.Motion, WorldPosition{kWallFace + 0.025, 0.0, 0.0}, Vector3(0.025f, 10.0f, 4.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.8, 0.0});
        StepWalking(world, character, 0.0f, 2.0f);
        const auto getWayToWall = [&]
        {
            return world.GetBodyTransform(wallBody).position.X - 0.025 - world.GetCharacterTransform(character).position.X;
        };
        for (int i = 0; i < 60; ++i)
        {
            world.SetLinearVelocity(ramp, Vector3(kRampSpeed, 0.0f, 0.0f));
            if (wall.Motion == MotionType::Kinematic)
                world.SetLinearVelocity(wallBody, Vector3(wall.Speed, 0.0f, 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
            ASSERT_GT(getWayToWall(), 0.38) << "step " << i;
        }
        EXPECT_LT(getWayToWall(), 0.5);
    }
}

// The room under the roof gets lower than the character. The roof is solid, and the lift goes into the character. The
// dynamic motor cannot do this: the lift pushes the head of its body into the roof.
TEST(CharacterStandStill, StaysUnderARoofWhenItsLiftLeavesTooLittleRoom)
{
    constexpr double kRoom = 1.0; // m, when the lift is up
    constexpr double kCharacterHeight = 1.8;
    constexpr int kStepsUp = 40;
    for (const MotionType roof : {MotionType::Static, MotionType::Kinematic})
    {
        for (const float32 speed : {3.0f, 10.0f, 30.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << speed << " m/s, " << (roof == MotionType::Static ? "static" : "kinematic") << " roof");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle lift =
                AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
            StepWalking(world, character, 0.0f, 0.5f);
            const double underside = kStepsUp * kStepSeconds * speed + kRoom;
            AddBox(world, roof, WorldPosition{0.0, underside + 0.1, 0.0}, Vector3(6.0f, 0.1f, 6.0f));
            for (int i = 0; i < 2 * kStepsUp; ++i)
            {
                world.SetLinearVelocity(lift, Vector3(0.0f, i < kStepsUp ? speed : 0.0f, 0.0f));
                StepWalking(world, character, 0.0f, kStepSeconds);
                ASSERT_LT(world.GetCharacterTransform(character).position.Y + kCharacterHeight, underside) << "step " << i;
            }
        }
    }
}

// No place is right for the character in a crush, and it can end over a thin roof. But the lift gives it no speed: else the
// character would fly up from there. With no room at all, a roof of 0.1 m can still let the dynamic character fly up.
TEST(CharacterStandStill, GetsNoSpeedFromALiftThatCrushesIt)
{
    constexpr double kRoom = 0.3; // m, when the lift is up
    constexpr float32 kRoofHalfThickness = 0.05f;
    constexpr int kStepsUp = 40;
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        for (const float32 speed : {10.0f, 30.0f, 60.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << (motor == CharacterMotor::Kinematic ? "kinematic, " : "dynamic, ") << speed
                                            << " m/s");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle lift =
                AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
            const CharacterHandle character =
                world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
            StepWalking(world, character, 0.0f, 0.5f);
            const double underside = kStepsUp * kStepSeconds * speed + kRoom;
            AddBox(world, MotionType::Static, WorldPosition{0.0, underside + kRoofHalfThickness, 0.0},
                   Vector3(6.0f, kRoofHalfThickness, 6.0f));
            for (int i = 0; i < 2 * kStepsUp; ++i)
            {
                const bool goesUp = i < kStepsUp;
                world.SetLinearVelocity(lift, Vector3(0.0f, goesUp ? speed : 0.0f, 0.0f));
                StepWalking(world, character, 0.0f, kStepSeconds);
                if (!goesUp)
                    ASSERT_LT(world.GetCharacterLinearVelocity(character).y, 0.5f) << "step " << i;
            }
            EXPECT_LT(world.GetCharacterTransform(character).position.Y, underside + 2.0f * kRoofHalfThickness + 0.05);
        }
    }
}

// A lift takes the character up to a roof that slopes. There is room to the side, so the character goes there. It goes
// neither into the roof nor into the lift.
TEST(CharacterStandStill, GoesAsideUnderASlopingRoofWhenItsLiftGoesUp)
{
    constexpr double kRoofOverLift = 2.5; // m, over the character's place
    constexpr double kHeadCentre = 1.4;   // m, over the feet
    constexpr double kRadius = 0.4;
    constexpr double kRise = 1.5; // m
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        for (const float32 slope : {45.0f, 30.0f, 20.0f}) // degrees from level
        {
            for (const float32 speed : {1.0f, 3.0f}) // m/s
            {
                SCOPED_TRACE(testing::Message() << (motor == CharacterMotor::Kinematic ? "kinematic, " : "dynamic, ") << slope
                                                << " degrees, " << speed << " m/s");
                PhysicsWorld world(SmallDeterministicSettings(), nullptr);
                const BodyHandle lift =
                    AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(30.0f, 0.5f, 4.0f));
                const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
                const Quaternion turn = TurnAboutZ(-slope);
                const Vector3 down = turn.Rotate(Vector3(0.0f, -1.0f, 0.0f));
                AddBox(world, MotionType::Static, WorldPosition{0.0, kRoofOverLift, 0.0} + down * -0.5f,
                       Vector3(30.0f, 0.5f, 4.0f), turn);
                StepWalking(world, character, 0.0f, 0.5f);
                const int steps = static_cast<int>(kRise / (speed * kStepSeconds));
                for (int i = 0; i < steps; ++i)
                {
                    world.SetLinearVelocity(lift, Vector3(0.0f, speed, 0.0f));
                    StepWalking(world, character, 0.0f, kStepSeconds);
                    const WorldPosition feet = world.GetCharacterTransform(character).position;
                    ASSERT_GT(feet.Y, world.GetBodyTransform(lift).position.Y + 0.5 - 0.03) << "in the lift, step " << i;
                    const double headToRoof = feet.X * -down.x + (feet.Y + kHeadCentre - kRoofOverLift) * -down.y;
                    ASSERT_LT(headToRoof + kRadius, 0.03) << "in the roof, step " << i;
                }
            }
        }
    }
}

struct JumpAtWall
{
    int StepsInAir = 0;
    double FarthestFromWall = 0.0; // m, from the place at the start
};

// The deck slopes down toward a wall and presses the character against it. Nothing sets the velocity in the air.
JumpAtWall JumpAtWallOnDeckThatGoesDownhill(float32 deckSpeed, float32 jumpSpeed)
{
    constexpr int kMostSteps = 120;
    const Quaternion turn = TurnAboutZ(-30.0f);
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle deck =
        AddBox(world, MotionType::Kinematic, WorldPosition::FromVector3(turn.Rotate(Vector3(0.0f, -0.5f, 0.0f))),
               Vector3(40.0f, 0.5f, 4.0f), turn);
    const CharacterHandle character =
        world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.1f, 0.0f), CharacterMotor::Dynamic));
    AddBox(world, MotionType::Static, WorldPosition{0.95, 0.0, 0.0}, Vector3(0.5f, 30.0f, 4.0f));
    world.SetLinearVelocity(deck, turn.Rotate(Vector3(deckSpeed, 0.0f, 0.0f)));
    StepWalking(world, character, 0.0f, 0.5f);
    EXPECT_TRUE(world.IsCharacterGrounded(character));
    const WorldPosition start = world.GetCharacterTransform(character).position;
    world.SetCharacterLinearVelocity(character, Vector3(0.0f, jumpSpeed, 0.0f));
    JumpAtWall jump;
    WorldPosition feet;
    do
    {
        world.Step(kStepSeconds);
        ++jump.StepsInAir;
        feet = world.GetCharacterTransform(character).position;
        jump.FarthestFromWall = std::max(jump.FarthestFromWall, start.X - feet.X);
    } while (feet.Y > start.Y && jump.StepsInAir < kMostSteps);
    return jump;
}

// The deck goes on downhill under a character that a wall holds. The character does not take a part of this way into the
// air: it falls as fast as over a deck at rest, and straight down.
TEST(CharacterStandStill, JumpsAtAWallAsOverADeckAtRestWhenItsDeckGoesOnDownhill)
{
    for (const float32 jumpSpeed : {1.5f, 6.0f}) // m/s, a low jump stays in reach of the deck
    {
        const JumpAtWall overDeckAtRest = JumpAtWallOnDeckThatGoesDownhill(0.0f, jumpSpeed);
        ASSERT_NEAR(overDeckAtRest.StepsInAir, 12.0f * jumpSpeed, 2);
        for (const float32 deckSpeed : {2.0f, 10.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << "jump " << jumpSpeed << " m/s, deck " << deckSpeed << " m/s");
            const JumpAtWall jump = JumpAtWallOnDeckThatGoesDownhill(deckSpeed, jumpSpeed);
            EXPECT_NEAR(jump.StepsInAir, overDeckAtRest.StepsInAir, 1);
            EXPECT_LT(jump.FarthestFromWall, 0.02);
        }
    }
}

constexpr float32 kLedgeUnderside = 3.0f; // m, over the start of the lift
constexpr float32 kLedgeHalfThickness = 0.15f;

struct Block
{
    Vector3 Centre;
    Vector3 HalfExtents;
};

// A floor above the lift that ends at `edge`, over the character at x = 0. `side` is 1 for a floor to the right of its edge.
Block LedgeFrom(float32 edge, float32 side = 1.0f)
{
    return {Vector3(edge + side * 3.0f, kLedgeUnderside + kLedgeHalfThickness, 0.0f), Vector3(3.0f, kLedgeHalfThickness, 5.0f)};
}

// How deep a standing character is in the block, in meters. Negative when it is beside it.
double DepthIn(const Block& block, const WorldPosition& feet)
{
    constexpr double kRadius = 0.4;
    constexpr double kAxisLow = 0.4; // m, over the feet
    constexpr double kAxisHigh = 1.4;
    const auto getDistance = [](double low, double high, double centre, double halfExtent)
    { return std::max({low - centre - halfExtent, centre - halfExtent - high, 0.0}); };
    return kRadius - std::hypot(getDistance(feet.X, feet.X, block.Centre.x, block.HalfExtents.x),
                                getDistance(feet.Y + kAxisLow, feet.Y + kAxisHigh, block.Centre.y, block.HalfExtents.y),
                                getDistance(feet.Z, feet.Z, block.Centre.z, block.HalfExtents.z));
}

// A lift goes up past a floor that covers the character in part or whole. There is room beside the floor, so the character goes
// there, and it rides on. It goes neither into the floor nor through the lift, and it does not jump aside.
void ExpectRidesPastEachLedge(CharacterMotor motor)
{
    constexpr float32 kRadius = 0.4f;
    constexpr float32 kLiftTopAtEnd = 6.0f;
    // The library stops a dynamic character only after its step.
    const double mostInLedge = motor == CharacterMotor::Dynamic ? 0.12 : 0.0;
    // The ledge is on the right. The other block leaves an opening with a corner, or one that is little wider than the
    // character.
    struct Opening
    {
        const char* Name;
        float32 Cover; // m, of the width of the character
        std::optional<Block> Other;
    };
    const Block besideCorner{Vector3(0.0f, kLedgeUnderside + kLedgeHalfThickness, 3.0f - 0.1f),
                             Vector3(5.0f, kLedgeHalfThickness, 3.0f)};
    const std::vector<Opening> openings = {{"over half of it", 0.45f, std::nullopt},
                                           {"over the most of it", 0.6f, std::nullopt},
                                           {"over the whole of it", 0.8f, std::nullopt},
                                           {"at a corner", 0.6f, besideCorner},
                                           {"at a narrow opening", 0.6f, LedgeFrom(kRadius - 0.6f - 0.9f, -1.0f)}};
    for (const Opening& opening : openings)
    {
        for (const float32 speed : {1.0f, 3.0f, 10.0f, 20.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << opening.Name << ", " << speed << " m/s");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle lift =
                AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
            const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
            std::vector<Block> blocks = {LedgeFrom(kRadius - opening.Cover)};
            if (opening.Other)
                blocks.push_back(*opening.Other);
            for (const Block& block : blocks)
                AddBox(world, MotionType::Static, WorldPosition{} + block.Centre, block.HalfExtents);
            StepWalking(world, character, 0.0f, 0.5f);
            const int steps = static_cast<int>(kLiftTopAtEnd / (speed * kStepSeconds));
            WorldPosition before = world.GetCharacterTransform(character).position;
            const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
            for (int i = 0; i < steps; ++i)
            {
                world.SetLinearVelocity(lift, Vector3(0.0f, speed, 0.0f));
                StepWalking(world, character, 0.0f, kStepSeconds);
                const WorldPosition feet = world.GetCharacterTransform(character).position;
                for (const Block& block : blocks)
                    ASSERT_LE(DepthIn(block, feet), mostInLedge) << "step " << i;
                ASSERT_LT(std::hypot(feet.X - before.X, feet.Z - before.Z), 4.5 * speed * kStepSeconds + 0.05)
                    << "step " << i;
                before = feet;
            }
            // The library takes memory once for each block that a dynamic character touches for the first time.
            EXPECT_LE(allocations.Count(), motor == CharacterMotor::Dynamic ? blocks.size() : 0u);
            EXPECT_NEAR(before.Y, world.GetBodyTransform(lift).position.Y + 0.5, 0.1);
        }
    }
}

TEST(CharacterStandStill, GoesFromUnderALedgeAndRidesOn)
{
    ExpectRidesPastEachLedge(CharacterMotor::Kinematic);
}

TEST(CharacterStandStill, GoesFromUnderALedgeAndRidesOnWithTheDynamicMotor)
{
    ExpectRidesPastEachLedge(CharacterMotor::Dynamic);
}

// A lift floor of blocks, about its place at the start. They are one body or a body each.
struct LiftFloor
{
    const char* Name;
    std::vector<Block> Blocks;
    bool IsOneBody = false;
};

std::vector<BodyHandle> AddLift(PhysicsWorld& world, const LiftFloor& liftFloor)
{
    std::vector<BodyHandle> parts;
    CompoundShapeDef oneBody{};
    for (const Block& block : liftFloor.Blocks)
    {
        if (!liftFloor.IsOneBody)
        {
            parts.push_back(AddBox(world, MotionType::Kinematic, WorldPosition{} + block.Centre, block.HalfExtents));
            continue;
        }
        BoxShapeDef box{};
        box.halfExtents = block.HalfExtents;
        oneBody.children.push_back({.shape = world.CreateShape(box), .position = block.Centre});
    }
    if (liftFloor.IsOneBody)
    {
        BodySettings settings{};
        settings.shape = world.CreateShape(oneBody);
        settings.motionType = MotionType::Kinematic;
        settings.layer = Layers::Kinematic;
        parts.push_back(world.CreateBody(settings));
    }
    return parts;
}

// The way past a ledge leads over the seams of the lift floor, or over its curb. They are no walls: the character goes over
// them and rides on, and they do not throw it up.
void ExpectRidesPastLedgesOnEachFloor(CharacterMotor motor)
{
    const Block wholeFloor{Vector3(0.0f, -0.5f, 0.0f), Vector3(4.0f, 0.5f, 4.0f)};
    const auto curb = [](float32 x, float32 height)
    { return Block{Vector3(x, 0.5f * height, 0.0f), Vector3(0.05f, 0.5f * height, 4.0f)}; };
    std::vector<Block> tiles;
    for (int x = -6; x < 6; ++x)
    {
        for (int z = -6; z < 6; ++z)
            tiles.push_back({Vector3(0.5f * x + 0.375f, -0.5f, 0.5f * z + 0.375f), Vector3(0.25f, 0.5f, 0.25f)});
    }
    const std::vector<LiftFloor> floors = {{"tiles", tiles},
                                           {"tiles in one body", tiles, true},
                                           {"a curb of 5 cm", {wholeFloor, curb(-0.8f, 0.05f)}},
                                           {"a curb of 30 cm", {wholeFloor, curb(-0.675f, 0.3f)}},
                                           {"a curb of 30 cm at its feet", {wholeFloor, curb(-0.55f, 0.3f)}}};
    const Block besideCorner{Vector3(0.0f, kLedgeUnderside + kLedgeHalfThickness, 3.0f - 0.1f),
                             Vector3(5.0f, kLedgeHalfThickness, 3.0f)};
    // m, the edge of the ledge. The character stands at 0 and is 0.4 m wide to each side.
    const std::vector<std::pair<float32, bool>> openings = {{-0.05f, false}, {-0.25f, false}, {-0.25f, true}};
    for (const LiftFloor& liftFloor : floors)
    {
        for (const auto& [edge, isCorner] : openings)
        {
            for (const float32 speed : {1.0f, 3.0f, 10.0f}) // m/s
            {
                SCOPED_TRACE(testing::Message() << liftFloor.Name << ", edge at " << edge << (isCorner ? " m, corner, " : " m, ")
                                                << speed << " m/s");
                PhysicsWorld world(SmallDeterministicSettings(), nullptr);
                const std::vector<BodyHandle> lift = AddLift(world, liftFloor);
                const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
                std::vector<Block> ledges = {LedgeFrom(edge)};
                if (isCorner)
                    ledges.push_back(besideCorner);
                for (const Block& ledge : ledges)
                    AddBox(world, MotionType::Static, WorldPosition{} + ledge.Centre, ledge.HalfExtents);
                StepWalking(world, character, 0.0f, 0.5f);
                const int steps = static_cast<int>(6.0f / (speed * kStepSeconds));
                double overLift = 0.0; // m
                for (int i = 0; i < steps; ++i)
                {
                    for (const BodyHandle& part : lift)
                        world.SetLinearVelocity(part, Vector3(0.0f, speed, 0.0f));
                    StepWalking(world, character, 0.0f, kStepSeconds);
                    const WorldPosition feet = world.GetCharacterTransform(character).position;
                    overLift = feet.Y - (i + 1) * static_cast<double>(speed * kStepSeconds);
                    ASSERT_LT(overLift, 0.35) << "step " << i;
                    if (motor == CharacterMotor::Kinematic)
                    {
                        for (const Block& ledge : ledges)
                            ASSERT_LT(DepthIn(ledge, feet), 0.02) << "step " << i;
                    }
                }
                EXPECT_GT(overLift, -0.1);
            }
        }
    }
}

TEST(CharacterStandStill, GoesFromUnderALedgeOnALiftFloorOfParts)
{
    ExpectRidesPastLedgesOnEachFloor(CharacterMotor::Kinematic);
}

TEST(CharacterStandStill, GoesFromUnderALedgeOnALiftFloorOfPartsWithTheDynamicMotor)
{
    ExpectRidesPastLedgesOnEachFloor(CharacterMotor::Dynamic);
}

// The nearest place without a ledge over it is behind a wall of the world or of the lift. The character takes the next one.
TEST(CharacterStandStill, GoesFromUnderALedgeOnTheSideWithoutAWall)
{
    for (const bool isWallOfLift : {false, true})
    {
        SCOPED_TRACE(isWallOfLift ? "a wall of the lift" : "a wall of the world");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle lift =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
        const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f)));
        const float32 ledgeCentre = kLedgeUnderside + kLedgeHalfThickness;
        AddBox(world, MotionType::Static, WorldPosition{2.8, ledgeCentre, 0.0}, Vector3(3.0f, kLedgeHalfThickness, 0.3f));
        const BodyHandle wall = AddBox(world, isWallOfLift ? MotionType::Kinematic : MotionType::Static,
                                       WorldPosition{-1.0, 3.5, 0.0}, Vector3(0.5f, 3.4f, 4.0f));
        StepWalking(world, character, 0.0f, 0.5f);
        for (int i = 0; i < 180; ++i)
        {
            world.SetLinearVelocity(lift, Vector3(0.0f, 2.0f, 0.0f));
            if (isWallOfLift)
                world.SetLinearVelocity(wall, Vector3(0.0f, 2.0f, 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
        }
        EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, world.GetBodyTransform(lift).position.Y + 0.5, 0.1);
    }
}

// A loose crate stands on the free side of the ledge. The character pushes it out of its way.
TEST(CharacterStandStill, PushesACrateAwayWhenItGoesFromUnderALedge)
{
    for (const float32 speed : {1.0f, 3.0f, 10.0f}) // m/s
    {
        SCOPED_TRACE(speed);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle lift =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f));
        const BodyHandle crate = AddBox(world, MotionType::Dynamic, WorldPosition{-0.85, 0.51, 0.0},
                                        Vector3(0.4f, 0.5f, 0.4f), Quaternion::Identity(), 20.0f);
        const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f)));
        const Block ledge = LedgeFrom(-0.2f);
        AddBox(world, MotionType::Static, WorldPosition{} + ledge.Centre, ledge.HalfExtents);
        StepWalking(world, character, 0.0f, 0.5f);
        const int steps = static_cast<int>(6.0f / (speed * kStepSeconds));
        for (int i = 0; i < steps; ++i)
        {
            world.SetLinearVelocity(lift, Vector3(0.0f, speed, 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
        }
        EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, world.GetBodyTransform(lift).position.Y + 0.5, 0.1);
        EXPECT_LT(world.GetBodyTransform(crate).position.X, -0.95);
    }
}

// A level deck carries the character to a wall that leans over it, and slides on under it. Nothing takes the room away, so
// the character stands still there.
void ExpectStandsStillAtLeaningWall(CharacterMotor motor)
{
    constexpr float32 kDeckSpeed = 5.0f; // m/s
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle deck =
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(30.0f, 0.5f, 4.0f));
    const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
    AddBox(world, MotionType::Static, WorldPosition{2.0, 1.5, 0.0}, Vector3(0.2f, 3.0f, 8.0f), TurnAboutZ(10.0f));
    StepWalking(world, character, 0.0f, 0.5f);
    const auto ride = [&](float32 seconds)
    {
        world.SetLinearVelocity(deck, Vector3(kDeckSpeed, 0.0f, 0.0f));
        StepWalking(world, character, 0.0f, seconds);
        return world.GetCharacterTransform(character).position;
    };
    WorldPosition before = ride(1.0f);
    for (int i = 0; i < 120; ++i)
    {
        const WorldPosition now = ride(kStepSeconds);
        ASSERT_LT(now.ExactOffsetFrom(before).Length(), 0.005) << "step " << i;
        before = now;
    }
}

TEST(CharacterStandStill, StandsStillAtAWallThatLeansOverItsDeck)
{
    ExpectStandsStillAtLeaningWall(CharacterMotor::Kinematic);
}

TEST(CharacterStandStill, StandsStillAtAWallThatLeansOverItsDeckWithTheDynamicMotor)
{
    ExpectStandsStillAtLeaningWall(CharacterMotor::Dynamic);
}

// Upright walls take no room away over the character, so nothing sends it out of their corner.
TEST(CharacterStandStill, StandsStillInACornerOfWallsWhenItsLiftGoesUpIntoIt)
{
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        SCOPED_TRACE(motor == CharacterMotor::Kinematic ? "kinematic" : "dynamic");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle lift =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(20.0f, 0.5f, 20.0f));
        const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
        AddBox(world, MotionType::Static, WorldPosition{1.0, 0.0, 0.0}, Vector3(0.5f, 20.0f, 10.0f));
        AddBox(world, MotionType::Static, WorldPosition{0.0, 0.0, 1.0}, Vector3(10.0f, 20.0f, 0.5f));
        StepWalking(world, character, 0.0f, 0.5f);
        const auto ride = [&](float32 seconds)
        {
            world.SetLinearVelocity(lift, Vector3(3.0f, 1.0f, 3.0f));
            StepWalking(world, character, 0.0f, seconds);
            return world.GetCharacterTransform(character).position;
        };
        WorldPosition before = ride(1.0f);
        for (int i = 0; i < 60; ++i)
        {
            const WorldPosition now = ride(kStepSeconds);
            ASSERT_LT(std::hypot(now.X - before.X, now.Z - before.Z), 0.005) << "step " << i;
            before = now;
        }
    }
}

// The way to the free side of the ledge leads through the rail of the lift, or through a thin wall of its cabin. The
// character stays on its side of it, also when it slides fast beside the ledge.
void ExpectStaysBehindRail(CharacterMotor motor, float32 ledgeEdge, const Block& rail, float32 speed)
{
    SCOPED_TRACE(testing::Message() << "ledge at " << ledgeEdge << " m, rail at " << rail.Centre.x << " m, " << speed << " m/s");
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const std::vector<BodyHandle> lift = {
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f)),
        AddBox(world, MotionType::Kinematic, WorldPosition{} + rail.Centre, rail.HalfExtents)};
    const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
    const Block ledge = LedgeFrom(ledgeEdge);
    AddBox(world, MotionType::Static, WorldPosition{} + ledge.Centre, ledge.HalfExtents);
    StepWalking(world, character, 0.0f, 0.5f);
    for (int i = 0; i < 120; ++i)
    {
        for (const BodyHandle& part : lift)
            world.SetLinearVelocity(part, Vector3(0.0f, speed, 0.0f));
        StepWalking(world, character, 0.0f, kStepSeconds);
        ASSERT_GT(world.GetCharacterTransform(character).position.X, rail.Centre.x) << "step " << i;
    }
}

TEST(CharacterStandStill, StaysBehindTheRailOfItsLiftUnderALedge)
{
    const Block rail{Vector3(-0.6f, 0.5f, 0.0f), Vector3(0.05f, 0.5f, 4.0f)};
    const Block wallOfCabin{Vector3(-0.52f, 1.25f, 0.0f), Vector3(0.02f, 1.25f, 4.0f)};
    ExpectStaysBehindRail(CharacterMotor::Kinematic, -0.4f, rail, 1.0f);
    ExpectStaysBehindRail(CharacterMotor::Kinematic, 0.05f, wallOfCabin, 10.0f);
}

TEST(CharacterStandStill, StaysBehindTheRailOfItsLiftUnderALedgeWithTheDynamicMotor)
{
    const Block wallOfCabin{Vector3(-0.62f, 1.25f, 0.0f), Vector3(0.02f, 1.25f, 4.0f)};
    ExpectStaysBehindRail(CharacterMotor::Dynamic, -0.05f, wallOfCabin, 10.0f);
}

// The front edge of a deck comes in under a character that stands half over it, and a wall holds the character. The edge
// lifts it onto the deck, and does not throw it up.
TEST(CharacterStandStill, IsNotThrownUpByTheEdgeOfADeck)
{
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        for (const float32 stepHeight : {0.4f, 0.0f}) // m
        {
            for (const float32 speed : {3.0f, 10.0f, 27.0f}) // m/s
            {
                for (int place = 1; place <= 13; ++place)
                {
                    const double overEdge = 0.02 * place; // m, from the edge to the middle of the character
                    SCOPED_TRACE(testing::Message() << (motor == CharacterMotor::Kinematic ? "kinematic, " : "dynamic, ")
                                                    << speed << " m/s, " << overEdge << " m over the edge, step height "
                                                    << stepHeight);
                    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
                    const BodyHandle deck = AddBox(world, MotionType::Kinematic, WorldPosition{-4.0 - overEdge, -0.5, 0.0},
                                                   Vector3(4.0f, 0.5f, 4.0f));
                    CharacterSettings settings = StandingCapsule(Vector3(0.0f, 0.02f, 0.0f), motor);
                    settings.maxStepHeight = stepHeight;
                    const CharacterHandle character = world.CreateCharacter(settings);
                    AddBox(world, MotionType::Static, WorldPosition{0.95, 0.0, 0.0}, Vector3(0.5f, 40.0f, 4.0f));
                    StepWalking(world, character, 0.0f, 0.5f);
                    double highest = 0.0;
                    for (int i = 0; i < 60; ++i)
                    {
                        world.SetLinearVelocity(deck, Vector3(speed, 0.0f, 0.0f));
                        StepWalking(world, character, 0.0f, kStepSeconds);
                        highest = std::max(highest, world.GetCharacterTransform(character).position.Y);
                        ASSERT_LT(world.GetCharacterLinearVelocity(character).y, 0.5f) << "step " << i;
                    }
                    // The round end of the character lets the edge lift it by the way of the edge in one step.
                    EXPECT_LT(highest, 0.02 + 1.5 * speed * kStepSeconds);
                }
            }
        }
    }
}

// A wall that ends in the air holds the character on the deck. When the deck is away, the character falls past the wall onto
// a slope that is too steep, and slides down it in the direction into which the deck pushed it. The near slope is in reach
// before the wall is out of it, so the character is never in free air.
TEST(CharacterStandStill, SlidesFasterAndFasterBelowTheWallThatHeldIt)
{
    constexpr float32 kDegrees = 60.0f;
    const float32 slope = ToRadians(kDegrees);
    for (const double height : {10.0, 2.0}) // m, of the deck over the slope
    {
        SCOPED_TRACE(testing::Message() << height << " m over the slope");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, height - 0.5, 0.0}, Vector3(2.0f, 0.5f, 4.0f));
        const CharacterHandle character = world.CreateCharacter(
            StandingCapsule(Vector3(0.0f, static_cast<float32>(height) + 0.05f, 0.0f), CharacterMotor::Dynamic));
        AddBox(world, MotionType::Static, WorldPosition{0.95, height + 2.0, 0.0}, Vector3(0.5f, 1.5f, 4.0f));
        // The surface goes down along X, through the origin.
        AddBox(world, MotionType::Static, WorldPosition{-0.5 * std::sin(slope), -0.5 * std::cos(slope), 0.0},
               Vector3(20.0f, 0.5f, 4.0f), TurnAboutZ(-kDegrees));
        StepWalking(world, character, 0.0f, 0.5f);
        world.SetLinearVelocity(deck, Vector3(3.0f, 0.0f, 0.0f));
        for (int i = 0; i < 180; ++i)
            world.Step(kStepSeconds, 1);
        EXPECT_GT(world.GetCharacterLinearVelocity(character).x, 3.0f);
    }
}

// The deck runs out from under a character that a wall holds. The character falls from rest, and the rear edge of the deck
// does not pull it down.
TEST(CharacterStandStill, FallsFromRestWhenItsDeckRunsOutFromUnderIt)
{
    constexpr int kStepsOfFall = 30;
    constexpr double kFall = 0.5 * kGravity * kStepsOfFall * kStepSeconds * kStepsOfFall * kStepSeconds;
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        for (const float32 speed : {3.0f, 10.0f, 27.0f}) // m/s
        {
            for (int place = 0; place < 12; ++place)
            {
                const double middleOfDeck = -0.03 * place; // the step can end at each place of the edge
                SCOPED_TRACE(testing::Message() << (motor == CharacterMotor::Kinematic ? "kinematic, " : "dynamic, ")
                                                << speed << " m/s, " << middleOfDeck);
                PhysicsWorld world(SmallDeterministicSettings(), nullptr);
                const BodyHandle deck = AddBox(world, MotionType::Kinematic, WorldPosition{middleOfDeck, -0.5, 0.0},
                                               Vector3(4.0f, 0.5f, 4.0f));
                const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
                AddBox(world, MotionType::Static, WorldPosition{0.95, 0.0, 0.0}, Vector3(0.5f, 40.0f, 4.0f));
                StepWalking(world, character, 0.0f, 0.5f);
                world.SetLinearVelocity(deck, Vector3(speed, 0.0f, 0.0f));
                for (int i = 0; i < 120 && world.IsCharacterGrounded(character); ++i)
                    StepWalking(world, character, 0.0f, kStepSeconds);
                ASSERT_FALSE(world.IsCharacterGrounded(character));
                const double start = world.GetCharacterTransform(character).position.Y;
                for (int i = 0; i < kStepsOfFall; ++i)
                    StepWalking(world, character, 0.0f, kStepSeconds);
                // The round end of the character goes down over the edge before the fall, so its speed at the start is not zero.
                EXPECT_NEAR(start - world.GetCharacterTransform(character).position.Y, kFall, 0.35);
            }
        }
    }
}

// A low curb does not hold the character, and a diagonal one turns its way toward a wall. The wall holds it there.
TEST(CharacterStandStill, StaysBesideAWallWhenItsFerryMeetsADiagonalCurb)
{
    constexpr float32 kSpeed = 27.0f; // m/s
    constexpr double kWallFace = -0.43;
    const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(45.0f));
    const Vector3 intoCurb = turn.Rotate(Vector3(0.0f, 0.0f, 1.0f));
    for (int i = 0; i < 25; ++i)
    {
        const double curbAt = 1.0 + 0.02 * i; // the step can end at each place before the curb
        SCOPED_TRACE(curbAt);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle ferry =
            AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(60.0f, 0.5f, 120.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        AddBox(world, MotionType::Static, WorldPosition{5.0 * intoCurb.x, 0.05, curbAt + 5.0 * intoCurb.z},
               Vector3(60.0f, 0.05f, 5.0f), turn);
        AddBox(world, MotionType::Static, WorldPosition{kWallFace - 0.05, 2.0, 0.0}, Vector3(0.05f, 2.0f, 100.0f));
        StepWalking(world, character, 0.0f, 0.5f);
        for (int step = 0; step < 30; ++step)
        {
            world.SetLinearVelocity(ferry, Vector3(0.0f, 0.0f, kSpeed));
            StepWalking(world, character, 0.0f, kStepSeconds);
            ASSERT_GT(world.GetCharacterTransform(character).position.X - 0.4, kWallFace) << "in the wall, step " << step;
        }
    }
}

// Nothing sets the velocity of the character. The wall stops the part of the deck's speed along X, and the part along Y must
// not throw the character up.
TEST(CharacterStandStill, StaysOnItsClimbingDeckAtAWallWhenNothingSteersIt)
{
    constexpr float32 kDeckDegrees = 15.0f;
    constexpr float32 kDeckSpeed = 10.0f; // m/s
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        SCOPED_TRACE(motor == CharacterMotor::Kinematic ? "kinematic" : "dynamic");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const Quaternion slope = TurnAboutZ(kDeckDegrees);
        const BodyHandle deck =
            AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(60.0f, 0.5f, 4.0f), slope);
        CharacterSettings settings = StandingCapsule(Vector3(0.0f, 0.6f, 0.0f), motor);
        settings.maxStepHeight = 0.0f;
        const CharacterHandle character = world.CreateCharacter(settings);
        AddBox(world, MotionType::Static, WorldPosition{1.5, 0.0, 0.0}, Vector3(0.5f, 20.0f, 4.0f));
        StepWalking(world, character, 0.0f, 1.0f);
        const auto getHeightOverDeck = [&]
        {
            const Vector3 offset =
                world.GetCharacterTransform(character).position - world.GetBodyTransform(deck).position;
            return slope.Conjugated().Rotate(offset).y;
        };
        const float32 start = getHeightOverDeck();
        for (int i = 0; i < 180; ++i)
        {
            world.SetLinearVelocity(deck, slope.Rotate(Vector3(kDeckSpeed, 0.0f, 0.0f)));
            world.Step(kStepSeconds, 1);
            ASSERT_NEAR(getHeightOverDeck(), start, 0.01f) << "step " << i;
        }
        EXPECT_NEAR(world.GetCharacterTransform(character).position.X, 0.6, 0.03);
    }
}

// A wall that reaches only to the knees or the hips stops the character too, also when one step of the deck is longer than
// the wall is thick. The step height of 0.4 m is too low for these walls.
TEST(CharacterStandStill, StopsAtALowWallWhenItsDeckGoesOn)
{
    constexpr double kWallFace = 1.0;
    for (const float32 wallHeight : {0.6f, 0.8f}) // m
    {
        for (const float32 deckSpeed : {3.0f, 10.0f, 35.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << wallHeight << " m high, " << deckSpeed << " m/s");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle deck =
                AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(80.0f, 0.5f, 4.0f));
            AddBox(world, MotionType::Static, WorldPosition{kWallFace + 0.025, 0.5 * wallHeight, 0.0},
                   Vector3(0.025f, 0.5f * wallHeight, 4.0f));
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
            StepWalking(world, character, 0.0f, 0.5f);
            for (int i = 0; i < 60; ++i)
            {
                world.SetLinearVelocity(deck, Vector3(deckSpeed, 0.0f, 0.0f));
                StepWalking(world, character, 0.0f, kStepSeconds);
                ASSERT_LT(world.GetCharacterTransform(character).position.X, kWallFace - 0.41) << "step " << i;
            }
            EXPECT_GT(world.GetCharacterTransform(character).position.X, kWallFace - 0.5);
        }
    }
}

// A ferry comes to a quay that is a little higher. The character goes up on it, as it goes up a step when it walks. With a
// step height of 0.4 m it also gets up on 0.45 m, because the edge meets the round end of the character far down. The fast
// one meets the edge also when it looks from over its step height.
TEST(CharacterStandStill, GoesUpALowQuayWhenItsFerryArrives)
{
    for (const float32 quayHeight : {0.2f, 0.45f}) // m
    {
        for (const float32 speed : {1.0f, 3.0f, 27.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << speed << " m/s, a quay of " << quayHeight << " m");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle ferry =
                AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(20.0f, 0.5f, 1.0f));
            AddBox(world, MotionType::Static, WorldPosition{11.0, quayHeight - 0.5, 0.0}, Vector3(10.0f, 0.5f, 4.0f));
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
            StepWalking(world, character, 0.0f, 0.5f);
            for (int i = 0; i < 90; ++i)
            {
                world.SetLinearVelocity(ferry, Vector3(speed, 0.0f, 0.0f));
                StepWalking(world, character, 0.0f, kStepSeconds);
                ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
            }
            // The quay does not take it on, so its round end can rest on the edge, a little lower than the top.
            EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, quayHeight, 0.02);
        }
    }
}

// A loose crate that is too heavy to push is a quay too. It has no weight, so that it does not rest on the ferry.
TEST(CharacterStandStill, GoesUpOnAHeavyCrateWhenItsFerryArrives)
{
    constexpr float32 kMass = 20000.0f; // kg
    for (const float32 height : {0.2f, 0.4f}) // m
    {
        for (const float32 speed : {1.0f, 3.0f}) // m/s
        {
            SCOPED_TRACE(testing::Message() << speed << " m/s, a crate of " << height << " m");
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            const BodyHandle ferry =
                AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(20.0f, 0.5f, 4.0f));
            const float32 halfHeight = 0.5f * height - 0.015f;
            AddBox(world, MotionType::Dynamic, WorldPosition{11.0, height - halfHeight, 0.0}, Vector3(10.0f, halfHeight, 3.0f),
                   Quaternion::Identity(), kMass, BodySettings{}.linearDamping, kNoGravity);
            const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
            StepWalking(world, character, 0.0f, 0.5f);
            for (int i = 0; i < 90; ++i)
            {
                world.SetLinearVelocity(ferry, Vector3(speed, 0.0f, 0.0f));
                StepWalking(world, character, 0.0f, kStepSeconds);
            }
            EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, height, 0.05);
        }
    }
}

// The beams are high enough for the character, so its ramp takes it along under them.
TEST(CharacterStandStill, KeepsItsPlaceOnARampThatGoesUnderBeams)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const Vector3 velocity(10.0f, 0.0f, 0.0f);
    const BodyHandle ramp =
        AddBox(world, MotionType::Kinematic, WorldPosition{0.0, -0.5, 0.0}, Vector3(4.0f, 0.5f, 4.0f), TurnAboutZ(10.0f));
    for (int beam = 0; beam < 12; ++beam)
        AddBox(world, MotionType::Static, WorldPosition{beam + 0.5, 2.3, 0.0}, Vector3(0.1f, 0.2f, 4.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.1, 0.0});
    StepWalking(world, character, 0.0f, 1.0f);
    const auto getPlaceOnRamp = [&]
    { return world.GetCharacterTransform(character).position - world.GetBodyTransform(ramp).position; };
    const Vector3 start = getPlaceOnRamp();
    for (int i = 0; i < 60; ++i)
    {
        world.SetLinearVelocity(ramp, velocity);
        StepWalking(world, character, 0.0f, kStepSeconds);
        ASSERT_LT((getPlaceOnRamp() - start).Length(), 0.001f) << "step " << i;
    }
}

// The wall holds the character at its place, and the ramp goes on down and sinks under it.
TEST(CharacterStandStill, GoesDownEvenlyAtAWallWhenItsRampSinks)
{
    constexpr float32 kRampDegrees = 20.0f;
    constexpr float32 kSinkSpeed = 1.0f;
    constexpr int kStepsToWall = 20;
    const Vector3 downhill(std::cos(ToRadians(kRampDegrees)), -std::sin(ToRadians(kRampDegrees)), 0.0f);
    for (const float32 speed : {3.0f, 10.0f})
    {
        SCOPED_TRACE(testing::Message() << speed << " m/s");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle ramp = AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(60.0f, 0.5f, 4.0f),
                                       TurnAboutZ(-kRampDegrees));
        AddBox(world, MotionType::Static, WorldPosition{1.05, 0.0, 0.0}, Vector3(0.05f, 10.0f, 4.0f));
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.6, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        double last = 0.0;
        for (int i = 0; i < 120; ++i)
        {
            world.SetLinearVelocity(ramp, downhill * speed + Vector3(0.0f, -kSinkSpeed, 0.0f));
            StepWalking(world, character, 0.0f, kStepSeconds);
            const double now = world.GetCharacterTransform(character).position.Y;
            if (i >= kStepsToWall)
                ASSERT_NEAR(now - last, -kSinkSpeed * kStepSeconds, 0.0005) << "step " << i;
            last = now;
        }
        EXPECT_TRUE(world.IsCharacterGrounded(character));
    }
}

// The character goes with a loose raft in its own step. The fall of this step must not become a slide where the raft
// leans. On a raft that turns, the point under the character has another velocity than the raft.
TEST(CharacterStandStill, KeepsItsPlaceOnALooseRaftThatLeans)
{
    struct Raft
    {
        float32 Degrees;
        Vector3 Velocity{0.0f, 0.0f, 0.0f};
        float32 TurnDegreesPerSecond = 0.0f;
    };
    constexpr float32 kRaftMass = 100000.0f; // kg, so that the character does not press it down
    for (const Raft& row : {Raft{5.0f}, Raft{5.0f, Vector3(3.0f, 0.0f, 0.0f)}, Raft{5.0f, Vector3(-3.0f, 0.0f, 0.0f)},
                            Raft{5.0f, Vector3(0.0f, 0.0f, 10.0f)}, Raft{.Degrees = 5.0f, .TurnDegreesPerSecond = 20.0f},
                            Raft{10.0f}, Raft{10.0f, Vector3(3.0f, 0.0f, 0.0f)}})
    {
        SCOPED_TRACE(testing::Message() << row.Degrees << " degrees, " << row.Velocity.x << ", " << row.Velocity.z
                                        << " m/s, a turn of " << row.TurnDegreesPerSecond << " degrees in a second");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle raft = AddBox(world, MotionType::Dynamic, WorldPosition{}, Vector3(8.0f, 0.5f, 8.0f),
                                       TurnAboutZ(row.Degrees), kRaftMass, 0.0f, kNoGravity);
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.6, 0.0});
        StepWalking(world, character, 0.0f, 1.0f);
        world.SetLinearVelocity(raft, row.Velocity);
        world.SetAngularVelocity(raft, Vector3(0.0f, ToRadians(row.TurnDegreesPerSecond), 0.0f));
        const auto getPlaceOnRaft = [&]
        {
            const Transform pose = world.GetBodyTransform(raft);
            return pose.rotation.Conjugated().Rotate(world.GetCharacterTransform(character).position - pose.position);
        };
        const Vector3 start = getPlaceOnRaft();
        StepWalking(world, character, 0.0f, 5.0f);
        EXPECT_LT((getPlaceOnRaft() - start).Length(), 0.02f);
        EXPECT_TRUE(world.IsCharacterGrounded(character));
    }
}

// On the ridge the character touches both halves of the roof, and only one of them is its ground. The other one must end
// the fall too, or the character creeps down along a ridge that leans.
TEST(CharacterStandStill, KeepsItsPlaceOnTheRidgeOfARoofOfTwoBodies)
{
    constexpr float32 kRoofDegrees = 10.0f;
    constexpr float32 kRidgeDegrees = 20.0f;
    const Quaternion ridge = Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), ToRadians(kRidgeDegrees));
    for (const float32 speed : {0.0f, 10.0f})
    {
        SCOPED_TRACE(testing::Message() << speed << " m/s");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        std::vector<BodyHandle> roof;
        for (const float32 side : {1.0f, -1.0f})
        {
            const Quaternion turn = ridge * TurnAboutZ(-side * kRoofDegrees);
            roof.push_back(AddBox(world, MotionType::Kinematic,
                                  WorldPosition{} + turn.Rotate(Vector3(side * 6.0f, -0.5f, 0.0f)),
                                  Vector3(6.0f, 0.5f, 40.0f), turn));
        }
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.3, 0.0});
        StepWalking(world, character, 0.0f, 3.0f);
        const auto getPlaceOnRoof = [&]
        {
            return world.GetCharacterTransform(character).position.ExactOffsetFrom(
                world.GetBodyTransform(roof.front()).position);
        };
        const Vector3F64 start = getPlaceOnRoof();
        for (const BodyHandle half : roof)
            world.SetLinearVelocity(half, Vector3(speed, 0.0f, 0.0f));
        StepWalking(world, character, 0.0f, 2.0f);
        EXPECT_LT((getPlaceOnRoof() - start).Length(), 0.005);
        EXPECT_TRUE(world.IsCharacterGrounded(character));
    }
}

// A lift with a ramp for a floor. The bodies move before the character, so the ramp is in the character's feet when its
// step begins. A push out of it along the normal of the ramp goes to the side.
TEST(CharacterStandStill, StaysAtItsPlaceOnARampThatGoesUp)
{
    constexpr float32 kLiftSpeed = 5.0f;
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle ramp = AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(8.0f, 0.5f, 4.0f),
                                   TurnAboutZ(20.0f));
    const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.8, 0.0});
    StepWalking(world, character, 0.0f, 2.0f);
    const WorldPosition start = world.GetCharacterTransform(character).position;
    constexpr int kSteps = 120;
    for (int i = 0; i < kSteps; ++i)
    {
        world.SetLinearVelocity(ramp, Vector3(0.0f, kLiftSpeed, 0.0f));
        StepWalking(world, character, 0.0f, kStepSeconds);
        ASSERT_TRUE(world.IsCharacterGrounded(character)) << "step " << i;
    }
    const WorldPosition end = world.GetCharacterTransform(character).position;
    EXPECT_NEAR(end.X - start.X, 0.0, 0.01);
    EXPECT_NEAR(end.Y - start.Y, kLiftSpeed * kSteps * kStepSeconds, 0.01);
}

// The slope moves across its own fall line, so it pushes nothing, and only a carry could take the character along.
TEST(CharacterStandStill, SlidesOnATooSteepSlopeThatMovesAndIsNotCarried)
{
    constexpr float32 kDegrees = 60.0f;
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    const BodyHandle slope = AddBox(world, MotionType::Kinematic, WorldPosition{}, Vector3(8.0f, 0.5f, 4.0f),
                                    TurnAboutZ(kDegrees));
    const WorldPosition start{1.2, 3.55, 0.0};
    const CharacterHandle character = AddCharacter(world, start);
    for (int i = 0; i < 40; ++i)
    {
        world.SetLinearVelocity(slope, Vector3(0.0f, 0.0f, 2.0f));
        StepWalking(world, character, 0.0f, kStepSeconds);
        ASSERT_FALSE(world.IsCharacterGrounded(character)) << "step " << i;
    }
    const WorldPosition end = world.GetCharacterTransform(character).position;
    EXPECT_NEAR(end.Z - start.Z, 0.0, 0.001) << "the slope takes it along";
    EXPECT_LT(end.Y - start.Y, -0.5) << "it does not slide";
    EXPECT_NEAR((end.Y - start.Y) / (end.X - start.X), std::tan(ToRadians(kDegrees)), 0.1) << "it left the slope";
}

// The weight of a standing character is an impulse on the body under it: mass, times gravity along the normal, times
// the step. The body is still before each step, so the character stands and does not ride.
TEST(CharacterStandStill, PressesWithItsWeightOnTheBodyUnderIt)
{
    constexpr float32 kRaftMass = 400.0f;
    for (const float32 degrees : {0.0f, 20.0f})
    {
        SCOPED_TRACE(degrees);
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        const BodyHandle raft = AddBox(world, MotionType::Dynamic, WorldPosition{0.0, -0.5, 0.0},
                                       Vector3(4.0f, 0.5f, 4.0f), TurnAboutZ(degrees), kRaftMass,
                                       BodySettings{}.linearDamping, kNoGravity);
        const Transform raftPose = world.GetBodyTransform(raft);
        const CharacterHandle character = AddCharacter(world, WorldPosition{0.0, 0.05, 0.0});
        const double characterMass = StandingCapsule(Vector3(0.0f, 0.0f, 0.0f)).mass;
        const double speedPerStep = characterMass * kGravity * std::cos(ToRadians(degrees)) * kStepSeconds / kRaftMass;
        for (int i = 0; i < 60; ++i)
        {
            world.SetLinearVelocity(raft, Vector3(0.0f, 0.0f, 0.0f));
            world.SetAngularVelocity(raft, Vector3(0.0f, 0.0f, 0.0f));
            world.SetBodyTransform(raft, raftPose);
            StepWalking(world, character, 0.0f, kStepSeconds);
            if (i >= 30)
                ASSERT_NEAR(-world.GetLinearVelocity(raft).y, speedPerStep, 0.01 * speedPerStep) << "step " << i;
        }
    }
}
