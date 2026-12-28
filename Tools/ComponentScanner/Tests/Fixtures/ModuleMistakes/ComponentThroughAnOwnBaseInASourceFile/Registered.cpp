#include <GameSDK/GameSDK.h>

namespace Other
{
struct Health : ECS::ComponentBase
{
    float Value = 1.0f;
};
GE_REGISTER_COMPONENT(Health, Value);
}
