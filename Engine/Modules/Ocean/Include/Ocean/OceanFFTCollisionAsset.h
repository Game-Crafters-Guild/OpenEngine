#pragma once

#include "AssetCore/DataAsset.h"
#include "Ocean/OceanFFT.h"
#include "Ocean/OceanQuery.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Ocean
{

struct OceanFFTDisplacementSample
{
    float32 X = 0.0f;
    float32 Y = 0.0f;
    float32 Z = 0.0f;
};

// Metadata carried by a periodic CPU collision bake. Samples are stored as
// FrameCount square, periodic grids of Resolution x Resolution displacements.
// LoopLength is the world-space tile period; LoopPeriod is the time period.
struct OceanFFTCollisionAssetDesc
{
    uint32 FormatVersion = 1u;
    uint32 Resolution = 0u;
    uint32 FrameCount = 0u;
    float32 TimeResolution = 0.0f;
    float32 LoopPeriod = 0.0f;
    float32 LoopLength = 0.0f;
    float32 SmallestWavelength = 0.0f;
    float32 SpatialResolution = 0.0f;
    float32 SeaLevel = 0.0f;
    uint64 SpectrumHash = 0u;
};

class OceanFFTCollisionAsset
{
public:
    static constexpr uint32 kFileVersion = 1u;

    bool Reset(const OceanFFTCollisionAssetDesc& desc,
               std::vector<OceanFFTDisplacementSample> samples,
               std::string* error = nullptr);

    bool IsValid() const;
    bool IsCompatible(uint64 expectedSpectrumHash) const;
    const OceanFFTCollisionAssetDesc& GetDesc() const { return m_Desc; }
    const std::vector<OceanFFTDisplacementSample>& GetSamples() const { return m_Samples; }

    // Samples the displaced surface at the X and Z of `point`. Horizontal
    // displacement is inverted iteratively so the returned height/normal refer to
    // the visible surface above the query point, not the undisplaced FFT texel.
    // The point wraps by LoopLength relative to its sector, and the sector's offset
    // into the loop is added last: exact at any distance from the origin.
    bool SampleSurface(const Mathematics::WorldPosition& point, float32 time,
                       OceanSurfaceSample& outSample) const;

    bool SaveBinary(const std::filesystem::path& path, std::string* error = nullptr) const;
    // Parses the bytes of a collision data file (the format SaveBinary writes).
    bool ParseBinary(std::span<const uint8> bytes, std::string* error = nullptr);

    // Stable settings hash used by extraction and the baker. It deliberately
    // hashes the complete GPU spectrum packet, including per-octave controls.
    static uint64 ComputeSpectrumHash(const OceanFFTParamsGPU& params);

private:
    // (localX, localZ) is relative to a sector origin whose offset into the loop is (loopOffsetX, loopOffsetZ).
    OceanFFTDisplacementSample SampleDisplacement(float32 localX, float32 localZ, float32 loopOffsetX,
                                                  float32 loopOffsetZ, float32 time) const;
    float32 SampleHeightInverted(float32 localX, float32 localZ, float32 loopOffsetX, float32 loopOffsetZ,
                                 float32 time, OceanFFTDisplacementSample* outDisplacement = nullptr) const;

    OceanFFTCollisionAssetDesc m_Desc{};
    std::vector<OceanFFTDisplacementSample> m_Samples;
};

// Callback-based clean-room bake entry point. The callback supplies one periodic
// displacement texel for a frame/time/world coordinate, making the asset writer
// usable with GPU readback, deterministic reference data, or offline tools.
using OceanFFTCollisionBakeSampleFn = bool (*)(uint32 frame, float32 time,
                                               float32 worldX, float32 worldZ,
                                               OceanFFTDisplacementSample& out,
                                               void* userData);

bool BakeOceanFFTCollision(const OceanFFTCollisionAssetDesc& desc,
                           OceanFFTCollisionBakeSampleFn sample,
                           void* userData,
                           OceanFFTCollisionAsset& outAsset,
                           std::string* error = nullptr);

} // namespace GameEngine::Ocean

template <>
struct GameEngine::DataAssetFormat<GameEngine::Ocean::OceanFFTCollisionAsset>
{
    static constexpr AssetType kType = AssetType::OceanFFTCollision;
    static constexpr const char* kNoun = "Ocean FFT collision";
    static bool Parse(std::span<const uint8> bytes, Ocean::OceanFFTCollisionAsset& collision, std::string& error)
    {
        return collision.ParseBinary(bytes, &error);
    }
};

namespace GameEngine::Ocean
{

/// An ocean FFT collision asset (<name>.oceanfft). The asset manager parses it in its load and reload.
using OceanFFTCollision = DataAsset<OceanFFTCollisionAsset>;

} // namespace GameEngine::Ocean
