#pragma once

// The CPU finish of a far form's bake (designs/rendering/far-representation.md, 3c): the captured frames
// in, the encoded atlas chains out: three, and a fourth for a form whose materials let light through. Each strip of
// frames is finished as it arrives; only its 8-bit levels are kept.

#include "Assets/FarRepresentationCache.h"
#include "FarMatchMeasures.h"
#include "Types/Types.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <string>

namespace GameEngine
{
class TextureCookWorkers;
}

namespace GameEngine::Engine::Renderer
{

/// One frame's levels, tightly packed RGBA8, finest first.
struct FarFrameLevels
{
    Vector<Vector<uint8>> Map0;
    Vector<Vector<uint8>> Map1;
    Vector<Vector<uint8>> Map2;
    Vector<Vector<uint8>> Map3;
    bool Empty = true;
    /// A texel of the frame stores a transmission share above 0, so the form keeps map 3.
    bool Transmits = false;
};

/// Threads: AddStrip calls for different rows may run at once on different threads, and each row is added
/// by one call at a time. IsComplete and Finish run after every AddStrip call has returned.
class FarFormFinish
{
  public:
    /// Samples per output texel side: the bake renders each frame at twice its stored size.
    static constexpr uint32 kSupersample = kFarCaptureSupersample;

    explicit FarFormFinish(const FarFormLayout& layout);

    /// Adds the frames of one strip, frame row `row`. Each capture is FrameCount * 2F wide and 2F high,
    /// rows top to bottom: `color` RGBA8 sRGB (base color, coverage 0 or 1), `normalDepth` RGBA16F (the
    /// normal in the frame's view axes, the depth from the frame's front in [0, 1]), `surface` RGBA8
    /// (roughness, metallic, occlusion, transmission share). False when a size does not match the layout.
    bool AddStrip(uint32 row, std::span<const uint8> color, std::span<const uint8> normalDepth,
                  std::span<const uint8> surface);

    /// True once every row is added.
    bool IsComplete() const;

    /// Assembles and block-compresses the atlas levels; `workers`, when given, take encode bands, and the bytes
    /// do not change. False with `error` set when every frame is empty or an encode fails. `emptyFrames` gets
    /// each empty frame's index (row * FrameCount + column); `encodeTime` gets the encode's wall time.
    bool Finish(TextureCookWorkers* workers, FarFormMaps& maps, Vector<uint32>& emptyFrames,
                std::chrono::steady_clock::duration& encodeTime, std::string& error) const;

  private:
    void FinishFrame(uint32 column, uint32 row, std::span<const uint8> color, std::span<const uint8> normalDepth,
                     std::span<const uint8> surface);

    FarFormLayout m_Layout;
    Vector<FarFrameLevels> m_Frames;
    // One byte per row, not a packed bit, so two threads that add two rows write two different bytes.
    Vector<uint8> m_RowsAdded;
};

} // namespace GameEngine::Engine::Renderer
