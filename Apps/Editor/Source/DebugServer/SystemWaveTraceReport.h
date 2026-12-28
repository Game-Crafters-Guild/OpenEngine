#pragma once

#include "ECS/SystemWaveTrace.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace GameEngine::Editor
{

// What the get_ecs_wave_trace reply describes besides the frames themselves.
struct SystemWaveTraceContext
{
    bool Enabled = false;
    std::uint64_t FramesRecorded = 0;
    // System names by SystemManager slot; a slot past the end reads as "<slot N>".
    std::span<const std::string> SystemNames;
    // How many of the newest frames to describe one by one.
    std::size_t DetailFrames = 0;
    // What each frame of the ring holds, and whether the ring's byte budget cut it.
    ECS::SystemWaveTrace::FrameCapacity FrameCapacity;
    bool CutToBudget = false;
};

// The get_ecs_wave_trace reply for recorded frames (oldest first): a summary over every frame
// (the ECS part of the frame, the frame period, the caller's join wait and inline work, forks,
// and where the frame's job publishes came from), one row per plan wave (makespan, the gap
// before it, its join wait, its slowest forked body, the publish-to-start delay of its forks),
// one row per system (its update time and the threads it ran on; in a debug build also stampedChunks and
// falseStamps, the chunk columns it marked changed and those of them it left equal), and the newest frames in full.
// A debug build adds stampAudit: whether dropped waves or systems made the change-mark audit partial, and a note.
// ringBudget is there only when a frame since the ring was last cleared needed more than its byte budget: the budget,
// the waves and system updates that a frame keeps, and a note that the budget, not a fault, drops the rest.
// Times are milliseconds; distributions are {median, p95, max} over the frames that have them.
nlohmann::json BuildSystemWaveTraceReport(std::span<const ECS::SystemWaveTrace::Frame> frames,
                                          const SystemWaveTraceContext& context);

// The get_ecs_wave_trace request on `trace`. `enabled` true arms the trace and clears its ring, also
// when it is armed already; false disarms it; left out, the trace stays as it is. The reply covers
// the newest `window` frames and describes the newest `frames` of them one by one.
nlohmann::json RunSystemWaveTraceRequest(ECS::SystemWaveTrace& trace, const nlohmann::json& params,
                                         std::span<const std::string> systemNames);

} // namespace GameEngine::Editor
