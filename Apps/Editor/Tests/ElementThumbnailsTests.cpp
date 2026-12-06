// ShowThumbnail and ShowImage put the thumbnail service's answer on an element: a picture is shown, a
// full-size source named at once as a stand-in is not, and an empty answer marks the element unavailable.
// A fake provider gives each answer; a device-free UIManager runs the posts.
#include "Editor/Assets/ElementThumbnails.h"

#include "Editor/Assets/EditorAssetActions.h"
#include "Thumbnails/AssetThumbnailHandler.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

// Answers each request as a test sets it: `Immediate` at once, and keeps the callback for the test.
class FakeThumbnailProvider final : public IThumbnailProvider
{
public:
    void SetAssetsRoot(const std::filesystem::path&) override {}
    void RegisterHandler(AssetType, std::unique_ptr<AssetThumbnailHandler>) override {}

    std::string GetOrRequest(const std::filesystem::path&, int, std::function<void(const std::string&)> onReady,
                             bool) override
    {
        Callbacks.push_back(std::move(onReady));
        return Immediate;
    }

    std::string Immediate;
    std::vector<std::function<void(const std::string&)>> Callbacks;
};

// A device-free UI with one element, and a real file the provider can name as the source.
class ElementThumbnailsTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        static std::atomic<int> s_Counter{0};
        m_Root = std::filesystem::temp_directory_path() /
                 ("ge-element-thumbnails-" + std::to_string(s_Counter.fetch_add(1)));
        std::filesystem::create_directories(m_Root);
        Source = m_Root / "capture.png";
        std::ofstream(Source) << "picture";
        m_Ui = std::make_unique<UIManager>(nullptr);
        auto root = std::make_unique<UIElement>();
        auto element = std::make_unique<UIElement>();
        Element = element.get();
        root->AddChild(std::move(element));
        m_Ui->SetRoot(std::move(root));
    }

    void TearDown() override
    {
        m_Ui.reset();
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    void RunPosts() { m_Ui->DrainDeferredActionsOnce(); }

    bool IsPending() const { return Element->HasClass(Editor::kThumbnailPendingClass); }

    FakeThumbnailProvider Provider;
    UIElement* Element = nullptr;
    std::filesystem::path Source;

private:
    std::filesystem::path m_Root;
    std::unique_ptr<UIManager> m_Ui;
};

} // namespace

// A picture that the callback brings is shown: the element leaves its pending state.
TEST_F(ElementThumbnailsTests, APictureThatTheCallbackBringsIsShown)
{
    Editor::ShowThumbnail(Provider, 0, *Element, Source, 64);
    EXPECT_TRUE(IsPending()) << "the element waits for the answer";
    ASSERT_EQ(Provider.Callbacks.size(), 1u);
    Provider.Callbacks[0]((Source.parent_path() / "copy.png").generic_string());
    RunPosts();
    EXPECT_FALSE(IsPending());
}

// The source that the service names at once is its full-size stand-in while a downscaled copy is made:
// it is not shown, and the element waits for the callback.
TEST_F(ElementThumbnailsTests, TheSourceNamedAtOnceIsNotShown)
{
    Provider.Immediate = Source.generic_string();
    Editor::ShowThumbnail(Provider, 0, *Element, Source, 64);
    RunPosts();
    EXPECT_TRUE(IsPending()) << "a full-size source was bound as the thumbnail";
}

// An empty answer is the service's word that no picture comes (IThumbnailProvider::GetOrRequest): the
// element leaves its pending state and is marked unavailable, as ShowImage marks it.
TEST_F(ElementThumbnailsTests, AnEmptyAnswerMarksTheElementUnavailable)
{
    Editor::ShowThumbnail(Provider, 0, *Element, Source, 64);
    ASSERT_EQ(Provider.Callbacks.size(), 1u);
    Provider.Callbacks[0](std::string());
    RunPosts();
    EXPECT_FALSE(IsPending()) << "the element waits forever";
    EXPECT_TRUE(Element->HasClass(Editor::kThumbnailUnavailableClass));
}

// The fake provider answers an inline image empty at once (IThumbnailProvider's default): ShowImage marks
// the element unavailable.
TEST_F(ElementThumbnailsTests, AnEmptyInlineImageAnswerMarksTheElementUnavailable)
{
    Editor::ShowImage(Provider, *Element, Source);
    RunPosts();
    EXPECT_FALSE(IsPending()) << "the element waits forever";
    EXPECT_TRUE(Element->HasClass(Editor::kThumbnailUnavailableClass));
}

// A picture other than the source that the service has at once (its cached copy) is shown at once.
TEST_F(ElementThumbnailsTests, ACachedCopyNamedAtOnceIsShown)
{
    Provider.Immediate = (Source.parent_path() / "copy.png").generic_string();
    Editor::ShowThumbnail(Provider, 0, *Element, Source, 64);
    EXPECT_FALSE(IsPending());
}

// An empty answer clears any inline thumbnail override already on the element so
// the CSS unavailable icon shows through.
TEST_F(ElementThumbnailsTests, AnEmptyAnswerClearsAPreviousThumbnailOverride)
{
    Editor::ApplyThumbnailImage(*Element, (Source.parent_path() / "old.png").generic_string());
    ASSERT_TRUE(Element->Style().Get(Style::BackgroundImage).has_value());

    Editor::ShowThumbnail(Provider, 0, *Element, Source, 64);
    ASSERT_EQ(Provider.Callbacks.size(), 1u);
    Provider.Callbacks[0](std::string());
    RunPosts();

    EXPECT_FALSE(IsPending());
    EXPECT_TRUE(Element->HasClass(Editor::kThumbnailUnavailableClass));
    EXPECT_FALSE(Element->Style().Get(Style::BackgroundImage).has_value());
}
