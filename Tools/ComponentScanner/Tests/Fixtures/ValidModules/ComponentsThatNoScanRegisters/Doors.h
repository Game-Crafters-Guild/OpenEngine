#pragma once
#include <GameSDK/Component.h>

namespace Game
{
// Registered by hand, in this header or in a source file.
class Hinge : public ECS::ComponentBase
{
  public:
    float Angle = 0.0f;
};
GE_REGISTER_COMPONENT(Hinge, Angle);
struct Door
{
    struct Handle : ECS::ComponentBase
    {
        float Turn = 0.0f;
    };
};
struct Locked : ECS::ComponentBase
{
};

// Bases, whose derived structs are the components.
class Openable : public ECS::ComponentBase
{
  public:
    float Opening = 0.0f;
};
struct Gate : Openable
{
};
struct Marked : ECS::ComponentBase
{
};
struct Key : Marked
{
    int Number = 0;
};
struct Replaced : ECS::ComponentBase
{
};
template <class Self>
class Counted : public ECS::ComponentBase
{
};

// An empty struct with no engine base, and a tag.
struct DoorEvent
{
};
// @ge-tag
struct Broken : ECS::ComponentBase
{
};
}
