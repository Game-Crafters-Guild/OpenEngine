#pragma once

#include <optional>

namespace GameEngine::FileSystem
{
class FileReadQueue;
}

namespace GameEngine::Editor::MaterialRows
{

/// Test hook: the material file reads go to `queue` in place of the engine's file read queue. A null `queue`
/// stands for an engine with no queue; std::nullopt gives the reads back to the engine's queue. Editor thread only.
void SetFileReadQueueForTests(std::optional<FileSystem::FileReadQueue*> queue);

} // namespace GameEngine::Editor::MaterialRows
