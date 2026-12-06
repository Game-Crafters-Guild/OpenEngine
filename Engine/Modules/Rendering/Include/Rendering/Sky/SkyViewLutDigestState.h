#pragma once

#include "Mathematics/Vector3.h"

#include <cstdint>

namespace GameEngine
{
namespace Rendering
{

/// The two sky-view LUTs: the camera's (the sky the view shows) and the surface's (the sky over the
/// ground under the camera, which the image-based lighting bakes from above the lowest band).
enum class SkyViewLut : uint8_t
{
    Camera,
    Surface,
};

/// The digest of the sky inputs one sky-view LUT holds. The node marks it after the dispatch runs;
/// a fresh texture or a device rebuild resets it, so a reader never trusts undefined contents.
/// Within a frame that declares the dispatch, a pass that samples the LUT reads the Held values.
class SkyViewLutDigestState
{
  public:
    bool IsCurrentFor(uint64_t digest) const { return m_Computed && m_Digest == digest; }
    /// The digest the LUT holds, or 0 while it holds nothing.
    uint64_t ComputedDigest() const { return m_Computed ? m_Digest : 0; }
    bool IsComputed() const { return m_Computed; }
    /// The digest the LUT holds once the dispatch declared this frame runs (else the computed digest).
    uint64_t HeldDigest() const { return m_Declared ? m_DeclaredDigest : ComputedDigest(); }
    /// The eye's local up the LUT holds once the dispatch declared this frame runs: +Y while it holds nothing.
    const Mathematics::Vector3& HeldEyeUp() const { return m_Declared ? m_DeclaredEyeUp : m_EyeUp; }
    /// Meters: the eye's height over the planet's surface that the LUT holds once the dispatch declared
    /// this frame runs: 0 while it holds nothing.
    float HeldEyeAltitude() const { return m_Declared ? m_DeclaredEyeAltitude : m_EyeAltitude; }
    /// The node calls it where it declares the dispatch, with the values MarkComputed gets after it.
    void MarkDeclared(uint64_t digest, const Mathematics::Vector3& eyeUp, float eyeAltitude)
    {
        m_DeclaredDigest = digest;
        m_DeclaredEyeUp = eyeUp;
        m_DeclaredEyeAltitude = eyeAltitude;
        m_Declared = true;
    }
    void MarkComputed(uint64_t digest, const Mathematics::Vector3& eyeUp, float eyeAltitude)
    {
        m_Digest = digest;
        m_EyeUp = eyeUp;
        m_EyeAltitude = eyeAltitude;
        m_Computed = true;
        m_Declared = false;
    }
    void Reset()
    {
        m_Computed = false;
        m_Declared = false;
        m_EyeUp = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
        m_EyeAltitude = 0.0f;
    }

  private:
    uint64_t m_Digest = 0;
    Mathematics::Vector3 m_EyeUp{0.0f, 1.0f, 0.0f};
    float m_EyeAltitude = 0.0f;
    bool m_Computed = false;
    uint64_t m_DeclaredDigest = 0;
    Mathematics::Vector3 m_DeclaredEyeUp{0.0f, 1.0f, 0.0f};
    float m_DeclaredEyeAltitude = 0.0f;
    bool m_Declared = false;
};

} // namespace Rendering
} // namespace GameEngine
