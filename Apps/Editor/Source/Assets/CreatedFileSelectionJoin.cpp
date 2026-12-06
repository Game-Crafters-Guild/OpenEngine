#include "Assets/CreatedFileSelectionJoin.h"

#include "Assets/AssetPathKey.h"

#include <system_error>
#include <utility>

namespace GameEngine::Editor
{
void CreatedFileSelectionJoin::BeginAction(NodeId newest)
{
    m_NewestBeforeAction = newest;
}

void CreatedFileSelectionJoin::EndAction()
{
    m_NewestBeforeAction.reset();
}

std::shared_ptr<void> CreatedFileSelectionJoin::HoldForReveal(const std::filesystem::path& file, NodeId newest)
{
    const bool recordedStep = m_NewestBeforeAction && newest != *m_NewestBeforeAction;
    const uint64_t token = ++m_NextToken;
    *m_Hold = Hold{AssetPathKey(file), recordedStep ? newest : 0, token};
    std::weak_ptr<std::optional<Hold>> weakHold = m_Hold;
    return std::shared_ptr<void>(nullptr, [weakHold = std::move(weakHold), token](void*) {
        const std::shared_ptr<std::optional<Hold>> hold = weakHold.lock();
        if (hold && hold->has_value() && (*hold)->Token == token)
            hold->reset();
    });
}

CreatedFileSelectionJoin::NodeId CreatedFileSelectionJoin::TakeJoin(std::span<const std::filesystem::path> selection)
{
    if (!m_Hold->has_value())
        return 0;
    const Hold hold = **m_Hold;
    m_Hold->reset();
    const bool selectsTheFile = selection.size() == 1 && AssetPathKey(selection.front()) == hold.FileKey;
    return selectsTheFile ? hold.Step : 0;
}

std::filesystem::path CreatedFileSelectionJoin::FileToListBeforeSelect(std::span<const std::filesystem::path> selection,
                                                                       bool listed,
                                                                       const std::filesystem::path& folderOnScreen)
{
    if (listed || selection.size() != 1)
        return {};
    const std::filesystem::path& file = selection.front();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec) || AssetPathKey(file.parent_path()) != AssetPathKey(folderOnScreen))
        return {};
    return file;
}
} // namespace GameEngine::Editor
