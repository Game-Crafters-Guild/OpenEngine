#pragma once
#include <GameSDK/System.h>

#define GAME_API
struct GAME_API Doors : ECS::SystemBase
{
    int Opened = 0;
};
