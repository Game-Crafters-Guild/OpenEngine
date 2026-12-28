#include "Diagnostics/CpuProfile/CpuProfileCsv.h"

#include "Diagnostics/CpuProfile/CpuProfileSlowFrames.h"

#include <format>
#include <iterator>
#include <optional>
#include <string_view>

namespace GameEngine::Editor
{
namespace
{
using Profiling::CpuProfiler;

constexpr std::string_view kLineEnd = "\r\n";

// The name of a C++ template type holds commas, and a scope name can hold quotes.
void AppendField(std::string& text, std::string_view field)
{
    if (field.find_first_of(",\"\r\n") == std::string_view::npos)
    {
        text += field;
        return;
    }
    text += '"';
    for (const char character : field)
    {
        if (character == '"')
            text += '"';
        text += character;
    }
    text += '"';
}

void AppendFrame(std::string& text, const CpuProfiler::FrameHistoryEntry& frame, const CpuProfileSlowFrames& slowFrames)
{
    const std::optional<double> timesMedian = slowFrames.TimesMedian(frame);
    const std::string frameFields =
        std::format("{},{:.4f},{},{},", frame.number, frame.totalMs, slowFrames.MarkOf(frame),
                    timesMedian ? std::format("{:.2f}", *timesMedian) : std::string());
    for (const CpuProfiler::TreeRow& row : frame.rows)
    {
        text += frameFields;
        std::format_to(std::back_inserter(text), "{},", row.depth);
        AppendField(text, row.name);
        std::format_to(std::back_inserter(text), ",{},{},{:.4f},{:.4f}{}", row.onWorker ? "worker" : "main",
                       row.callCount, row.totalMs, row.selfMs, kLineEnd);
    }
    for (const CpuProfiler::WorkerScope& scope : frame.workerScopes)
    {
        text += frameFields;
        text += ',';
        AppendField(text, scope.name);
        std::format_to(std::back_inserter(text), ",worker,{},{:.4f},{}", scope.callCount, scope.totalMs, kLineEnd);
    }
}
} // namespace

std::string WriteCpuProfileCsv(const CpuProfiler::Reading& reading)
{
    const CpuProfileSlowFrames slowFrames(reading);
    std::string text = "frame,frame_total_ms,slow_frame,times_median,depth,scope,thread,calls,total_ms,self_ms";
    text += kLineEnd;
    if (reading.olderWorstFrame)
        AppendFrame(text, *reading.olderWorstFrame, slowFrames);
    for (const CpuProfiler::FrameHistoryEntry& frame : reading.frames)
        AppendFrame(text, frame, slowFrames);
    return text;
}

} // namespace GameEngine::Editor
