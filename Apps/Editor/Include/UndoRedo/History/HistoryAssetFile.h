#pragma once

#include "UndoRedo/History/HistorySnapshotTarget.h"

#include <string>

namespace GameEngine
{
class Asset;
class AssetManager;
} // namespace GameEngine

namespace GameEngine::Editor
{
/// What the step of an Inspector adds to the write of its asset's file. Each function is optional, and none captures,
/// because a step outlives the Inspector.
struct AssetFileStep
{
    using Snapshot = HistorySnapshotTarget::Snapshot;

    /// Brings the asset, and what the renderer keeps of it, to the text that the file has now. Asset::Reload when null.
    void (*Reload)(Asset& asset) = nullptr;
    /// After an undo or a redo, when the asset is loaded: shows its new values.
    void (*ShowReplay)(Asset& asset) = nullptr;
    /// The values that the step changes, for its row in the Undo History.
    std::string (*Describe)(const Asset& asset, const Snapshot& before, const Snapshot& after) = nullptr;
    /// The title of that row. `rowTitle` is RowTitle.
    std::string (*Title)(const Asset& asset, const std::string& rowTitle, const Snapshot& before,
                         const Snapshot& after) = nullptr;
    std::string RowTitle;
};

/// The undo target of an edit that writes the source file of `asset`: a step puts the whole file back, byte for byte,
/// and the loaded asset reads it. A step finds the file where the user moved it, and the asset that is loaded from it
/// then. It is refused when the file changed since or is gone (FindWhatStopsAFileReplay). End the edit with
/// InteractiveEdit::CommitSave. Main thread only.
HistorySnapshotTarget MakeAssetFileTarget(Asset& asset, AssetManager* assets, AssetFileStep step = {});
} // namespace GameEngine::Editor
