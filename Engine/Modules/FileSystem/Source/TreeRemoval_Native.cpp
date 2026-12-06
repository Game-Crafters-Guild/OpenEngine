#include "FileSystem/TreeRemoval.h"
#include "FileSystem/NoFileIoScope.h"

#include "FileSystem/FileSystem.h"
#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cassert>

namespace GameEngine::FileSystem
{

TreeRemoval::TreeRemoval(::JobSystem::WorkStealingThreadPool& jobSystem)
    : m_Channel(std::make_unique<::JobSystem::JobChannel>(
          jobSystem, ::JobSystem::JobChannelDesc{.Name = "Tree removals", .MaxRunning = 1}))
{
}

TreeRemoval::~TreeRemoval() = default;

void TreeRemoval::Remove(const std::filesystem::path& root)
{
    assert(!NoFileIoScope::IsOn() && "TreeRemoval::Remove removes a tree inside a NoFileIoScope mark");
    m_Channel->Enqueue(
        [root]()
        {
            std::error_code ec;
            std::filesystem::remove_all(ExtendedLengthPath(root), ec);
            if (ec)
                LOG_WARNING("FileSystem: failed to remove '{}': {}", PathToUtf8(root), ec.message());
            else
                LOG_INFO("FileSystem: removed '{}'", PathToUtf8(root));
        });
}

} // namespace GameEngine::FileSystem
