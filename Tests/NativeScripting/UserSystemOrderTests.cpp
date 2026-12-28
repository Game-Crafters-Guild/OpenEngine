// The order user systems run in: ascending Order (from a SystemBase's `static constexpr int Order`,
// 0 without one), systems of equal order by name, for every hook and across modules.
#include <gtest/gtest.h>

#include "Components/Transform.h"
#include "ECS/SimulationClock.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "GameSDK/System.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Scripting/NativeSimulationSystem.h"
#include "TestUserSystem.h"
#include "UserSystem/UserSystemTypes.h" // private: RegisteredUserSystemTypes

#include <algorithm>
#include <string>
#include <vector>

using namespace GameEngine;
namespace ns = GameEngine::NativeScripting;

namespace
{
std::vector<std::string>& Calls()
{
    static std::vector<std::string> calls;
    return calls;
}

// Writes the hooks that run into Calls().
class Recorder final : public ns::IUserSystem
{
  public:
    Recorder(const char* name, int order) : m_Name(name), m_Registration(*this, {.Name = name, .Order = order}) {}
    void OnStart(ECS::World&) override { Calls().push_back(std::string("start ") + m_Name); }
    void OnUpdate(ECS::World&, float) override { Calls().push_back(std::string("update ") + m_Name); }
    void OnDestroy(ECS::World&) override { Calls().push_back(std::string("destroy ") + m_Name); }

  private:
    const char* m_Name;
    ns::ScopedUserSystem m_Registration;
};

struct Unordered : ECS::SystemBase
{
    void OnUpdate(ECS::World&, float) {}
};
struct Late : ECS::SystemBase
{
    static constexpr int Order = 20;
    void OnUpdate(ECS::World&, float) {}
};
struct Early : ECS::SystemBase
{
    static constexpr int Order = -5;
};

// Declared forms of Order: the adapter accepts an int constant and refuses any other member named Order.
struct Seven : ECS::SystemBase
{
    static constexpr int Order = 7;
};
struct ConstInt : ECS::SystemBase
{
    static const int Order = 4;
};
struct Inherited : Late
{
};
struct FinalSeven final : ECS::SystemBase
{
    static constexpr int Order = 7;
};
struct Overloaded : ECS::SystemBase
{
    static int Order();
    static int Order(int);
};
struct Templated : ECS::SystemBase
{
    template <class>
    static int Order();
};
struct Enumerator : ECS::SystemBase
{
    enum
    {
        Order = 5
    };
};
struct NestedType : ECS::SystemBase
{
    enum class Order
    {
        Early
    };
};
static_assert(!ECS::Detail::DeclaresOrder<Unordered>);
static_assert(ECS::Detail::DeclaresIntOrder<Seven> && ECS::Detail::DeclaresIntOrder<ConstInt> &&
              ECS::Detail::DeclaresIntOrder<Inherited> && ECS::Detail::DeclaresIntOrder<FinalSeven>);
static_assert(ECS::Detail::DeclaresOrder<Overloaded> && !ECS::Detail::DeclaresIntOrder<Overloaded>);
static_assert(ECS::Detail::DeclaresOrder<Templated> && !ECS::Detail::DeclaresIntOrder<Templated>);
static_assert(ECS::Detail::DeclaresOrder<Enumerator> && !ECS::Detail::DeclaresIntOrder<Enumerator>);
static_assert(ECS::Detail::DeclaresOrder<NestedType> && !ECS::Detail::DeclaresIntOrder<NestedType>);

// The engine reads no Order of a base that it does not create. A system that inherits this Order has an error, and a system
// that the engine cannot create by mistake has the error of its constructor.
struct AbstractStage : ECS::SystemBase
{
    virtual void OnUpdate(ECS::World&, float) = 0;

  protected:
    static constexpr int Order = 100;
};
struct InheritsAHiddenOrder : AbstractStage
{
    void OnUpdate(ECS::World&, float) override {}
};
struct NeedsAnOrder : ECS::SystemBase
{
    explicit NeedsAnOrder(int order) : Order(order) {}
    int Order;
};
static_assert(ECS::Detail::OrderFits<Late> && ECS::Detail::OrderFits<AbstractStage> && ECS::Detail::OrderFits<NeedsAnOrder>);
static_assert(!ECS::Detail::OrderFits<InheritsAHiddenOrder> && !ECS::Detail::OrderFits<Enumerator>);
static_assert(!ECS::Detail::CanBeCreated<NeedsAnOrder>);

// Declared forms of FixedUpdateRate: the adapter reads a public SystemRate constant, beside a hook that uses it.
struct TenHertz : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
    void OnFixedUpdate(ECS::World&, float) {}
};
struct FinalTenHertz final : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
};
struct RealTenHertz : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0, ECS::SystemTime::Real);
    void OnFixedUpdate(ECS::World&, float) {}
};
struct RateAsNumber : ECS::SystemBase
{
    static constexpr double FixedUpdateRate = 10.0;
};
struct RateAsFunction : ECS::SystemBase
{
    ECS::SystemRate FixedUpdateRate() const;
};
struct RateAsMember : ECS::SystemBase
{
    const ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
};
struct PrivateRate : ECS::SystemBase
{
  private:
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
};
static_assert(ECS::Detail::FixedUpdateRateFits<Unordered> && ECS::Detail::FixedUpdateRateFits<TenHertz> &&
              ECS::Detail::FixedUpdateRateFits<FinalTenHertz>);
static_assert(!ECS::Detail::FixedUpdateRateFits<RateAsNumber> && !ECS::Detail::FixedUpdateRateFits<RateAsFunction> &&
              !ECS::Detail::FixedUpdateRateFits<RateAsMember> && !ECS::Detail::FixedUpdateRateFits<PrivateRate>);
static_assert(ECS::Detail::FixedUpdateRateHasItsHook<Unordered> && ECS::Detail::FixedUpdateRateHasItsHook<TenHertz> &&
              !ECS::Detail::FixedUpdateRateHasItsHook<FinalTenHertz>);
static_assert(ECS::Detail::FixedUpdateRateUsesTheStep<RateAsNumber> && ECS::Detail::FixedUpdateRateUsesTheStep<TenHertz> &&
              !ECS::Detail::FixedUpdateRateUsesTheStep<RealTenHertz>);

// The rate of the C# OnUpdate and the constants of an engine system do nothing on a user system. A member of the same
// name and another type is the game's own.
struct EngineConstants : ECS::SystemBase
{
    static constexpr ECS::SystemRate UpdateRate = ECS::SystemRate::EveryNRuns(3);
    static constexpr ECS::SystemRate Rate = ECS::SystemRate::Hz(10.0);
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemTime Time = ECS::SystemTime::Real;
};
struct WeaponSystem : ECS::SystemBase
{
    float UpdateRate = 1.0f;
    float Rate = 10.0f;
    float Cadence = 2.0f;
    float Time = 0.0f;
};
struct StepForEach : ECS::EntitySystem<StepForEach>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(3);
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
static_assert(!ECS::Detail::UpdateRateFits<EngineConstants> && !ECS::Detail::RateFits<EngineConstants> &&
              !ECS::Detail::CadenceFits<EngineConstants> && !ECS::Detail::TimeFits<EngineConstants>);
static_assert(ECS::Detail::UpdateRateFits<WeaponSystem> && ECS::Detail::RateFits<WeaponSystem> &&
              ECS::Detail::CadenceFits<WeaponSystem> && ECS::Detail::TimeFits<WeaponSystem>);
static_assert(ECS::Detail::CadenceFits<StepForEach> && ECS::Detail::FixedUpdateRateHasItsHook<StepForEach>);

// Declared forms of a hook: one that the adapter can call fits, and so does a hook that the preprocessor removed.
struct WrongParameters : ECS::SystemBase
{
    void OnUpdate(float) {}
};
struct PrivateHook : ECS::SystemBase
{
  private:
    void OnUpdate(ECS::World&, float) {}
};
struct RightOverload final : ECS::SystemBase
{
    void OnUpdate(float) {}
    void OnUpdate(ECS::World&, float) {}
};
struct FinalWrongParameters final : ECS::SystemBase
{
    void OnUpdate(float) {}
};
struct ReturnsAValue : ECS::SystemBase
{
    int OnUpdate(const ECS::World&, double) const { return 0; }
};
static_assert(ECS::Detail::OnUpdateFits<Late> && ECS::Detail::OnUpdateFits<Inherited> &&
              ECS::Detail::OnUpdateFits<RightOverload> && ECS::Detail::OnUpdateFits<ReturnsAValue>);
static_assert(ECS::Detail::OnUpdateFits<Seven> && ECS::Detail::OnUpdateFits<FinalSeven>);
static_assert(!ECS::Detail::OnUpdateFits<WrongParameters> && !ECS::Detail::OnUpdateFits<PrivateHook> &&
              !ECS::Detail::OnUpdateFits<FinalWrongParameters>);

// The hook of a base that the system hides from the adapter: with a private override, with private inheritance, and with a
// second base that has the same hook. A using line brings a protected hook back.
struct VirtualUpdate : ECS::SystemBase
{
    virtual ~VirtualUpdate() = default;
    virtual void OnUpdate(ECS::World&, float) {}
};
struct PrivateOverride : VirtualUpdate
{
  private:
    void OnUpdate(ECS::World&, float) override {}
};
class InheritsAsPrivate : Unordered
{
};
struct TwoBasesWithOneHook : Unordered, Late
{
};
struct ProtectedUpdate : ECS::SystemBase
{
  protected:
    void OnUpdate(ECS::World&, float) {}
};
struct UsesProtectedUpdate : ProtectedUpdate
{
    using ProtectedUpdate::OnUpdate;
};
static_assert(ECS::Detail::OnUpdateFits<VirtualUpdate> && !ECS::Detail::OnUpdateFits<PrivateOverride> &&
              !ECS::Detail::OnUpdateFits<InheritsAsPrivate> && !ECS::Detail::OnUpdateFits<TwoBasesWithOneHook> &&
              !ECS::Detail::OnUpdateFits<ProtectedUpdate> && ECS::Detail::OnUpdateFits<UsesProtectedUpdate>);

// The cadence of an EntitySystem removes one of its two hooks, and the system can then declare that one itself.
struct WrongFixedParameters : ECS::SystemBase
{
    void OnFixedUpdate(float) {}
};
struct PrivateFixedHook : ECS::SystemBase
{
  private:
    void OnFixedUpdate(ECS::World&, float) {}
};
struct FrameForEach : ECS::EntitySystem<FrameForEach>
{
    void ForEach(const GameEngine::Components::Transform&, float) {}
    void OnFixedUpdate(ECS::World&, float) {}
};
static_assert(ECS::Detail::OnFixedUpdateFits<TenHertz> && ECS::Detail::OnFixedUpdateFits<Late> &&
              ECS::Detail::OnFixedUpdateFits<StepForEach> && ECS::Detail::OnFixedUpdateFits<FrameForEach>);
static_assert(!ECS::Detail::OnFixedUpdateFits<WrongFixedParameters> && !ECS::Detail::OnFixedUpdateFits<PrivateFixedHook>);
static_assert(ECS::Detail::HasOnUpdate<FrameForEach> && !ECS::Detail::HasOnUpdate<StepForEach>);

// A rate beside a hook that the adapter cannot call is a mistake in the rate, unless the hook has an error of its own.
template <class... Bases>
struct WithRate : Bases...
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
};
struct StepListener
{
    virtual ~StepListener() = default;
    virtual void OnFixedUpdate(float) = 0;
};
struct RateBesideAnOverride : ECS::SystemBase, StepListener
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
    void OnFixedUpdate(float) override {}
};
struct StepCounter
{
    void OnFixedUpdate(float) {}
};
struct RateOfAFrameForEach : ECS::EntitySystem<RateOfAFrameForEach>
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct WrongHookOfAStepForEach : ECS::EntitySystem<WrongHookOfAStepForEach>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
    void ForEach(const GameEngine::Components::Transform&, float) {}
    void OnFixedUpdate(float) {}
};
static_assert(ECS::Detail::FixedUpdateRateHasItsHookOrAWrongOne<TenHertz> &&
              ECS::Detail::FixedUpdateRateHasItsHookOrAWrongOne<WithRate<WrongFixedParameters>> &&
              ECS::Detail::FixedUpdateRateHasItsHookOrAWrongOne<WithRate<PrivateFixedHook>> &&
              ECS::Detail::FixedUpdateRateHasItsHookOrAWrongOne<WrongHookOfAStepForEach>);
static_assert(!ECS::Detail::FixedUpdateRateHasItsHookOrAWrongOne<WithRate<Unordered>>);
static_assert(!ECS::Detail::FixedUpdateRateHasItsHook<WithRate<Unordered>> &&
              !ECS::Detail::FixedUpdateRateHasItsHook<RateOfAFrameForEach>);
static_assert(!ECS::Detail::FixedUpdateRateHasItsHook<RateBesideAnOverride>);
static_assert(!ECS::Detail::FixedUpdateRateHasItsHook<WithRate<ECS::SystemBase, StepCounter>>);

// Declared forms of the Cadence of an EntitySystem: it runs ForEach in the step only for a public constant.
struct CadenceAsMember : ECS::EntitySystem<CadenceAsMember>
{
    ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct PrivateCadence : ECS::EntitySystem<PrivateCadence>
{
    void ForEach(const GameEngine::Components::Transform&, float) {}

  private:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
};
struct StepMember
{
    ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
};
struct StepMemberOfASystem : ECS::SystemBase, StepMember
{
};
struct CadenceFromABase : ECS::EntitySystem<CadenceFromABase>, StepMember
{
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
using When = ECS::SystemCadence;
struct CadenceOfAnAlias : ECS::EntitySystem<CadenceOfAnAlias>
{
    When Cadence = When::Simulation;
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct StepConstant
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
};
struct ConstantFromABase : ECS::EntitySystem<ConstantFromABase>, StepConstant
{
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct ReferenceToAConstant : ECS::EntitySystem<ReferenceToAConstant>
{
    static constexpr const ECS::SystemCadence& Cadence = StepConstant::Cadence;
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct ReferenceToAMember : ECS::EntitySystem<ReferenceToAMember>
{
    const ECS::SystemCadence& Cadence = StepConstant::Cadence;
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct ReferenceOfASystem : ECS::SystemBase
{
    static constexpr const ECS::SystemCadence& Cadence = StepConstant::Cadence;
};
struct PrivateCadenceOfASystem : ECS::SystemBase
{
  private:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
};
struct CadenceAsFunction : ECS::EntitySystem<CadenceAsFunction>
{
    static constexpr ECS::SystemCadence Cadence() { return ECS::SystemCadence::Simulation; }
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct CadenceAsMemberFunction : ECS::EntitySystem<CadenceAsMemberFunction>
{
    ECS::SystemCadence Cadence() const { return ECS::SystemCadence::Simulation; }
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct CadenceAsType : ECS::EntitySystem<CadenceAsType>
{
    using Cadence = ECS::SystemCadence;
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
struct CadenceOfTheGame : ECS::EntitySystem<CadenceOfTheGame>
{
    float Cadence = 2.0f;
    void ForEach(const GameEngine::Components::Transform&, float) {}
};
// Each mistake makes one of the two concepts false, so it gives one error in the registration.
static_assert(!ECS::Detail::CadenceIsPublic<PrivateCadence> && ECS::Detail::CadenceIsReadable<PrivateCadence>);
static_assert(ECS::Detail::CadenceIsPublic<StepForEach> && ECS::Detail::CadenceIsPublic<CadenceOfTheGame> &&
              ECS::Detail::CadenceIsPublic<RateOfAFrameForEach> && ECS::Detail::CadenceIsPublic<Unordered> &&
              ECS::Detail::CadenceIsPublic<CadenceAsMember>);
static_assert(!ECS::Detail::CadenceIsReadable<CadenceAsMember> && !ECS::Detail::CadenceIsReadable<CadenceFromABase> &&
              !ECS::Detail::CadenceIsReadable<CadenceOfAnAlias> && !ECS::Detail::CadenceIsReadable<ReferenceToAMember>);
static_assert(ECS::Detail::CadenceIsReadable<StepForEach> && ECS::Detail::CadenceIsReadable<ConstantFromABase> &&
              ECS::Detail::CadenceIsReadable<CadenceOfTheGame> && ECS::Detail::CadenceIsReadable<RateOfAFrameForEach>);
static_assert(!ECS::Detail::CadenceIsReadable<CadenceAsFunction> && !ECS::Detail::CadenceIsReadable<CadenceAsMemberFunction>);
static_assert(!ECS::Detail::CadenceIsPublic<CadenceAsFunction> && !ECS::Detail::CadenceIsPublic<CadenceAsMemberFunction>);
static_assert(ECS::Detail::CadenceIsReadable<CadenceAsType>);
static_assert(ECS::Detail::RunsForEachInTheStep<ReferenceToAConstant>);
// CadenceFits is the one that reports a Cadence of the engine in a system without a ForEach.
static_assert(!ECS::Detail::CadenceFits<StepMemberOfASystem> && ECS::Detail::CadenceIsReadable<StepMemberOfASystem>);
static_assert(!ECS::Detail::CadenceFits<ReferenceOfASystem>);
// The type of a private member is not known, so the Cadence can be one of the game.
static_assert(ECS::Detail::CadenceFits<PrivateCadenceOfASystem>);
static_assert(ECS::Detail::HasOnUpdate<CadenceAsMember> && ECS::Detail::HasOnUpdate<CadenceOfTheGame> &&
              ECS::Detail::HasOnFixedUpdate<StepForEach>);

// Declared forms of a ForEach. One that is private, has an overload or is a template passes, because its type is not known.
struct ForEachWithoutTheTime : ECS::EntitySystem<ForEachWithoutTheTime>
{
    void ForEach(GameEngine::Components::Transform&) {}
};
struct ForEachWithoutAComponent : ECS::EntitySystem<ForEachWithoutAComponent>
{
    void ForEach(float) {}
};
struct ForEachWithADouble : ECS::EntitySystem<ForEachWithADouble>
{
    void ForEach(GameEngine::Components::Transform&, double) {}
};
struct ConstForEach : ECS::EntitySystem<ConstForEach>
{
    void ForEach(GameEngine::Components::Transform&, float) const {}
};
struct StaticForEach : ECS::EntitySystem<StaticForEach>
{
    static void ForEach(GameEngine::Components::Transform&, float) {}
};
struct PrivateForEach : ECS::EntitySystem<PrivateForEach>
{
  private:
    void ForEach(float) {}
};
struct ForEachWithAnOverload : ECS::EntitySystem<ForEachWithAnOverload>
{
    void ForEach(float) {}
    void ForEach(GameEngine::Components::Transform&, float) {}
};
static_assert(ECS::Detail::ForEachFits<StepForEach> && ECS::Detail::ForEachFits<ForEachWithAnOverload> &&
              ECS::Detail::ForEachFits<PrivateForEach>);
static_assert(!ECS::Detail::ForEachFits<ForEachWithoutTheTime> && !ECS::Detail::ForEachFits<ForEachWithoutAComponent> &&
              !ECS::Detail::ForEachFits<ForEachWithADouble> && !ECS::Detail::ForEachFits<ConstForEach> &&
              !ECS::Detail::ForEachFits<StaticForEach>);

// The hook of EntitySystem still runs the ForEach beside a system's own hook of the other kind, in the fixed step, and in a
// system that inherits the ForEach. The fixture module SystemForms has the forms in which it does not.
struct OtherHookOfItsOwn : ECS::EntitySystem<OtherHookOfItsOwn>
{
    void OnFixedUpdate(ECS::World&, float) {}
    void ForEach(float) {}
};
struct StepForEachWithoutAComponent : ECS::EntitySystem<StepForEachWithoutAComponent>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    void ForEach(float) {}
};
struct InheritsAWrongForEach : ForEachWithoutAComponent
{
};
static_assert(!ECS::Detail::ForEachFits<OtherHookOfItsOwn> && !ECS::Detail::ForEachFits<StepForEachWithoutAComponent> &&
              !ECS::Detail::ForEachFits<InheritsAWrongForEach>);

// A private member with the name of an engine constant can be one of the game.
struct PrivateEngineConstants : ECS::SystemBase
{
  private:
    static constexpr ECS::SystemRate UpdateRate = ECS::SystemRate::Hz(10.0);
    static constexpr ECS::SystemRate Rate = ECS::SystemRate::Hz(10.0);
    static constexpr ECS::SystemTime Time = ECS::SystemTime::Real;
};
static_assert(ECS::Detail::UpdateRateFits<PrivateEngineConstants> && ECS::Detail::RateFits<PrivateEngineConstants> &&
              ECS::Detail::TimeFits<PrivateEngineConstants>);

class UserSystemOrder : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ns::ClearUserSystems();
        Calls().clear();
    }
    void TearDown() override { ns::ClearUserSystems(); }

    // The names of the registered types in the order they run.
    static std::vector<std::string> Names()
    {
        std::vector<std::string> names;
        for (const ns::RegisteredUserSystemType& registered : ns::RegisteredUserSystemTypes())
            names.push_back(registered.Type.Name);
        return names;
    }
};

// A type that is not tied to a struct, so a test registers as many as it needs.
ns::UserSystemType NamedType(const char* name, int order)
{
    ns::UserSystemType type = ECS::DescribeUserSystem<Unordered>(name);
    type.StructType = nullptr;
    type.Order = order;
    return type;
}
} // namespace

TEST_F(UserSystemOrder, TheRecordHasTheStructsOrderOrZero)
{
    EXPECT_EQ(ECS::DescribeUserSystem<Unordered>("Unordered").Order, 0);
    EXPECT_EQ(ECS::DescribeUserSystem<Late>("Late").Order, 20);
    EXPECT_EQ(ECS::DescribeUserSystem<Early>("Early").Order, -5);
    EXPECT_EQ(ECS::DescribeUserSystem<ConstInt>("ConstInt").Order, 4);
    EXPECT_EQ(ECS::DescribeUserSystem<Inherited>("Inherited").Order, 20);
    EXPECT_EQ(ECS::DescribeUserSystem<FinalSeven>("FinalSeven").Order, 7);
}

TEST_F(UserSystemOrder, ASystemWithoutANameIsRefused)
{
    EXPECT_FALSE(ns::RegisterUserSystemType(NamedType(nullptr, 0)));
    EXPECT_TRUE(Names().empty());
}

// The build registers a system by its full name. A line in the module's own code can register it again by another name.
// The same struct in another module, and two types that are tied to no struct, are systems of their own.
TEST_F(UserSystemOrder, AModuleRegistersEachStructOnce)
{
    const ns::UserSystemType generated = ECS::DescribeUserSystem<Late>("Game::Late");
    const ns::UserSystemType byHand = ECS::DescribeUserSystem<Late>("Late");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        for (const ns::UserSystemType& type : {generated, ECS::DescribeUserSystem<Early>("Game::Early"),
                                               NamedType("Sound", 0), NamedType("Music", 0)})
            EXPECT_TRUE(ns::RegisterUserSystemTypeIn("UserScripts", type)) << type.Name;
        EXPECT_FALSE(ns::RegisterUserSystemTypeIn("UserScripts", byHand));
        EXPECT_TRUE(ns::RegisterUserSystemTypeIn("Package", byHand));
        Logger::Log::Flush();
    }
    EXPECT_EQ(Names(), (std::vector<std::string>{"Game::Early", "Music", "Sound", "Game::Late", "Late"}));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("module 'UserScripts' registers one user system twice, as 'Game::Late' and as 'Late'"),
              std::string::npos)
        << lines[0];

    // A reload drops the systems of the module first, so its struct registers again.
    ns::ClearUserSystems("UserScripts");
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("UserScripts", generated));
}

TEST_F(UserSystemOrder, RegistryRunsByOrderThenName)
{
    // Names compare in character order: capital letters before lowercase.
    Recorder rules("Rules", 30), flight("Flight", 0), turrets("Turrets", 10), sound("Sound", 0), input("Input", -10),
        audio("audio", 0);
    EXPECT_EQ(Names(), (std::vector<std::string>{"Input", "Flight", "Sound", "audio", "Turrets", "Rules"}));

    ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 1.0f / 60.0f);
    ns::StopUserSystems(world);
    EXPECT_EQ(Calls(), (std::vector<std::string>{
                           "start Input", "start Flight", "start Sound", "start audio", "start Turrets", "start Rules",
                           "update Input", "update Flight", "update Sound", "update audio", "update Turrets",
                           "update Rules", "destroy Input", "destroy Flight", "destroy Sound", "destroy audio",
                           "destroy Turrets", "destroy Rules"}));
}

TEST_F(UserSystemOrder, ReloadingOneModuleKeepsTheOrderAcrossModules)
{
    const auto loadProject = []
    {
        EXPECT_TRUE(ns::RegisterUserSystemTypeIn("UserScripts", NamedType("Flight", 0)));
        EXPECT_TRUE(ns::RegisterUserSystemTypeIn("UserScripts", NamedType("Rules", 30)));
    };
    loadProject();
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("Package", NamedType("PackageEarly", -10)));
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("Package", NamedType("PackageMid", 15)));
    EXPECT_EQ(Names(), (std::vector<std::string>{"PackageEarly", "Flight", "PackageMid", "Rules"}));

    // The project's module reloads: its systems leave and register again, in between the package's.
    ns::ClearUserSystems("UserScripts");
    EXPECT_EQ(Names(), (std::vector<std::string>{"PackageEarly", "PackageMid"}));
    loadProject();
    EXPECT_EQ(Names(), (std::vector<std::string>{"PackageEarly", "Flight", "PackageMid", "Rules"}));
}

TEST_F(UserSystemOrder, EqualOrdersKeepTheirPlacesWhicheverModuleReloads)
{
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("UserScripts", NamedType("Flight", 0)));
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("Package", NamedType("PackageMover", 0)));
    EXPECT_EQ(Names(), (std::vector<std::string>{"Flight", "PackageMover"}));

    // The project's module reloads after the package's: its system registers last and still runs first.
    ns::ClearUserSystems("UserScripts");
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("UserScripts", NamedType("Flight", 0)));
    EXPECT_EQ(Names(), (std::vector<std::string>{"Flight", "PackageMover"}));
}

namespace
{
class FixedUpdateRecorder final : public ns::IUserSystem
{
public:
    FixedUpdateRecorder(const char* name, int order, ECS::SystemRate rate)
        : m_Registration(*this, {.Name = name, .Order = order, .HasFixedUpdate = true, .FixedUpdateRate = rate})
    {
    }

    void OnStart(ECS::World&) override {}
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}
    void OnFixedUpdate(ECS::World& world, float dt) override
    {
        ++FixedCount;
        LastFixedDt = dt;
        Ticks.push_back(world.GetSimulationClock().GetTick());
    }

    int FixedCount = 0;
    float LastFixedDt = 0.0f;
    std::vector<uint64> Ticks;

private:
    ns::ScopedUserSystem m_Registration;
};
} // namespace

namespace
{
// Runs the user systems for the next `count` steps of the clock of `world`.
void RunFixedSteps(ECS::World& world, int count)
{
    ECS::SimulationClock& clock = world.GetSimulationClock();
    for (int i = 0; i < count; ++i)
    {
        clock.Advance(clock.GetFixedDeltaSeconds());
        while (clock.BeginStep())
            ns::TickUserSimulationSystems(world);
    }
}
} // namespace

TEST_F(UserSystemOrder, FixedUpdateRunsOnlyInPlayModeAndHonorsSystemRate)
{
    FixedUpdateRecorder everyTick("EveryTick", 0, ECS::SystemRate::EveryRun());
    FixedUpdateRecorder halfRate("HalfRate", 1, ECS::SystemRate::EveryNRuns(2u));

    ECS::World world;
    // Before StartUserSystems (edit mode), a step runs no user system.
    RunFixedSteps(world, 1);
    EXPECT_EQ(everyTick.FixedCount, 0);
    EXPECT_EQ(halfRate.FixedCount, 0);

    ns::StartUserSystems(world);
    RunFixedSteps(world, 6);

    EXPECT_EQ(everyTick.FixedCount, 6);
    EXPECT_NEAR(everyTick.LastFixedDt, 1.0f / 60.0f, 1e-6f);
    EXPECT_EQ(halfRate.FixedCount, 3);
    EXPECT_NEAR(halfRate.LastFixedDt, 2.0f / 60.0f, 1e-6f);

    ns::StopUserSystems(world);
    RunFixedSteps(world, 1);
    EXPECT_EQ(everyTick.FixedCount, 6);
}

namespace
{
// The ticks on which a user system with `rate` runs OnFixedUpdate, from the step after `startTick` to `endTick`. The
// world's tick is restored before the system starts, as after the load of a saved world.
std::vector<uint64> FixedUpdateTicks(ECS::SystemRate rate, uint64 startTick, uint64 endTick)
{
    FixedUpdateRecorder rated("Rated", 0, rate);
    ECS::World world;
    ECS::SimulationClock& clock = world.GetSimulationClock();
    clock.Restore(startTick);
    ns::StartUserSystems(world);
    ECS::SystemManager systems;
    systems.AddSystem<NativeSimulationSystem>();
    while (clock.GetTick() < endTick)
        systems.Update(world, static_cast<float32>(clock.GetFixedDeltaSeconds()));
    ns::StopUserSystems(world);
    return rated.Ticks;
}
} // namespace

// The rate of OnFixedUpdate counts from the tick of the world, so a world with a restored tick runs it on the ticks on
// which the uninterrupted world runs it.
TEST_F(UserSystemOrder, ARateOfOnFixedUpdateContinuesFromARestoredTick)
{
    EXPECT_EQ(FixedUpdateTicks(ECS::SystemRate::EveryNRuns(3u), 0u, 12u), (std::vector<uint64>{3u, 6u, 9u, 12u}));
    for (const ECS::SystemRate& rate : {ECS::SystemRate::EveryNRuns(3u), ECS::SystemRate::Hz(25.0)})
    {
        constexpr uint64 kRestoredTick = 16u;
        const std::vector<uint64> uninterrupted = FixedUpdateTicks(rate, 0u, 60u);
        const auto firstAfter = std::upper_bound(uninterrupted.begin(), uninterrupted.end(), kRestoredTick);
        EXPECT_EQ(FixedUpdateTicks(rate, kRestoredTick, 60u), std::vector<uint64>(firstAfter, uninterrupted.end()))
            << "divisor " << rate.Divisor << ", " << rate.RateHz << " Hz";
    }
}

namespace
{
struct DuckTypedFixedSystem
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(2u);
    static int Calls;
    static float LastDt;
    void OnFixedUpdate(ECS::World&, float dt)
    {
        ++Calls;
        LastDt = dt;
    }
};
int DuckTypedFixedSystem::Calls = 0;
float DuckTypedFixedSystem::LastDt = 0.0f;

class StopMidTickSystem : public ns::IUserSystem
{
public:
    StopMidTickSystem(bool stopsWorld, int order, const char* name)
        : m_StopsWorld(stopsWorld), m_Registration(*this, {.Name = name, .Order = order, .HasFixedUpdate = true})
    {
    }
    void OnStart(ECS::World&) override {}
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}
    void OnFixedUpdate(ECS::World& world, float) override
    {
        ++Calls;
        if (m_StopsWorld)
            ns::StopUserSystems(world);
    }
    int Calls = 0;

private:
    bool m_StopsWorld;
    ns::ScopedUserSystem m_Registration;
};
} // namespace

namespace
{
// Per-entity systems: each run moves the entity by its delta.
struct MoveInFrames : ECS::EntitySystem<MoveInFrames>
{
    void ForEach(Components::Transform& transform, float dt) { transform.Position.X += dt; }
};
struct MoveInSteps : ECS::EntitySystem<MoveInSteps>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(2u);
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Z += dt; }
};
struct MoveFasterInSteps : MoveInSteps
{
};
static_assert(ECS::Detail::IsEntitySystem<MoveInSteps> && ECS::Detail::IsEntitySystem<MoveFasterInSteps>);

// A base of per-entity systems passes on the type of the system. Each other form runs the ForEach of another system, or none.
template <class Self>
struct Moving : ECS::EntitySystem<Self>
{
    float Speed = 1.0f;
    void ForEach(Components::Transform& transform, float dt) { transform.Position.X += Speed * dt; }
};
struct Walker : Moving<Walker>
{
};
struct Runner final : Moving<Runner>
{
    Runner() { Speed = 10.0f; }
};
struct Climber : Moving<Climber>
{
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Y += dt; }
};
struct MovesLikeAnother : ECS::EntitySystem<MoveInFrames>
{
};
template <class Self>
class HiddenMoving : ECS::EntitySystem<Self>
{
};
struct MovesInPrivate : HiddenMoving<MovesInPrivate>
{
};
struct MovesTwice : MoveInFrames, ECS::EntitySystem<MovesTwice>
{
};
static_assert(ECS::Detail::RunsItsForEach<MoveInSteps> && ECS::Detail::RunsItsForEach<Walker> && ECS::Detail::RunsItsForEach<Runner>);
static_assert(!ECS::Detail::RunsItsForEach<MoveFasterInSteps> && !ECS::Detail::RunsItsForEach<MovesLikeAnother> &&
              !ECS::Detail::RunsItsForEach<MovesInPrivate> && !ECS::Detail::RunsItsForEach<MovesTwice>);

// A per-entity base that the engine cannot create runs its ForEach for the systems that inherit it only.
struct MovingBase : ECS::EntitySystem<MovingBase>
{
    virtual ~MovingBase() = default;
    virtual float Speed() const = 0;
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Z += Speed() * dt; }
};
struct Swimmer : MovingBase
{
    float Speed() const override { return 2.0f; }
};
static_assert(ECS::Detail::RunsForEachOnce<Swimmer, MovingBase> && !ECS::Detail::RunsForEachOnce<MoveFasterInSteps, MoveInSteps>);

// A ForEach overrides the virtual one of a base only with the same parameters and without `const`. The base here has none that is
// virtual, because the compiler of the tests warns about a function that hides a virtual one.
struct MovesAlike : MoveInFrames
{
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Y += dt; }
};
struct MovesByCount : MovesAlike
{
    using MovesAlike::ForEach;
    void ForEach(int) {}
};
struct MovesNothing : MoveInFrames
{
    void ForEach(const Components::Transform&, float) {}
};
struct MovesAsConst : MoveInFrames
{
    void ForEach(Components::Transform& transform, float dt) const { transform.Position.Y += dt; }
};
struct MovesUnseen : MoveInFrames
{
private:
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Y += dt; }
};
struct MovesApart : private MoveInFrames
{
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Y += dt; }
};
static_assert(ECS::Detail::OverridesForEach<MovesAlike> && ECS::Detail::OverridesForEach<MovesByCount> &&
              ECS::Detail::OverridesForEach<MovesUnseen> && ECS::Detail::OverridesForEach<MovesApart> &&
              ECS::Detail::OverridesForEach<Swimmer>);
static_assert(!ECS::Detail::OverridesForEach<MovesNothing> && !ECS::Detail::OverridesForEach<MovesAsConst>);

// The engine calls no hook of a system that has the hooks of two EntitySystem bases. It calls the one that a using declaration
// names, and the one of a base that is virtual on each path.
struct MovesBySecond : MoveInFrames, ECS::EntitySystem<MovesBySecond>
{
    using ECS::EntitySystem<MovesBySecond>::OnUpdate;
    void ForEach(Components::Transform& transform, float dt) { transform.Position.Y += dt; }
};
struct MovesLeft : virtual MoveInFrames
{
};
struct MovesRight : virtual MoveInFrames
{
};
struct MovesBothWays : MovesLeft, MovesRight
{
};
static_assert(!ECS::Detail::HasAnUpdateHook<MovesTwice> && ECS::Detail::HasAnUpdateHook<MovesBySecond> &&
              ECS::Detail::HasAnUpdateHook<MovesBothWays> && ECS::Detail::HasAnUpdateHook<MoveInSteps>);
} // namespace

// Walker and Runner share the ForEach of their base, each with its own speed. Climber hides it with its own.
TEST_F(UserSystemOrder, EachSystemRunsTheForEachThatItInheritsOrItsOwnOnce)
{
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::Transform{});
    for (const ns::UserSystemType& type :
         {ECS::DescribeUserSystem<Walker>("Walker"), ECS::DescribeUserSystem<Runner>("Runner"),
          ECS::DescribeUserSystem<Climber>("Climber"), ECS::DescribeUserSystem<Swimmer>("Swimmer")})
        ASSERT_TRUE(ns::RegisterUserSystemType(type)) << type.Name;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.25f);
    ns::StopUserSystems(world);

    const auto* transform = world.GetComponent<Components::Transform>(entity);
    ASSERT_NE(transform, nullptr);
    EXPECT_DOUBLE_EQ(transform->Position.X, 0.25 + 2.5);
    EXPECT_DOUBLE_EQ(transform->Position.Y, 0.25);
    EXPECT_DOUBLE_EQ(transform->Position.Z, 0.5);
}

// ForEach is the OnUpdate of a per-entity system, and its OnFixedUpdate when the system declares the simulation cadence.
TEST_F(UserSystemOrder, APerEntitySystemRunsInTheStepsWhenItDeclaresTheSimulationCadence)
{
    const ns::UserSystemType inFrames = ECS::DescribeUserSystem<MoveInFrames>("InFrames");
    const ns::UserSystemType inSteps = ECS::DescribeUserSystem<MoveInSteps>("InSteps");
    EXPECT_FALSE(inFrames.HasFixedUpdate);
    EXPECT_TRUE(inSteps.HasFixedUpdate);
    EXPECT_EQ(inSteps.FixedUpdateRate, ECS::SystemRate::EveryNRuns(2u));

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::Transform{});
    ASSERT_TRUE(ns::RegisterUserSystemType(inFrames));
    ASSERT_TRUE(ns::RegisterUserSystemType(inSteps));
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.25f);
    const auto* transform = world.GetComponent<Components::Transform>(entity);
    ASSERT_NE(transform, nullptr);
    EXPECT_DOUBLE_EQ(transform->Position.X, 0.25);
    EXPECT_DOUBLE_EQ(transform->Position.Z, 0.0);

    RunFixedSteps(world, 5);
    transform = world.GetComponent<Components::Transform>(entity);
    EXPECT_DOUBLE_EQ(transform->Position.X, 0.25);
    EXPECT_NEAR(transform->Position.Z, 4.0f / 60.0f, 1e-6f);
    ns::StopUserSystems(world);
}

namespace
{
// A base of the game's own that holds each hook and the rate of OnFixedUpdate.
template <class Self>
struct HookRecorder : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(2u);
    static inline std::vector<std::string> Calls;
    void OnStart(ECS::World&) { Calls.push_back("OnStart"); }
    void OnUpdate(ECS::World&, float) { Calls.push_back("OnUpdate"); }
    void OnFixedUpdate(ECS::World&, float) { Calls.push_back("OnFixedUpdate"); }
    void OnPostSimulation(ECS::World&, float) { Calls.push_back("OnPostSimulation"); }
    void OnDestroy(ECS::World&) { Calls.push_back("OnDestroy"); }
};
struct InheritsEachHook : HookRecorder<InheritsEachHook>
{
};
} // namespace

// Two steps at the rate of the base run the inherited OnFixedUpdate once.
TEST_F(UserSystemOrder, ASystemRunsTheHooksOfItsBaseAtTheRateOfItsBase)
{
    InheritsEachHook::Calls.clear();
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<InheritsEachHook>("InheritsEachHook")));
    ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.25f);
    RunFixedSteps(world, 2);
    ns::PostSimulateUserSystems(world);
    ns::StopUserSystems(world);
    EXPECT_EQ(InheritsEachHook::Calls,
              (std::vector<std::string>{"OnStart", "OnUpdate", "OnFixedUpdate", "OnPostSimulation", "OnDestroy"}));
}

namespace
{
// A base that the engine cannot create, with a system that it can, and a system that only its own code can create.
struct Stepping : ECS::SystemBase
{
    virtual ~Stepping() = default;
    void OnUpdate(ECS::World&, float dt) { Step(dt); }
    virtual void Step(float dt) = 0;
};
struct Walking : Stepping
{
    void Step(float) override {}
};
struct Counting : ECS::SystemBase
{
    explicit Counting(int) {}
};
static_assert(ECS::Detail::CanBeCreated<Walking> && !ECS::Detail::CanBeCreated<Counting>);
static_assert(ECS::Detail::IsNotAbstract<Walking> && ECS::Detail::IsNotAbstract<Counting> && !ECS::Detail::IsNotAbstract<Stepping>);
} // namespace

// The generated registration calls RegisterSystem for each struct with a system base.
TEST_F(UserSystemOrder, AnAbstractBaseIsNotRegisteredAsASystem)
{
    EXPECT_FALSE(ECS::Detail::RegisterSystem<Stepping>("Stepping"));
    EXPECT_TRUE(ECS::Detail::RegisterSystem<Walking>("Walking"));
    EXPECT_EQ(Names(), (std::vector<std::string>{"Walking"}));
}

// OnFixedUpdate always gets the fixed step: a real-time rate is refused with a message, and the hook runs in each step.
// A rate that needs more runs in a step than its catch-up limit logs the lost time once.
TEST_F(UserSystemOrder, AWrongRateOfOnFixedUpdateIsLogged)
{
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        FixedUpdateRecorder realTime("RealTime", 0, ECS::SystemRate::Hz(20.0, ECS::SystemTime::Real));
        FixedUpdateRecorder tooFast("TooFast", 1, ECS::SystemRate::Hz(480.0));
        ECS::World world;
        ns::StartUserSystems(world);
        RunFixedSteps(world, 3);
        ns::StopUserSystems(world);
        EXPECT_EQ(realTime.FixedCount, 3);
        EXPECT_EQ(tooFast.FixedCount, 12);
    }
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[0].find("'RealTime'"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("remove SystemTime::Real"), std::string::npos) << lines[0];
    EXPECT_NE(lines[1].find("'TooFast'"), std::string::npos) << lines[1];
}

TEST_F(UserSystemOrder, AStructNeedsNoBaseForOnFixedUpdateAndAStopInAStepEndsTheStep)
{
    DuckTypedFixedSystem::Calls = 0;
    DuckTypedFixedSystem::LastDt = 0.0f;
    const ns::UserSystemType duckTyped = ECS::DescribeUserSystem<DuckTypedFixedSystem>("DuckFixed");
    EXPECT_TRUE(duckTyped.HasFixedUpdate);
    EXPECT_EQ(duckTyped.FixedUpdateRate, ECS::SystemRate::EveryNRuns(2u));

    ECS::World world;
    ASSERT_TRUE(ns::RegisterUserSystemType(duckTyped));
    ns::StartUserSystems(world);
    RunFixedSteps(world, 4);
    EXPECT_EQ(DuckTypedFixedSystem::Calls, 2);
    EXPECT_NEAR(DuckTypedFixedSystem::LastDt, 2.0f / 60.0f, 1e-6f);
    ns::StopUserSystems(world);
    ns::ClearUserSystems();

    // If system A calls StopUserSystems during OnFixedUpdate, system B must not run.
    StopMidTickSystem stopper(true, 0, "A_Stopper");
    StopMidTickSystem follower(false, 1, "B_Follower");
    ns::StartUserSystems(world);
    RunFixedSteps(world, 1);
    EXPECT_EQ(stopper.Calls, 1);
    EXPECT_EQ(follower.Calls, 0);
}
