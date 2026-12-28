#include "Platform/Trash.h"

namespace GameEngine::Platform
{

std::vector<TrashResult> MoveToTrash(std::span<const std::filesystem::path> paths)
{
    return std::vector<TrashResult>(paths.size(), TrashResult::NoTrash);
}

} // namespace GameEngine::Platform
