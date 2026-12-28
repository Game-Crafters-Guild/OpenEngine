#include "Editor/Application/MainWindowTitleScene.h"

namespace GameEngine::Editor
{
namespace
{
// The native strings, so that the compare asks for no memory on every standard library.
bool SamePath(const std::optional<std::filesystem::path>& a, const std::optional<std::filesystem::path>& b)
{
    if (a.has_value() != b.has_value())
        return false;
    return !a.has_value() || a->native() == b->native();
}
} // namespace

bool MainWindowTitleScene::Update(const std::optional<std::filesystem::path>& scenePath,
                                  const std::optional<std::string>& givenName)
{
    if (SamePath(scenePath, m_ScenePath) && givenName == m_GivenName)
        return false;
    m_ScenePath = scenePath;
    m_GivenName = givenName;
    return true;
}
} // namespace GameEngine::Editor
