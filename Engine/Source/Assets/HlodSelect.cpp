#include "Assets/HlodSelect.h"

#include <algorithm>
#include <cmath>

namespace GameEngine {
namespace Hlod {

SwitchConfig MakeSwitchConfig(float switchCoverage, float switchHysteresis) {
    SwitchConfig config;
    config.EnterCoverage = std::max(switchCoverage, 0.0f);
    const float band = std::max(switchHysteresis, 0.0f);
    config.ExitCoverage = config.EnterCoverage * (1.0f + band);
    return config;
}

float ClusterCoverage(const ViewLod& view, const Mathematics::WorldPosition& sphereCenter, float sphereRadius) {
    if (view.Projection.ScaleY <= 0.0f)
        return kAlwaysMembersCoverage; // LOD disabled (no camera, 2D view) -> keep members

    const Mathematics::Vector3 offset = view.Eye - sphereCenter;
    const float dist = std::sqrt(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z);
    return view.Projection.Coverage(sphereRadius, dist) * std::exp2(view.LodBiasGlobal);
}

bool UpdateProxyActive(bool wasProxyActive, float coverage, const SwitchConfig& config) {
    if (wasProxyActive) {
        // Stay proxy until coverage rises past the (larger) exit threshold.
        return coverage < config.ExitCoverage;
    }
    // Engage proxy only once coverage drops below the enter threshold.
    return coverage < config.EnterCoverage;
}

} // namespace Hlod
} // namespace GameEngine
