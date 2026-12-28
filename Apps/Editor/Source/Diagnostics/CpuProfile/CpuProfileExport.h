#pragma once

#include "Core/CpuProfiler.h"
#include "UI/UiPostHandle.h"

namespace GameEngine::Editor
{

/// Asks the user for a file in the system's save dialog and writes `reading` into it (WriteCpuProfileCsv). A cancel
/// does nothing. The write runs on the job system; a notice on `post`'s UI thread then names the saved file, or the
/// file that was not written and the reason. Take `reading` before this call: the dialog holds the frame open.
/// Main thread only.
void ExportCpuProfile(Profiling::CpuProfiler::Reading reading, UI::UiPostHandle post);

} // namespace GameEngine::Editor
