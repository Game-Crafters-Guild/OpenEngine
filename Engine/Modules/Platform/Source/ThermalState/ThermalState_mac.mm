#include "Platform/ThermalState.h"
#include "ThermalState/ThermalState_mac.h"

#if defined(__APPLE__)

#import <Foundation/Foundation.h>

namespace GameEngine::Platform
{

namespace Detail
{

ThermalState MapAppleThermalState(long rawState)
{
    switch (rawState)
    {
        case static_cast<long>(NSProcessInfoThermalStateNominal):
            return ThermalState::Nominal;
        case static_cast<long>(NSProcessInfoThermalStateFair):
            return ThermalState::Fair;
        case static_cast<long>(NSProcessInfoThermalStateSerious):
            return ThermalState::Serious;
        case static_cast<long>(NSProcessInfoThermalStateCritical):
            return ThermalState::Critical;
        default:
            return ThermalState::Unknown;
    }
}

} // namespace Detail

ThermalState GetThermalState()
{
    @autoreleasepool
    {
        const NSProcessInfoThermalState rawState = [[NSProcessInfo processInfo] thermalState];
        return Detail::MapAppleThermalState(static_cast<long>(rawState));
    }
}

} // namespace GameEngine::Platform

#endif // __APPLE__
