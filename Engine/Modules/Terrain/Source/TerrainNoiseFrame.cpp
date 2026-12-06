#include "Terrain/TerrainNoiseFrame.h"

namespace GameEngine::Terrain
{

TerrainNoiseFrame::TerrainNoiseFrame(const TerrainNoiseStack& stack, Mathematics::Vector2 anchor) : m_Stack(stack)
{
    // The frequency sequence of SampleWorldSpaceNoise: octave k reads TopFrequency x 2^k.
    m_OctaveAnchors.reserve(stack.Octaves);
    float32 frequency = stack.TopFrequency;
    for (uint32 octave = 0; octave < stack.Octaves; ++octave)
    {
        m_OctaveAnchors.push_back(Noise::NoiseAnchorCells2D::Split(anchor, frequency));
        frequency *= 2.0f;
    }
}

} // namespace GameEngine::Terrain
