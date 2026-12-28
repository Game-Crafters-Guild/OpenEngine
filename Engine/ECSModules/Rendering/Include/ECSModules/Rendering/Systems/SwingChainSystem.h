#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <memory>
#include <vector>

namespace GameEngine { namespace Engine::Renderer {

struct BoneSocketResolutions;
class RenderServices;

/// Swings the bound SwingChains of each character after every producer of the pose and before the upload. Per
/// character it steps the chains on the gameplay seconds and writes the swung joints into the palette of each runtime
/// of the character and into WatchedBoneInMesh, so a socket on the end of a braid follows the braid. A skin joint
/// below a chain joint follows its chain joint. A chain whose first joint lies below a joint of another chain swings
/// where that joint was drawn in the last update and is then drawn from that joint as drawn now. Characters step in
/// parallel; the result does not depend on the workers.
class SwingChainSystem : public ECS::ISystem
{
public:
    // The particle state is not saved: in edit mode a clip preview shows the clip unswung.
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    /// `resolutions` is the table that BoneSocketResolveSystem fills. `renderServices` may be null.
    SwingChainSystem(std::shared_ptr<const BoneSocketResolutions> resolutions, RenderServices* renderServices);
    ~SwingChainSystem() override;

    const char* GetName() const override { return "SwingChain"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    friend struct SwingChainSystemTestAccess;
    struct Character;

    // Binds each character again whose chains, shapes or watched joints changed; keeps every other one as it is.
    void Bind(ECS::World& world);
    // True when the resolve pass changed the watched joints of a bound runtime without a new resolution.
    bool WatchesChanged() const;
    // After an edit of a SwingChain: gives each bound chain its new settings with its particles kept, and binds again
    // a character in which a chain's Weight went to 0 or from 0.
    void ApplyChainEdits(const ECS::World& world);
    // After an edit of a SwingShape: binds again each character whose bound shape changed size, place or kind.
    void ApplyShapeEdits(const ECS::World& world);

    std::shared_ptr<const BoneSocketResolutions> m_Resolutions;
    RenderServices* m_RenderServices = nullptr;
    ECS::ChangeGate m_ChainGate;
    ECS::ChangeGate m_ShapeGate;
    uint64 m_BoundVersion = 0;
    bool m_Bound = false;
    std::vector<std::unique_ptr<Character>> m_Characters;
    // The characters whose chains stepped and moved in the last update.
    uint32 m_AwakeCharacters = 0;
};

} } // namespace GameEngine::Engine::Renderer
