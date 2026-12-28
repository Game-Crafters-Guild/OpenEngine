#pragma once
#include <GameSDK/Component.h>

struct Stat : ECS::ComponentBase
{
    float Value = 1.0f;
};
#define GAME_STAT(Name) struct Name : Stat {}
