#include "Rendering/ParticleDraw/ParticleDrawClasses.h"

#include "Engine/Rendering/Material.h"

#include <algorithm>

namespace GameEngine::Particles
{

ParticleDrawClasses::Key ParticleDrawClasses::KeyOf(const Engine::Renderer::Material& material)
{
    return {Engine::Renderer::MakeSortedTransparentRunMaterialKey(material), material.GetGraphicsPipelineId()};
}

void ParticleDrawClasses::BeginFrame()
{
    m_ClassOf.Clear();
    m_Keys.clear();
    std::erase(m_Representatives, nullptr);
    for (const Engine::Renderer::Material* representative : m_Representatives)
        m_Keys.push_back(KeyOf(*representative));
}

uint32 ParticleDrawClasses::ClassOf(const Engine::Renderer::Material& material)
{
    if (const uint32* known = m_ClassOf.Find(&material))
        return *known;
    const Key key = KeyOf(material);
    const auto match = std::find(m_Keys.begin(), m_Keys.end(), key);
    const auto drawClass = static_cast<uint32>(match - m_Keys.begin());
    if (match == m_Keys.end())
    {
        m_Representatives.push_back(nullptr);
        m_Keys.push_back(key);
    }
    m_ClassOf.GetOrInsert(&material) = drawClass;
    return drawClass;
}

const Engine::Renderer::Material* ParticleDrawClasses::Bind(uint32 drawClass, const Engine::Renderer::Material& material)
{
    const Engine::Renderer::Material*& representative = m_Representatives[drawClass];
    if (!representative)
        representative = &material;
    return representative;
}

void ParticleDrawClasses::Forget(const Engine::Renderer::Material& material)
{
    const auto found = std::find(m_Representatives.begin(), m_Representatives.end(), &material);
    if (found == m_Representatives.end())
        return;
    // m_Keys holds the key of each class, at the same index.
    m_Keys.erase(m_Keys.begin() + (found - m_Representatives.begin()));
    m_Representatives.erase(found);
    // Class numbers after the forgotten class moved down by one.
    m_ClassOf.Clear();
}

} // namespace GameEngine::Particles
