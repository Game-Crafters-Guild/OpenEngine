#pragma once

#include "Mathematics/Vector2.h"
#include "Noise/Gradient/GradientNoise2D.h"
#include "Terrain/TerrainNoiseStack.h"
#include "Types/Types.h"

#include <cassert>
#include <vector>

namespace GameEngine::Terrain
{

/// The base noise stack of one bake frame: the anchor's cells of each octave, split once for every sample of the
/// frame (SampleWorldSpaceNoise). Read-only after construction, so threads may share one.
class TerrainNoiseFrame
{
public:
    /// The world frame of the default stack.
    TerrainNoiseFrame() : TerrainNoiseFrame(TerrainNoiseStack{}, {0.0f, 0.0f}) {}
    /// @param anchor In meters: the frame's origin, x is world X and y is world Z. {0, 0} for world 32 bits.
    TerrainNoiseFrame(const TerrainNoiseStack& stack, Mathematics::Vector2 anchor);

    const TerrainNoiseStack& Stack() const { return m_Stack; }
    /// The anchor's cells at octave `octave`'s frequency. The octave is below Stack().Octaves.
    const Noise::NoiseAnchorCells2D& OctaveAnchor(uint32 octave) const
    {
        assert(octave < m_OctaveAnchors.size() && "TerrainNoiseFrame: the octave is past the stack's octaves");
        return m_OctaveAnchors[octave];
    }

private:
    TerrainNoiseStack m_Stack;
    std::vector<Noise::NoiseAnchorCells2D> m_OctaveAnchors;
};

} // namespace GameEngine::Terrain
