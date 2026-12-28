#pragma once

// GameSDK/System.h — author a user C++ ECS system (the behavior half of scripting).
//
//     #include <GameSDK/System.h>
//     struct SpinnerSystem : ECS::SystemBase {
//         void OnUpdate(ECS::World& w, float dt) {
//             w.Query<ECS::Read<Demo::Spinner>, ECS::Write<GameEngine::Components::Transform>>().Each(
//                 [dt](const Demo::Spinner& s, GameEngine::Components::Transform& xf){
//                     xf.RotationEuler.Y += s.Speed * dt;   // (component fields illustrative)
//                 });
//         }
//     };
//
// Access is declared explicitly (D-SDK): Read<T>/Write<T> query qualifiers plus concrete
// const-correct parameter types. Generic auto& parameters on unqualified component types are
// a compile error — the change filters need honest read/write intent.
//
// The build-time scanner detects `: ECS::SystemBase` and generates the registration (no macro). A system can also inherit it
// through a base in a header of the same module. A base that is a struct with a hook is a system too; make it a template or an
// abstract struct when only the systems that inherit it must run.
//
// Systems run in ascending `static constexpr int Order` (0 when a system declares none), and
// systems of equal order by qualified name in character order (capital letters before lowercase),
// then by module name, in every module. Any other member named Order is a compile error. Give a
// system an Order when it must
// run after another within the frame:
//
//     struct DamageSystem : ECS::SystemBase {
//         static constexpr int Order = 100;  // after the movement systems at 0
//         void OnUpdate(ECS::World& w, float dt);
//     };
//
// OnUpdate runs once per frame. OnFixedUpdate runs for each fixed step of the world's clock, before the character
// controller and the physics step: 0, 1 or more times in a frame, after OnUpdate. Read a key press in OnUpdate, keep it
// in a member, and use it and clear it in OnFixedUpdate. FixedUpdateRate gives OnFixedUpdate a rate, which counts from
// the tick of the world:
//
//     struct SendInputSystem : ECS::SystemBase {
//         static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(3);  // steps 3, 6, 9
//         void OnFixedUpdate(ECS::World& w, float dt);  // dt is the time of three steps
//     };
//
// OnUpdate has no rate and always gets gameplay time. A FixedUpdateRate of another form or without OnFixedUpdate, an
// UpdateRate, and the constants Rate, Cadence and Time of an engine ECS::ISystem are compile errors that name the form
// to write. Cadence is for a per-entity system.
//
// For a per-entity system, inherit ECS::EntitySystem<Self> and write a ForEach(Comp&..., float dt)
// instead of OnUpdate — the engine builds the Query from ForEach's parameters and runs it for every
// matching entity. See EntitySystem below.
//
// HEAVIER than <GameSDK/Component.h> on purpose: this pulls the typed World/Query API so OnUpdate
// can call w.Query<T>().Each(...). Include it ONLY in TUs that define systems — keep component-only
// headers on the light <GameSDK/Component.h> so their compiles stay fast (the PCH does not pull this).

#include "ECS/SystemBase.h"                      // ECS::SystemBase tag (scanner-detected)
#include "ECS/ECS.h"                             // EntityHandle, Component concept, GetComponentTypeId
#include "ECS/Entity.h"                          // World
#include "ECS/World.h"                           // Archetype / table
#include "ECS/Query.h"                           // Query
#include "ECS/RateSchedule.h"                    // ECS::SystemRate, ECS::SystemCadence, ECS::SystemTime
#include "ECS/ECSTemplates.h"                    // Query::Each template implementations
#include "NativeScripting/UserSystemRegistry.h"  // IUserSystem, UserSystemType, RegisterUserSystemType

#include <concepts>    // std::derived_from
#include <cstddef>     // std::size_t
#include <tuple>       // ForEach-parameter introspection
#include <type_traits> // std::remove_cvref_t, std::type_identity, std::is_same_v, std::is_final_v, std::is_default_constructible_v
#include <typeinfo>    // std::type_info
#include <utility>     // std::index_sequence, std::declval

namespace GameEngine
{
namespace ECS
{

template <class Derived>
struct EntitySystem;

namespace Detail
{
// Maps a ForEach member-function pointer to a Query over its COMPONENT parameters. ForEach is
// authored as `void ForEach(Comp1&, Comp2&, ..., float dt)`; the leading reference parameters are
// the queried components and the trailing `float` is the frame delta. We drop the last parameter,
// strip cv/ref to recover the component types, build Query<Comp...>, and forward each entity's
// components (plus dt) back to ForEach. All compile-time — no codegen, no per-entity allocation.
template <class Derived, class MemFn>
struct EntitySystemForEach;

// True for the form of a ForEach that EntitySystemForEach takes. A const, noexcept or static one is another type.
template <class MemFn>
inline constexpr bool IsAQueryForEach = false;
template <class Declaring, class R, class... Args>
inline constexpr bool IsAQueryForEach<R (Declaring::*)(Args...)> =
    sizeof...(Args) >= 2 &&
    std::is_same_v<std::remove_cvref_t<std::tuple_element_t<sizeof...(Args), std::tuple<void, Args...>>>, float>;

// Declaring is Derived, or the base of it that declares ForEach.
template <class Derived, class Declaring, class R, class... Args>
struct EntitySystemForEach<Derived, R (Declaring::*)(Args...)>
{
    using Args_t = std::tuple<Args...>;
    static constexpr std::size_t kCount = sizeof...(Args);
    static_assert(kCount >= 2,
                  "EntitySystem::ForEach must take at least one component reference and a trailing 'float dt'");
    static_assert(std::is_same_v<std::remove_cvref_t<std::tuple_element_t<kCount - 1, Args_t>>, float>,
                  "EntitySystem::ForEach's last parameter must be 'float dt' (the per-frame delta time)");

    template <std::size_t... I>
    static void Run(Derived& self, World& world, float dt, std::index_sequence<I...>)
    {
        // The lambda parameters carry ForEach's own reference types, so a
        // `const Comp&` ForEach parameter is inferred (and invoked) as a read
        // — the user's declared intent flows into the change filters.
        world.Query<std::remove_cvref_t<std::tuple_element_t<I, Args_t>>...>().Each(
            [&self, dt](std::tuple_element_t<I, Args_t>... components)
            { self.ForEach(components..., dt); });
    }
};

// A lookup of one of these names on a class that derives from T and from the probe is ambiguous exactly when T has a
// member of that name of any kind, also a template, an enumerator or a nested type. The cast to the type of the probe's
// member does the lookup: some versions of MSVC accept a bare `&` of an ambiguous name.
struct ConstantNameProbe
{
    int Order;
    int FixedUpdateRate;
    int Cadence;
};
template <class T>
struct ConstantLookup : T, ConstantNameProbe
{
};
struct HookNameProbe
{
    int OnStart;
    int OnUpdate;
    int OnFixedUpdate;
    int OnPostSimulation;
    int OnDestroy;
};
template <class T>
struct HookLookup : T, HookNameProbe
{
};

// A final T cannot be derived from, so for it the checks fall back to taking the member's address,
// which misses overloads, templates, enumerators, nested types and members that are not public.
template <class T>
concept OrderLookupIsAmbiguous =
    !requires { static_cast<int ConstantNameProbe::*>(&ConstantLookup<T>::Order); };
template <class T>
concept DeclaresOrder = (!std::is_final_v<T> && OrderLookupIsAmbiguous<T>) ||
                        (std::is_final_v<T> && requires { &T::Order; });
template <class T>
concept DeclaresIntOrder = requires(T& system) {
    system.Order;
    requires std::is_same_v<decltype(T::Order), const int>;
};

template <class T>
concept FixedUpdateRateLookupIsAmbiguous =
    !requires { static_cast<int ConstantNameProbe::*>(&ConstantLookup<T>::FixedUpdateRate); };
template <class T>
concept DeclaresFixedUpdateRate = (!std::is_final_v<T> && FixedUpdateRateLookupIsAmbiguous<T>) ||
                                  (std::is_final_v<T> && requires { &T::FixedUpdateRate; });
// The rate that the adapter reads: a public constant of the type SystemRate.
template <class T>
concept DeclaresSystemRateOfFixedUpdate = requires {
    requires std::is_same_v<decltype(T::FixedUpdateRate), const SystemRate>;
    typename std::bool_constant<(T::FixedUpdateRate.Kind == SystemRateKind::Hz)>;
};

template <class T>
concept CadenceLookupIsAmbiguous = !requires { static_cast<int ConstantNameProbe::*>(&ConstantLookup<T>::Cadence); };
template <class T>
concept DeclaresCadence = (!std::is_final_v<T> && CadenceLookupIsAmbiguous<T>) ||
                          (std::is_final_v<T> && requires { &T::Cadence; });
// It asks an object, because MSVC does not check the access to a private `T::Cadence` inside remove_cvref_t or bool_constant.
// Clang refuses the bare name of a function, and MSVC does not.
template <class T>
concept HasAPublicCadence = requires(T& system) {
    system.Cadence;
    requires !std::is_function_v<decltype(T::Cadence)>;
};
// A public Cadence of the type SystemCadence, or a reference to one. It need not be a constant.
template <class T>
concept HasASystemCadence =
    HasAPublicCadence<T> && std::is_same_v<std::remove_cvref_t<decltype(T::Cadence)>, SystemCadence>;
// A public function in place of that constant. The call is a requirement of its own, because MSVC does not check the access
// to a private function inside remove_cvref_t.
template <class T>
concept HasASystemCadenceFunction = requires(T& system) {
    system.Cadence();
    requires std::is_same_v<std::remove_cvref_t<decltype(system.Cadence())>, SystemCadence>;
};
// The cadence that EntitySystem reads: a public constant of the type SystemCadence.
template <class T>
concept DeclaresSystemCadence =
    HasASystemCadence<T> && requires { typename std::bool_constant<(T::Cadence == SystemCadence::Simulation)>; };
template <class T>
concept RunsForEachInTheStep = DeclaresSystemCadence<T> && (T::Cadence == SystemCadence::Simulation);

// True for a T that derives from EntitySystem<Self>, also through a base class of T.
template <class Self>
std::type_identity<Self> AcceptEntitySystem(const EntitySystem<Self>&);
template <class T>
concept IsEntitySystem = requires(const T& system) { AcceptEntitySystem(system); };
// That Self: EntitySystem calls the ForEach of this type.
template <class T>
using EntitySystemSelf = typename decltype(AcceptEntitySystem(std::declval<const T&>()))::type;

// False for a per-entity system whose ForEach and Cadence the engine does not use: a base gives EntitySystem another type or
// inherits it as private, or two bases have one each.
template <class T>
concept RunsItsForEach = std::derived_from<T, EntitySystem<T>> && IsEntitySystem<T>;
// False when the engine creates both T and its base Base, whose ForEach T inherits: that ForEach then runs once for each.
template <class T, class Base>
concept RunsForEachOnce = !std::is_default_constructible_v<T> || !std::is_default_constructible_v<Base>;

// The type of a ForEach of T with the parameters of the given one.
template <class T, class R, class Declaring, class... Args>
auto ForEachOfTheSameParameters(R (Declaring::*)(Args...)) -> R (T::*)(Args...);
template <class T>
using InheritedForEach =
    decltype(ForEachOfTheSameParameters<T>(std::declval<decltype(&EntitySystemSelf<T>::ForEach)>()));
// False when the ForEach of T has other parameters than the one of the type that EntitySystem calls, so it does not override that
// one. It passes when one of the two is not known here: it is not public, has an overload or is a template, or the base is private.
template <class T>
concept OverridesForEach = !requires {
    &T::ForEach;
    typename InheritedForEach<T>;
} || requires { static_cast<InheritedForEach<T>>(&T::ForEach); };

// True when an update hook of T is the one of EntitySystem, which runs the ForEach. A hook of T or of another base hides it.
template <class T>
void AcceptEntitySystemHook(void (EntitySystem<EntitySystemSelf<T>>::*)(World&, float));
template <class T>
concept HasTheHookOfEntitySystem = requires { AcceptEntitySystemHook<T>(&T::OnUpdate); } ||
                                   requires { AcceptEntitySystemHook<T>(&T::OnFixedUpdate); };
// False when EntitySystem cannot make a query from the ForEach that it calls. The body of EntitySystem fails for it too, but
// MSVC compiles no body of a template after another error. It passes when the engine creates no T, when no hook of T runs the
// ForEach, and when the type is not known: ForEach is not public, has an overload or is a template.
template <class T>
concept ForEachFits =
    !std::is_default_constructible_v<T> || !HasTheHookOfEntitySystem<T> || !requires { &EntitySystemSelf<T>::ForEach; } ||
    requires { requires IsAQueryForEach<decltype(&EntitySystemSelf<T>::ForEach)>; };

// The hooks that UserSystemAdapter forwards, each as the adapter calls it.
template <class T>
concept HasOnStart = requires(T& system, World& world) { system.OnStart(world); };
template <class T>
concept HasOnUpdate = requires(T& system, World& world, float dt) { system.OnUpdate(world, dt); };
template <class T>
concept HasOnFixedUpdate = requires(T& system, World& world, float dt) { system.OnFixedUpdate(world, dt); };
template <class T>
concept HasOnPostSimulation = requires(T& system, World& world, float dt) { system.OnPostSimulation(world, dt); };
template <class T>
concept HasOnDestroy = requires(T& system, World& world) { system.OnDestroy(world); };
// False when the engine can call neither update hook, as in a type with the hooks of two EntitySystem bases. A hook of the type's
// own counts too.
template <class T>
concept HasAnUpdateHook = HasOnUpdate<T> || HasOnFixedUpdate<T>;

// False when T declares the hook, and the adapter cannot call it: a wrong parameter list, or a hook
// that is not public. The generated registration asserts this for each hook that the scanner reads
// in the header. The scanner does not run the preprocessor, so T may not have the member at all.
template <class T>
concept OnStartFits =
    HasOnStart<T> ||
    (!std::is_final_v<T> && requires { static_cast<int HookNameProbe::*>(&HookLookup<T>::OnStart); }) ||
    (std::is_final_v<T> && !requires { &T::OnStart; });
template <class T>
concept OnUpdateFits =
    HasOnUpdate<T> ||
    (!std::is_final_v<T> && requires { static_cast<int HookNameProbe::*>(&HookLookup<T>::OnUpdate); }) ||
    (std::is_final_v<T> && !requires { &T::OnUpdate; });
template <class T>
concept OnFixedUpdateFits =
    HasOnFixedUpdate<T> ||
    (!std::is_final_v<T> && requires { static_cast<int HookNameProbe::*>(&HookLookup<T>::OnFixedUpdate); }) ||
    (std::is_final_v<T> && !requires { &T::OnFixedUpdate; });
template <class T>
concept OnPostSimulationFits =
    HasOnPostSimulation<T> ||
    (!std::is_final_v<T> && requires { static_cast<int HookNameProbe::*>(&HookLookup<T>::OnPostSimulation); }) ||
    (std::is_final_v<T> && !requires { &T::OnPostSimulation; });
template <class T>
concept OnDestroyFits =
    HasOnDestroy<T> ||
    (!std::is_final_v<T> && requires { static_cast<int HookNameProbe::*>(&HookLookup<T>::OnDestroy); }) ||
    (std::is_final_v<T> && !requires { &T::OnDestroy; });

// Each is false for one mistake in a constant of T; the generated registration asserts it. UpdateRate is the rate of a C#
// system, and Rate, Cadence and Time are the constants of an engine ISystem. A member of one of these four names and
// another type, such as the fire rate of a weapon in `float Rate`, is the game's own.
template <class T>
concept FixedUpdateRateFits = !DeclaresFixedUpdateRate<T> || DeclaresSystemRateOfFixedUpdate<T>;
template <class T>
concept FixedUpdateRateHasItsHook = !DeclaresSystemRateOfFixedUpdate<T> || HasOnFixedUpdate<T>;
// The registration asserts this one in place of the one above when it also asserts OnFixedUpdateFits. A hook that the
// adapter cannot call then gives one error, about the hook.
template <class T>
concept FixedUpdateRateHasItsHookOrAWrongOne = FixedUpdateRateHasItsHook<T> || !OnFixedUpdateFits<T>;
template <class T>
concept FixedUpdateRateUsesTheStep =
    !DeclaresSystemRateOfFixedUpdate<T> ||
    !(T::FixedUpdateRate.Kind == SystemRateKind::Hz && T::FixedUpdateRate.Time == SystemTime::Real);
// It passes when the engine creates no T, because nothing reads the order of a base.
template <class T>
concept OrderFits = !std::is_default_constructible_v<T> || DeclaresIntOrder<T> || !DeclaresOrder<T>;
// A private member passes these, because its type is not known. MSVC checks the access only on an object.
template <class T>
concept UpdateRateFits = !requires(T& system) {
    system.UpdateRate;
    requires std::is_same_v<std::remove_cv_t<decltype(T::UpdateRate)>, SystemRate>;
};
template <class T>
concept RateFits = !requires(T& system) {
    system.Rate;
    requires std::is_same_v<std::remove_cv_t<decltype(T::Rate)>, SystemRate>;
};
template <class T>
concept CadenceFits = IsEntitySystem<T> || !HasASystemCadence<T>;
// The scanner asks this only when the text of T gives its Cadence the type SystemCadence, because the type of a private
// member is not known here.
template <class T>
concept CadenceIsPublic = !IsEntitySystem<T> || !DeclaresCadence<T> || HasAPublicCadence<T>;
// EntitySystem asserts this too, for a system that the scanner does not read. A private Cadence passes, because its type is
// not known here.
template <class T>
concept CadenceIsReadable =
    !IsEntitySystem<T> || DeclaresSystemCadence<T> || !(HasASystemCadence<T> || HasASystemCadenceFunction<T>);
template <class T>
concept TimeFits = !requires(T& system) {
    system.Time;
    requires std::is_same_v<std::remove_cv_t<decltype(T::Time)>, SystemTime>;
};

// Each is false for a system that the engine cannot create. The registration does not ask them of a type that another one
// inherits, which can be a base only. An abstract T gives one error, that of IsNotAbstract.
template <class T>
concept IsNotAbstract = !std::is_abstract_v<T>;
template <class T>
concept CanBeCreated = std::is_default_constructible_v<T> || std::is_abstract_v<T>;
} // namespace Detail

// Per-entity user system. Inherit EntitySystem<Self> and write a single
//
//     void ForEach(Demo::Health& hp, float dt) { hp.Current -= 10.0f * dt; }
//
// The queried components are INFERRED from ForEach's parameters (the trailing `float dt` is the
// frame delta), so there is no manual Query<...> and no boilerplate. EntitySystem derives
// SystemBase, so the build-time scanner detects + registers it and the engine bridge ticks it in
// play mode — identical lifecycle to a global SystemBase system, just per-entity iteration.
//
// ForEach runs once per frame. With the simulation cadence it runs once per fixed step in place of
// that, with the step as dt, and a FixedUpdateRate applies to it. Declare the Cadence public: in a final system, nothing
// reports a private one, and ForEach then runs once per frame.
//
//     struct WalkSystem : ECS::EntitySystem<WalkSystem> {
//         static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
//         void ForEach(Demo::Walker& walker, Transform& transform, float dt);
//     };
//
// ForEach must be one non-template, non-const member (so &Self::ForEach is unambiguous). Optional
// OnStart(World&)/OnDestroy(World&) may also be declared and are forwarded as usual.
//
// Self is the system that runs, so a base for several per-entity systems is a template that passes its own Self on:
//
//     template <class Self>
//     struct Burning : ECS::EntitySystem<Self> { void ForEach(Demo::Health& health, float dt); };
//     struct Fire : Burning<Fire> {};
template <class Derived>
struct EntitySystem : SystemBase
{
    void OnUpdate(World& world, float dt)
        requires(!Detail::RunsForEachInTheStep<Derived>)
    {
        RunForEach(world, dt);
    }
    void OnFixedUpdate(World& world, float dt)
        requires(Detail::RunsForEachInTheStep<Derived>)
    {
        RunForEach(world, dt);
    }

private:
    void RunForEach(World& world, float dt)
    {
        static_assert(Detail::CadenceIsReadable<Derived>,
                      "an EntitySystem declares its cadence as `static constexpr ECS::SystemCadence Cadence = ...;`");
        using ForEachInfo = Detail::EntitySystemForEach<Derived, decltype(&Derived::ForEach)>;
        ForEachInfo::Run(static_cast<Derived&>(*this), world, dt,
                         std::make_index_sequence<ForEachInfo::kCount - 1>{});
    }
};

// Wraps a user SystemBase-derived struct T as an IUserSystem the engine bridge can tick. Each
// lifecycle hook is forwarded only if T declares a compatible one (the Has... concepts above), so a
// system implements just the hooks it needs. Each started world has one adapter of its own, and
// with it one T. Instantiated once per system in the generated registration TU — which is why
// THAT TU, not the light PCH, pays the Query template cost.
template <class T>
class UserSystemAdapter final : public ::GameEngine::NativeScripting::IUserSystem
{
public:
    void OnStart(World& world) override
    {
        if constexpr (Detail::HasOnStart<T>)
            m_System.OnStart(world);
    }
    void OnUpdate(World& world, float dt) override
    {
        if constexpr (Detail::HasOnUpdate<T>)
            m_System.OnUpdate(world, dt);
    }
    void OnDestroy(World& world) override
    {
        if constexpr (Detail::HasOnDestroy<T>)
            m_System.OnDestroy(world);
    }
    void OnPostSimulation(World& world, float dt) override
    {
        if constexpr (Detail::HasOnPostSimulation<T>)
            m_System.OnPostSimulation(world, dt);
    }
    void OnFixedUpdate(World& world, float dt) override
    {
        if constexpr (Detail::HasOnFixedUpdate<T>)
            m_System.OnFixedUpdate(world, dt);
    }

    // The () sets the members without an initializer to zero, so each Play starts equal.
    static ::GameEngine::NativeScripting::IUserSystem* Create() { return new UserSystemAdapter(); }
    static void Destroy(::GameEngine::NativeScripting::IUserSystem* system) { delete system; }

private:
    T m_System;
};

// The record that registers the user struct T by `name`:
//
//     RegisterUserSystemType(ECS::DescribeUserSystem<Demo::SpinnerSystem>("Demo::SpinnerSystem"));
//
// The build registers each system that a header declares, so a module writes this line only for another one.
template <class T>
::GameEngine::NativeScripting::UserSystemType DescribeUserSystem(const char* name)
{
    static_assert(Detail::OrderFits<T>,
                  "a user system declares its order as `static constexpr int Order = N;`");
    ::GameEngine::NativeScripting::UserSystemType type;
    type.Name = name;
    type.StructType = &typeid(T);
    if constexpr (Detail::DeclaresIntOrder<T>)
        type.Order = T::Order;
    type.HasFixedUpdate = Detail::HasOnFixedUpdate<T>;
    if constexpr (Detail::DeclaresSystemRateOfFixedUpdate<T>)
        type.FixedUpdateRate = T::FixedUpdateRate;
    type.HasPostSimulation = Detail::HasOnPostSimulation<T>;
    type.Create = &UserSystemAdapter<T>::Create;
    type.Destroy = &UserSystemAdapter<T>::Destroy;
    return type;
}

namespace Detail
{
// Registers T for the generated registration, which gives it the qualified name of T. False for a T that the engine cannot
// create: a base only, or a mistake that the asserts above report at the line of the system.
template <class T>
bool RegisterSystem(const char* name)
{
    if constexpr (std::is_default_constructible_v<T>)
        return ::GameEngine::NativeScripting::RegisterUserSystemType(DescribeUserSystem<T>(name));
    else
        return false;
}
} // namespace Detail

} // namespace ECS
} // namespace GameEngine

// Short alias so user code can write `ECS::SystemBase`, `ECS::World`, etc. Identical to (and
// compatible with) the alias in <GameSDK/Component.h> when a TU includes both.
namespace ECS = ::GameEngine::ECS;
