// A build check: ModifierBakeInputs.h and TileCompose.h compile alone and keep the modifier system's header out. A
// caller makes a bake job's inputs from a tiled terrain while ModifierStack stays an incomplete type.
#include "TerrainECS/ModifierBakeInputs.h"
#include "TerrainECS/TileCompose.h"

#include <memory>

namespace GameEngine::TerrainECS
{
namespace
{
template <typename T>
constexpr bool kIsCompleteType = requires { sizeof(T); };

static_assert(!kIsCompleteType<ModifierStack>,
              "ModifierBakeInputs.h includes the definition of ModifierStack (TerrainModifierSystem.h)");

[[maybe_unused]] std::shared_ptr<const ModifierBakeInputs> MakeBakeInputs(const TiledTerrainData& tiled)
{
    auto inputs = std::make_shared<ModifierBakeInputs>();
    inputs->Config = tiled.Config;
    inputs->WorldOriginX = tiled.Corner().Float32X();
    inputs->WorldOriginZ = tiled.Corner().Float32Z();
    inputs->Stack = tiled.GatheredModifierStack;
    return inputs;
}
} // namespace
} // namespace GameEngine::TerrainECS
