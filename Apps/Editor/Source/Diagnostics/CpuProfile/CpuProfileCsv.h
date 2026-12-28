#pragma once

#include "Core/CpuProfiler.h"

#include <string>

namespace GameEngine::Editor
{

/// `reading` as CSV text (RFC 4180): a header row, then a row for each scope of each frame, the oldest frame first.
///
/// - `frame`, `frame_total_ms`: the frame's number and its time on the main thread, on each of its rows.
/// - `slow_frame`, `times_median`: the mark of the frame and its total divided by the median, with two decimals
///   (CpuProfileSlowFrames).
/// - `depth`: the scope's level in the call tree, 0 at the top. A parent's row comes before its child rows.
/// - `scope`, `thread`: the scope's name, and `main` or `worker`.
/// - `calls`, `total_ms`, `self_ms`: its calls, and its time with and without its child scopes.
///
/// A worker scope that is no ECS system has no place in the call tree: its `depth` and `self_ms` are empty.
/// The decimal separator is a point in every locale.
std::string WriteCpuProfileCsv(const Profiling::CpuProfiler::Reading& reading);

} // namespace GameEngine::Editor
