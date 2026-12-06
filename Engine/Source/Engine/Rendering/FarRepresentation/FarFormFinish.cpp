#include "FarFormFinish.h"

#include "Assets/TextureCook.h"
#include "Core/CpuProfiler.h"
#include "FarFrameGrid.h"
#include "FarMatchMeasures.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Types/Color.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>

namespace GameEngine::Engine::Renderer
{

namespace
{

using Mathematics::Vector3;

constexpr uint32 kChannels = 4u;
constexpr uint32 kHalfBytesPerSample = 8u;

// One level of one frame at full precision, the normals in the model's frame: the form the chains of maps 1 to 3
// are built from.
using FrameLevel = FarResolvedImage;

uint8 ToUnorm8(float value)
{
    return static_cast<uint8>(std::lround(Math::Clamp01(value) * 255.0f));
}

// A value in [-1, 1] as an unsigned byte, 0.5 as zero: each component of the stored mean normal.
uint8 ToSigned8(float value)
{
    return ToUnorm8(0.5f + 0.5f * value);
}

// The mean normal of a texel in the frame's own axes (right, up, toward the frame's eye).
Vector3 FrameMean(const Vector3& modelMean, const FarFrameAxes& axes)
{
    return Vector3(Vector3::Dot(modelMean, axes.Right), Vector3::Dot(modelMean, axes.Up),
                   -Vector3::Dot(modelMean, axes.Forward));
}

uint8 LinearToSrgb8(float value)
{
    return ToUnorm8(ColorLinear(value, 0.0f, 0.0f).ToSRGB().r);
}

// Fills every texel with no coverage from the nearest covered texel, in breadth-first order from the
// covered texels, so no mip pulls the background into the surface's color, normal or depth (3c step 2).
// Coverage stays 0 there. One visit per texel; the order is fixed, so the result is too.
void Dilate(FrameLevel& level)
{
    const uint32 size = level.Size;
    Vector<uint8> filled(size * size, 0);
    Vector<uint32> queue;
    queue.reserve(size * size);
    for (uint32 texel = 0; texel < size * size; ++texel)
        if (level.Coverage[texel] > 0.0f)
        {
            filled[texel] = 1u;
            queue.push_back(texel);
        }
    for (std::size_t head = 0; head < queue.size(); ++head)
    {
        const uint32 from = queue[head];
        const uint32 x = from % size;
        const uint32 y = from / size;
        const uint32 neighbors[4] = {x > 0 ? from - 1 : from, x + 1 < size ? from + 1 : from,
                                     y > 0 ? from - size : from, y + 1 < size ? from + size : from};
        for (uint32 to : neighbors)
        {
            if (filled[to])
                continue;
            filled[to] = 1u;
            level.LinearColor[to] = level.LinearColor[from];
            level.Normal[to] = level.Normal[from];
            level.MeanNormal[to] = level.MeanNormal[from];
            level.Depth[to] = level.Depth[from];
            level.Roughness[to] = level.Roughness[from];
            level.Occlusion[to] = level.Occlusion[from];
            level.Transmission[to] = level.Transmission[from];
            queue.push_back(to);
        }
    }
}

// The next level of the baker's chain for maps 1 to 3 (3c step 4), from the values below, never from encoded ones. The
// mean normal is the mean of the mean normals below: its length is that of the mean of every level-0 texel's normals
// under the texel. Roughness folds the length of the mean of the unit normals below.
FrameLevel Downsample(const FrameLevel& fine)
{
    FrameLevel coarse(fine.Size / 2u);
    for (uint32 y = 0; y < coarse.Size; ++y)
        for (uint32 x = 0; x < coarse.Size; ++x)
        {
            Vector3 normal, meanNormal;
            float coverage = 0.0f, roughness = 0.0f, occlusion = 0.0f, transmission = 0.0f, depth = 0.0f,
                  coveredDepth = 0.0f;
            for (uint32 dy = 0; dy < 2u; ++dy)
                for (uint32 dx = 0; dx < 2u; ++dx)
                {
                    const uint32 child = (y * 2u + dy) * fine.Size + x * 2u + dx;
                    normal = normal + fine.Normal[child];
                    meanNormal = meanNormal + fine.MeanNormal[child];
                    coverage += fine.Coverage[child];
                    roughness += fine.Roughness[child];
                    occlusion += fine.Occlusion[child];
                    transmission += fine.Transmission[child];
                    depth += fine.Depth[child];
                    coveredDepth += fine.Depth[child] * fine.Coverage[child];
                }
            const uint32 index = y * coarse.Size + x;
            const Vector3 mean = normal * 0.25f;
            coarse.Normal[index] = mean.NormalizeOr(fine.Normal[(y * 2u) * fine.Size + x * 2u]);
            coarse.MeanNormal[index] = meanNormal * 0.25f;
            coarse.Coverage[index] = coverage * 0.25f;
            coarse.Roughness[index] = FoldFarNormalVariance(roughness * 0.25f, mean.Length());
            coarse.Depth[index] = coverage > 0.0f ? coveredDepth / coverage : depth * 0.25f;
            coarse.Occlusion[index] = occlusion * 0.25f;
            coarse.Transmission[index] = transmission * 0.25f;
        }
    return coarse;
}

// Map 1 as RGBA8 for the BC7 encode: x and y of the stored mean normal (signed, 0.5 as zero), the depth, the roughness.
// The stored vector is the unnormalized mean of the unit normals under the texel, in the frame's axes, so its length
// is Lm; it is linear, so a filtered read of it is the mean of the vectors it reads. Its z is in map 2 G.
Vector<uint8> EncodeMap1(const FrameLevel& level, const FarFrameAxes& axes)
{
    Vector<uint8> bytes(level.Size * level.Size * kChannels);
    for (uint32 texel = 0; texel < level.Size * level.Size; ++texel)
    {
        const Vector3 mean = FrameMean(level.MeanNormal[texel], axes);
        bytes[texel * kChannels + 0] = ToSigned8(mean.x);
        bytes[texel * kChannels + 1] = ToSigned8(mean.y);
        bytes[texel * kChannels + 2] = ToUnorm8(level.Depth[texel]);
        bytes[texel * kChannels + 3] = ToUnorm8(level.Roughness[texel]);
    }
    return bytes;
}

// Map 2 as RGBA8 for the BC5 encode, which keeps R and G, each in a block of its own: the occlusion and z of the stored
// mean normal (signed, 0.5 as zero; below 0 where the normals under the texel face away from the eye on the whole).
Vector<uint8> EncodeMap2(const FrameLevel& level, const FarFrameAxes& axes)
{
    Vector<uint8> bytes(level.Size * level.Size * kChannels, 0);
    for (uint32 texel = 0; texel < level.Size * level.Size; ++texel)
    {
        bytes[texel * kChannels + 0] = ToUnorm8(level.Occlusion[texel]);
        bytes[texel * kChannels + 1] = ToSigned8(FrameMean(level.MeanNormal[texel], axes).z);
    }
    return bytes;
}

// Map 3 as RGBA8 for the BC4 encode, which keeps R: the transmission share.
Vector<uint8> EncodeMap3(const FrameLevel& level)
{
    Vector<uint8> bytes(level.Size * level.Size * kChannels, 0);
    for (uint32 texel = 0; texel < level.Size * level.Size; ++texel)
        bytes[texel * kChannels] = ToUnorm8(level.Transmission[texel]);
    return bytes;
}

// True when a texel of `level` stores a transmission share above 0.
bool Transmits(const FrameLevel& level)
{
    return std::any_of(level.Transmission.begin(), level.Transmission.end(),
                       [](float share) { return ToUnorm8(share) > 0u; });
}

// Copies frame (column, row)'s level into the atlas level, rows top to bottom.
void PlaceFrame(Vector<uint8>& atlas, uint32 atlasSide, uint32 column, uint32 row, uint32 frameSide,
                const Vector<uint8>& frame)
{
    for (uint32 y = 0; y < frameSide; ++y)
        std::memcpy(atlas.data() + ((row * frameSide + y) * atlasSide + column * frameSide) * kChannels,
                    frame.data() + y * frameSide * kChannels, frameSide * kChannels);
}

// The cook's own encode of one atlas level to `output` (BC7, BC5 or BC4), spread across `workers` when given.
bool CompressLevel(const Vector<uint8>& rgba, uint32 side, TextureCookOutput output, TextureCookWorkers* workers,
                   Vector<uint8>& out, std::string& error)
{
    TextureCookMipLevel level;
    level.Bytes = rgba;
    level.Width = side;
    level.Height = side;
    std::vector<uint8> bytes;
    if (!CompressTextureCookLevel(level, false, output, 0u, bytes, error, {}, workers))
        return false;
    out.assign(bytes.begin(), bytes.end());
    return true;
}

} // namespace

FarFormFinish::FarFormFinish(const FarFormLayout& layout)
    : m_Layout(layout), m_Frames(layout.FrameCount * layout.FrameCount), m_RowsAdded(layout.FrameCount, uint8(0))
{
}

bool FarFormFinish::AddStrip(uint32 row, std::span<const uint8> color, std::span<const uint8> normalDepth,
                             std::span<const uint8> surface)
{
    const std::size_t samples = static_cast<std::size_t>(m_Layout.FrameCount) * m_Layout.FrameSize * kSupersample *
                                m_Layout.FrameSize * kSupersample;
    if (row >= m_Layout.FrameCount || color.size() != samples * kChannels || surface.size() != samples * kChannels ||
        normalDepth.size() != samples * kHalfBytesPerSample)
        return false;
    for (uint32 column = 0; column < m_Layout.FrameCount; ++column)
        FinishFrame(column, row, color, normalDepth, surface);
    m_RowsAdded[row] = 1u;
    return true;
}

bool FarFormFinish::IsComplete() const
{
    return std::all_of(m_RowsAdded.begin(), m_RowsAdded.end(), [](uint8 added) { return added != 0u; });
}

void FarFormFinish::FinishFrame(uint32 column, uint32 row, std::span<const uint8> color,
                                std::span<const uint8> normalDepth, std::span<const uint8> surface)
{
    const uint32 size = m_Layout.FrameSize;
    const uint32 sampleSide = size * kSupersample;
    const FarFrameAxes axes = FarFrameAxesFor(FarFrameDirection(column, row, m_Layout.FrameCount));

    // 3c step 1: four samples per texel, the frame's view normals mapped into the model's frame.
    const FarCaptureSamples samples{color, normalDepth, surface, m_Layout.FrameCount * sampleSide};
    FrameLevel level = ResolveFarCapture(samples, column * sampleSide, 0u, size, axes);
    const bool anyCovered =
        std::any_of(level.Coverage.begin(), level.Coverage.end(), [](float coverage) { return coverage > 0.0f; });

    FarFrameLevels& frame = m_Frames[row * m_Layout.FrameCount + column];
    frame.Empty = !anyCovered;
    frame.Map0.clear();
    frame.Map1.clear();
    frame.Map2.clear();
    frame.Map3.clear();
    frame.Transmits = false;
    if (frame.Empty)
        return;
    Dilate(level);
    frame.Transmits = Transmits(level);

    // 3c step 3: map 0 takes the cook's own chain, which keeps the mean coverage of each level: a drawn far quad keeps
    // a share of pixels equal to the coverage (each pixel has its own threshold).
    std::vector<TextureCookMipLevel> chain(1);
    chain[0].Width = size;
    chain[0].Height = size;
    chain[0].Bytes.resize(size * size * kChannels);
    for (uint32 texel = 0; texel < size * size; ++texel)
    {
        chain[0].Bytes[texel * kChannels + 0] = LinearToSrgb8(level.LinearColor[texel].x);
        chain[0].Bytes[texel * kChannels + 1] = LinearToSrgb8(level.LinearColor[texel].y);
        chain[0].Bytes[texel * kChannels + 2] = LinearToSrgb8(level.LinearColor[texel].z);
        chain[0].Bytes[texel * kChannels + 3] = ToUnorm8(level.Coverage[texel]);
    }
    TextureCookSettings settings;
    settings.Compression = TextureCookCompression::BC7;
    settings.Usage = TextureCookUsage::Color;
    BuildTextureCookMipChain(chain, m_Layout.MipCount, false, true, settings);
    for (TextureCookMipLevel& mip : chain)
        frame.Map0.emplace_back(mip.Bytes.begin(), mip.Bytes.end());

    // 3c step 4: maps 1, 2 and 3 take the baker's chain.
    frame.Map1.push_back(EncodeMap1(level, axes));
    frame.Map2.push_back(EncodeMap2(level, axes));
    frame.Map3.push_back(EncodeMap3(level));
    for (uint32 mip = 1; mip < m_Layout.MipCount; ++mip)
    {
        level = Downsample(level);
        frame.Map1.push_back(EncodeMap1(level, axes));
        frame.Map2.push_back(EncodeMap2(level, axes));
        frame.Map3.push_back(EncodeMap3(level));
    }
}

bool FarFormFinish::Finish(TextureCookWorkers* workers, FarFormMaps& maps, Vector<uint32>& emptyFrames,
                           std::chrono::steady_clock::duration& encodeTime, std::string& error) const
{
    encodeTime = {};
    emptyFrames.clear();
    for (uint32 frame = 0; frame < m_Frames.size(); ++frame)
        if (m_Frames[frame].Empty)
            emptyFrames.push_back(frame);
    if (!IsComplete())
    {
        error = "the bake did not capture every frame";
        return false;
    }
    if (emptyFrames.size() == m_Frames.size())
    {
        error = "the model drew nothing in any frame: every material discarded every fragment, or no submesh drew";
        emptyFrames.clear();
        return false;
    }

    // A form whose materials let no light through stores no map 3.
    const bool transmits =
        std::any_of(m_Frames.begin(), m_Frames.end(), [](const FarFrameLevels& frame) { return frame.Transmits; });
    maps.Map0.assign(m_Layout.MipCount, {});
    maps.Map1.assign(m_Layout.MipCount, {});
    maps.Map2.assign(m_Layout.MipCount, {});
    maps.Map3.assign(transmits ? m_Layout.MipCount : 0u, {});
    for (uint32 mip = 0; mip < m_Layout.MipCount; ++mip)
    {
        const uint32 frameSide = m_Layout.FrameSize >> mip;
        const uint32 atlasSide = frameSide * m_Layout.FrameCount;
        Vector<uint8> map0(atlasSide * atlasSide * kChannels, 0);
        Vector<uint8> map1(atlasSide * atlasSide * kChannels, 0);
        Vector<uint8> map2(atlasSide * atlasSide * kChannels, 0);
        Vector<uint8> map3(atlasSide * atlasSide * kChannels, 0);
        for (uint32 row = 0; row < m_Layout.FrameCount; ++row)
            for (uint32 column = 0; column < m_Layout.FrameCount; ++column)
            {
                const FarFrameLevels& frame = m_Frames[row * m_Layout.FrameCount + column];
                if (frame.Empty)
                    continue;
                PlaceFrame(map0, atlasSide, column, row, frameSide, frame.Map0[mip]);
                PlaceFrame(map1, atlasSide, column, row, frameSide, frame.Map1[mip]);
                PlaceFrame(map2, atlasSide, column, row, frameSide, frame.Map2[mip]);
                PlaceFrame(map3, atlasSide, column, row, frameSide, frame.Map3[mip]);
            }
        bool encoded = false;
        {
            GE_CPU_PROFILE_SCOPE("FarBake.Finish.Encode");
            const std::chrono::steady_clock::time_point encodeStart = std::chrono::steady_clock::now();
            encoded = CompressLevel(map0, atlasSide, TextureCookOutput::BC7, workers, maps.Map0[mip], error) &&
                      CompressLevel(map1, atlasSide, TextureCookOutput::BC7, workers, maps.Map1[mip], error) &&
                      CompressLevel(map2, atlasSide, TextureCookOutput::BC5, workers, maps.Map2[mip], error) &&
                      (!transmits ||
                       CompressLevel(map3, atlasSide, TextureCookOutput::BC4, workers, maps.Map3[mip], error));
            encodeTime += std::chrono::steady_clock::now() - encodeStart;
        }
        if (!encoded)
        {
            error = std::format("block compression of level {} failed: {}", mip, error);
            return false;
        }
    }
    return true;
}

} // namespace GameEngine::Engine::Renderer
