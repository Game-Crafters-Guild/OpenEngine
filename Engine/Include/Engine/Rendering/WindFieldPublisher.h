#pragma once

#include "Engine/Rendering/WindField.h"

#include <string>

namespace GameEngine::ECS
{
struct EntityHandle;
}

namespace GameEngine::Engine::Renderer
{

struct WindPublication;

/// One publisher per scheduled world. Its lifetime bounds the world's entry in the field lookup.
class WindFieldPublisher
{
public:
    WindFieldPublisher() = default;
    ~WindFieldPublisher();
    WindFieldPublisher(const WindFieldPublisher&) = delete;
    WindFieldPublisher& operator=(const WindFieldPublisher&) = delete;
    void Update(ECS::World& world, const Wind::WindFrame& frame, float64 clockSeconds);

    /// The Inspector shares the log message while this volume is in a tie. Read outside publication.
    static std::shared_ptr<const std::string> GetOverrideWarning(const ECS::World& world, ECS::EntityHandle entity);

private:
    void Unregister();
    uint64 m_WorldId = 0;
    std::shared_ptr<WindPublication> m_Publication;
    std::shared_ptr<WindFieldData> m_Next;
};

} // namespace GameEngine::Engine::Renderer
