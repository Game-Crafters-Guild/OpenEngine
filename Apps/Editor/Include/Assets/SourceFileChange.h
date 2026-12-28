#pragma once

#include "AssetCore/AssetFileContent.h"
#include "Types/Types.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>

namespace GameEngine::Editor
{

/// What a step that also does something else did to an asset's file, such as a rename that changes a name in the file.
/// Its undo gives the file its bytes back, because an older step of the file expects the bytes that it left there
/// (HistoryReplayScope::Ask).
class SourceFileChange
{
  public:
    /// Runs `write`, which changes `file`, and keeps what the file held before it. A redo records again. Returns what
    /// `write` gave.
    bool Record(const std::filesystem::path& file, const std::function<bool()>& write);
    /// Puts the content of before the write back. False when the file holds something else than the write left, or when
    /// no write is recorded: the caller then takes back only its own values.
    [[nodiscard]] bool Undo(const std::filesystem::path& file) const;
    /// For IEditorCommand::EstimateMemoryBytes of the step.
    std::size_t MemoryBytes() const { return m_Before.size(); }

  private:
    String m_Before;
    std::optional<AssetFileContent> m_Left; // what the write left in the file; empty when no write is recorded
};

} // namespace GameEngine::Editor
