#pragma once
#include <GameSDK/Component.h>

namespace Game
{
class Health : public ECS::ComponentBase
{
  public:
    float Value = 1.0f;
};
}
