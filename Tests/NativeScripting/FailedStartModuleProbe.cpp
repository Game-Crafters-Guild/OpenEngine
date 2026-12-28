// A module that registers one component and fails while it makes the second one: the registration of a component takes
// the default values from an object of it.
#include "Components/ComponentRegistration.h"

namespace ge_failed_start
{
struct FailedStartFirst
{
    int Value = 7;
};

struct FailedStartSecond
{
    FailedStartSecond()
    {
        int* volatile target = nullptr;
        *target = 1;
    }
    int Value = 0;
};
} // namespace ge_failed_start

GE_REGISTER_COMPONENT(ge_failed_start::FailedStartFirst, Value)
GE_REGISTER_COMPONENT(ge_failed_start::FailedStartSecond, Value)
