#pragma once

#include "PlayMode/PlayModeEntryGate.h"

namespace GameEngine::EditorTesting
{

/// Configurable script build state for PlayModeEntryGate probes in editor tests.
struct FakeScriptBuild
{
    Editor::ScriptBuildSnapshot Snapshot;

    /// Returns a probe reading Snapshot; callers keep this object alive while the probe is bound.
    Editor::PlayModeEntryGate::BuildProbe Probe()
    {
        return [this]() { return Snapshot; };
    }
};

} // namespace GameEngine::EditorTesting
