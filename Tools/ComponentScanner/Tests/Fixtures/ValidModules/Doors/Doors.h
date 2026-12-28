#pragma once
#include <GameSDK/GameSDK.h>

namespace Game
{
struct Door : ECS::ComponentBase
{
    float Angle = 0.0f; // @ge-range 0 90 @ge-tooltip "The \"angle\" in degrees. See @ge-angle in the notes."
    float Speed = 1.0f; // The word @ge-speedy inside a sentence is no marker.
};

// Functions with names near a hook: two that the module calls, and one beside the hook that it is near.
struct DoorStatistics : ECS::SystemBase
{
    void OnStart(ECS::World& world) { OnStat(0); }
    void OnUpdate(ECS::World& world, float dt);
    void OnUpdate2(ECS::World& world, float dt) {}
    void OnStat(int value) { Last = value; }
    void onDestroy() {}
    ~DoorStatistics() { onDestroy(); }
    int Last = 0;
};

// A base for systems, which another module uses.
template <class Self>
struct TimedSystem : ECS::SystemBase
{
    void OnUpdate(ECS::World& world, float dt) { static_cast<Self*>(this)->OnTick(world); }
};

// A second base calls a function of the system.
struct Listener
{
    virtual ~Listener() = default;
    virtual void OnUpdated(ECS::World& world) = 0;
};
struct DoorWatcher final : ECS::SystemBase, Listener
{
    void OnStart(ECS::World& world) {}
    void OnUpdated(ECS::World& world) override {}
};

// A base for systems, which holds no hook itself.
struct DoorSystem : ECS::SystemBase
{
    int Opened = 0;
};
struct DoorCounter : DoorSystem
{
    void OnUpdate(ECS::World& world, float dt) { ++Opened; }
};

struct DoorMotion : ECS::EntitySystem<DoorMotion>
{
    void ForEach(Door& door, float dt) { door.Angle += door.Speed * dt; }
};

// An OnUpdate of its own that runs ForEach, in the struct or in Doors.cpp, one with no ForEach beside it, and a ForEach
// that no EntitySystem runs.
struct DoorSprings : ECS::EntitySystem<DoorSprings>
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt) { ECS::EntitySystem<DoorSprings>::OnUpdate(world, dt * 2.0f); }
};
struct DoorChains : ECS::EntitySystem<DoorChains>
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt) { ForEach(First, dt); }
    Door First;
};
struct DoorBolts : ECS::EntitySystem<DoorBolts>
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt);
};
struct DoorKnobs : ECS::EntitySystem<DoorKnobs>
{
    void OnUpdate(ECS::World& world, float dt) {}
};
struct DoorPairs : ECS::SystemBase
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt) {}
};
// The OnUpdate in Doors.inl calls a function in DoorChimes.cpp, which runs ForEach.
struct DoorChimes : ECS::EntitySystem<DoorChimes>
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt);
    void RingAll(float dt);
    Door First;
};

// In the fixed step: OnFixedUpdate alone, and a ForEach beside the hook that does not run it.
struct DoorTimers : ECS::SystemBase
{
    void OnFixedUpdate(ECS::World& world, float dt) {}
};
struct DoorRams : ECS::EntitySystem<DoorRams>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt) {}
};
struct DoorSlides : ECS::EntitySystem<DoorSlides>
{
    void ForEach(Door& door, float dt) {}
    void OnFixedUpdate(ECS::World& world, float dt) {}
};

// Names near a constant of the engine: one that the module uses, a parameter, a local, one of another struct, and one
// beside the constant that it is near.
struct DoorRates : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate2 = ECS::SystemRate::Hz(10.0);
    static void Use(ECS::SystemRate fixedUpdateRate) { static ECS::SystemRate fixedUpdateRates; }
    void OnStart(ECS::World& world) { Use(FixedUpdateRate2); }
    struct Slow
    {
        static constexpr ECS::SystemRate FixedUpdateRat = ECS::SystemRate::Hz(1.0);
    };
};
struct DoorSteps : ECS::EntitySystem<DoorSteps>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemCadence Cadences = ECS::SystemCadence::Frame;
    void ForEach(Door& door, float dt) {}
};

// The body of ForEach names the constant before its declaration.
struct DoorWalks : ECS::EntitySystem<DoorWalks>
{
    void ForEach(Door& door, float dt) { Beat(Cadence == ECS::SystemCadence::Frame); }
    static constexpr auto Cadence = ECS::SystemCadence::Simulation;
};

// A Cadence and a rate of the game: a private member of another type beside a use of the engine's type, a function, and a
// member that is no constant.
struct DoorKnocks : ECS::EntitySystem<DoorKnocks>
{
    void ForEach(Door& door, float dt) { Beat(Mode == ECS::SystemCadence::Frame && Cadence > 1); }
    ECS::SystemCadence Mode = {};
private:
    int Cadence = 2;
};
struct DoorHammers : ECS::EntitySystem<DoorHammers>
{
    void ForEach(Door& door, float dt) {}
    float Cadence() const { return Mode == ECS::SystemCadence::Frame ? 1.0f : 2.0f; }
    ECS::SystemCadence Mode = {};
    ECS::SystemRate fixedUpdateRate_;
    static ECS::SystemRate FixedUpdateRate1();
};

// The constructor does the work.
struct DoorBells : ECS::SystemBase
{
    DoorBells() { Subscribe(this); }
};

#define GAME_HOOKS() void OnUpdate(ECS::World& world, float dt) {}
struct DoorSounds : ECS::SystemBase
{
    GAME_HOOKS()
};

#define GAME_UPDATE void OnUpdate(ECS::World& world, float dt) {}
struct DoorSmells : ECS::SystemBase
{
    int Count = 0;
    GAME_UPDATE;
};
struct DoorColors : ECS::SystemBase
{
    void Reset() {}
    GAME_UPDATE
};
struct DoorShapes : ECS::SystemBase
{
public:
    GAME_UPDATE void Reset() {}
};
struct DoorFrames : ECS::SystemBase
{
    GAME_UPDATE
    GAME_STATS;
};
struct DoorLocks : ECS::SystemBase
{
    GAME_UPDATE
    enum { Open, Closed };
};
struct DoorPanels : ECS::SystemBase
{
    GAME_UPDATE
    union { int Count; float Weight; };
};

// Doors.inl calls the function that is near a hook.
struct DoorHandles : ECS::SystemBase
{
    void OnStart(ECS::World& world);
    void OnUpdated(ECS::World& world) {}
};

// More systems that the scanner cannot register, which Doors.cpp registers.
class DoorLights : public ECS::SystemBase
{
public:
    void OnUpdate(ECS::World& world, float dt) {}
};
struct Castle
{
    struct Gate : ECS::EntitySystem<Gate>
    {
        void ForEach(Door& door) {}
    };
};
}

#include "Doors.inl"
