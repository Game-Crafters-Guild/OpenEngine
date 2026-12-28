// The Scene View notice for test targets that compile an editor source that shows one but not the Scene View overlay.
// It records the text and the count of the notices (SceneViewNoticeRecorder.h); the other recorder functions are not
// defined here, and a standing notice is not recorded.

#include "SceneView/SceneViewNoticeOverlay.h"
#include "SceneViewNoticeRecorder.h"

#include <utility>

namespace GameEngine::Editor
{
std::string& TestStubs::LastSceneViewNotice()
{
    static std::string s_Text;
    return s_Text;
}

std::size_t& TestStubs::SceneViewNoticeCount()
{
    static std::size_t s_Count = 0;
    return s_Count;
}

void ShowSceneViewNotice(std::string text)
{
    TestStubs::LastSceneViewNotice() = std::move(text);
    ++TestStubs::SceneViewNoticeCount();
}

void ShowSceneViewNoticeOrDialog(std::string /*title*/, std::string text, SceneViewNoticeAction /*action*/)
{
    ShowSceneViewNotice(std::move(text));
}

void ShowSceneViewStandingNotice(SceneViewStandingNoticeKind /*kind*/, std::string /*text*/,
                                 SceneViewNoticeAction /*first*/, SceneViewNoticeAction /*second*/,
                                 std::string /*dialogTitle*/)
{
}

void ClearSceneViewStandingNotice(SceneViewStandingNoticeKind /*kind*/) {}
} // namespace GameEngine::Editor
