#include "Doors.h"
#include <GameSDK/GameSDK.h>

GE_REGISTER_COMPONENT(Game::Door::Handle, Turn);
GE_REGISTER_TAG_COMPONENT(Game::Locked);

namespace
{
// A component of this file only, and a base that only this file inherits.
struct Visited : ECS::ComponentBase
{
    int Count = 0;
};
struct Repair : Game::Replaced
{
    float Seconds = 0.0f;
};
}

void MeasureDoors()
{
    struct Sample : ECS::ComponentBase
    {
        int Count = 0;
    };
}
