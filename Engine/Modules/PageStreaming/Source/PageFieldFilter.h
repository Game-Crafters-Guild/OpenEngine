#pragma once

#include "PageStreaming/PageStore/PageStoreFormat.h"

#include <algorithm>
#include <array>

namespace GameEngine::PageStreaming
{

/// The taps of a coarser sample: the finer samples 2i - 1, 2i and 2i + 1 along both axes,
/// edge-clamped, row-major.
inline constexpr uint32 kFilterTaps = 9u;
using FilterTaps = std::array<const uint8*, kFilterTaps>;

/// Makes one coarser sample of `filter` from its taps of `texelBytes` bytes each. For every filter
/// of a byte format; HeightTent filters float32 heights per row (HeightTentRow).
void FilterCoarserTexel(PageFieldFilter filter, const FilterTaps& taps, uint32 texelBytes, uint8* out);

/// The finer rows 2j - 1, 2j and 2j + 1 (edge-clamped) that coarser height row j reads.
using HeightTentRows = std::array<const float32*, 3>;

/// Makes coarser height row j with the HeightTent filter: sample i is the [1 2 1] / 4 tent per axis
/// over finer samples 2i - 1 to 2i + 1 of `rows`, edge-clamped to `finerWidth`.
void HeightTentRow(const HeightTentRows& rows, uint32 finerWidth, float32* out, uint32 width);

/// `index` clamped to a row of `count` samples: the edge sample stands in past either end.
inline uint32 ClampIndex(int64 index, uint32 count)
{
    return static_cast<uint32>(std::clamp<int64>(index, 0, static_cast<int64>(count) - 1));
}

} // namespace GameEngine::PageStreaming
