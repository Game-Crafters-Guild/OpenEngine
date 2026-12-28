#pragma once
#include <GameSDK/System.h>

struct CountedSystem : ECS::SystemBase
{
    int Count = 0;
};
struct Doors : CountedSystem
{
    void Open() {}
};
