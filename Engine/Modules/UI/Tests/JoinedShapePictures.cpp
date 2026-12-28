// The pictures of joined shapes that the documentation and a picture review read, rendered by the UI
// shader over a striped backdrop, and the hover tooltip over a dark and a light ground. Disabled: run them
// on request into a folder of your choice, as
//   GE_JOINED_PICTURES_DIR=<folder> UIControlTests --gtest_also_run_disabled_tests
//       --gtest_filter=JoinedShapePictures.*
// The documentation pictures go to docs/ui/img/ unchanged.

#include "JoinedShapePaint.h"

#include "Image/Encode.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::UITesting::IsolatedUIFixture;
using GameEngine::UITesting::kReadbackH;
using GameEngine::UITesting::kReadbackW;
using namespace GameEngine;
using namespace GameEngine::JoinedShapeTesting;

namespace
{

// The backdrop of every picture: diagonal stripes in two colors, so a fill painted twice, a gap or a
// line at a joint shows against them. Each stripe is one rotated element.
std::string StripedBackdropXml()
{
    std::string xml;
    for (int stripe = 0; stripe < 30; ++stripe)
        xml += "<uielement class=\"stripe stripe-" + std::to_string(stripe) + "\"/>";
    return xml;
}

std::string StripedBackdropCss()
{
    std::string css = "#root { width: 800px; height: 600px; background-color: #5b86c4; }\n"
                      ".stripe { position: absolute; top: -300px; width: 18px; height: 1400px; "
                      "background-color: #b9c38f; transform: rotate(35deg); }\n";
    for (int stripe = 0; stripe < 30; ++stripe)
        css += ".stripe-" + std::to_string(stripe) + " { left: " + std::to_string(stripe * 44 - 300) + "px; }\n";
    css += ".card-paint { background-color: rgba(13, 15, 19, 0.64); border: 2px solid rgba(255, 255, 255, 0.13); "
           "box-shadow: 0px 4px 10px rgba(0, 0, 0, 0.45); }\n";
    return css;
}

struct Picture
{
    const char* File;
    // The shape's markup, inside the root after the backdrop; the element with id "shape" frames the crop.
    const char* Xml;
    const char* Css;
    // The part of the frame that the crop keeps, as fractions of its width and height: left, top, right, bottom.
    float CropLeft = 0.0f;
    float CropTop = 0.0f;
    float CropRight = 1.0f;
    float CropBottom = 1.0f;
};

// The rectangle, in device px, of the element with id "shape" and every descendant, cut to the picture's crop
// box and grown by a margin.
void CropRect(const IsolatedUIFixture& fixture, float scale, const Picture& picture, uint32_t& x0, uint32_t& y0,
              uint32_t& w, uint32_t& h)
{
    constexpr float kMarginPx = 20.0f;
    const UIElement* shape = fixture.Element("shape");
    float left = shape->GetLayoutX();
    float top = shape->GetLayoutY();
    float right = left + shape->GetLayoutWidth();
    float bottom = top + shape->GetLayoutHeight();
    std::vector<const UIElement*> open{shape};
    while (!open.empty())
    {
        const UIElement* element = open.back();
        open.pop_back();
        left = std::min(left, element->GetLayoutX());
        top = std::min(top, element->GetLayoutY());
        right = std::max(right, element->GetLayoutX() + element->GetLayoutWidth());
        bottom = std::max(bottom, element->GetLayoutY() + element->GetLayoutHeight());
        for (const auto& child : element->GetChildren())
            open.push_back(child.get());
    }
    const float frameW = right - left;
    const float frameH = bottom - top;
    right = left + frameW * picture.CropRight;
    left += frameW * picture.CropLeft;
    bottom = top + frameH * picture.CropBottom;
    top += frameH * picture.CropTop;
    const float x = std::max(0.0f, std::floor((left - kMarginPx) * scale));
    const float y = std::max(0.0f, std::floor((top - kMarginPx) * scale));
    x0 = static_cast<uint32_t>(x);
    y0 = static_cast<uint32_t>(y);
    w = static_cast<uint32_t>(std::min(static_cast<float>(kReadbackW), std::ceil((right + kMarginPx) * scale)) - x);
    h = static_cast<uint32_t>(std::min(static_cast<float>(kReadbackH), std::ceil((bottom + kMarginPx) * scale)) - y);
}

// Renders `picture` at `scale` and writes its crop as a PNG named `file` into `folder`.
void WritePicture(const Picture& picture, float scale, const std::filesystem::path& folder, const std::string& file)
{
    SCOPED_TRACE(file);
    const std::string xml = "<uielement id=\"root\">" + StripedBackdropXml() + picture.Xml + "</uielement>";
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(scale, xml, StripedBackdropCss() + picture.Css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    for (int frame = 0; frame < 3; ++frame)
        fixture.StepFrame();
    const std::vector<uint8_t> pixels = Render(fixture);
    ASSERT_FALSE(pixels.empty());
    uint32_t x0 = 0;
    uint32_t y0 = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    CropRect(fixture, scale, picture, x0, y0, w, h);
    std::vector<uint8_t> crop(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        std::memcpy(&crop[static_cast<size_t>(y) * w * 4], &pixels[(static_cast<size_t>(y0 + y) * kReadbackW + x0) * 4],
                    static_cast<size_t>(w) * 4);
    for (size_t alpha = 3; alpha < crop.size(); alpha += 4)
        crop[alpha] = 255;
    EXPECT_TRUE(Image::WritePngFile(folder / file, crop, w, h));
}

// The folder that GE_JOINED_PICTURES_DIR names; empty when it is not set.
std::filesystem::path PicturesFolder()
{
    const char* folder = std::getenv("GE_JOINED_PICTURES_DIR");
    return folder ? std::filesystem::path(folder) : std::filesystem::path{};
}

} // namespace

// The seven cases of docs/ui/joined-shapes.mdx and the speech bubble at its top, at 150 percent.
TEST(JoinedShapePictures, DISABLED_WritesTheDocumentationPictures)
{
    const std::filesystem::path folder = PicturesFolder();
    if (folder.empty())
        GTEST_SKIP() << "GE_JOINED_PICTURES_DIR is not set";
    const Picture kPictures[] = {
        {"joined-shapes-speech-bubble.png",
         R"(<uielement id="shape" class="bubble card-paint"><uielement class="bubble-tail"/><label text="Over here!"/></uielement>)",
         ".bubble { position: absolute; left: 150px; top: 60px; width: 200px; border-radius: 14px; padding: 12px 16px; }\n"
         ".bubble-tail { position: absolute; left: 74px; bottom: -40px; width: 48px; height: 40px; shape-join: add; "
         "shape-part: polygon(0 0, 100% 0, 50% 100%); }\nlabel { color: #f2efe6; font-size: 16px; }\n"},
        {"joined-shapes-bubble-tail.png",
         R"(<uielement id="shape" class="bubble card-paint"><uielement class="bubble-tail"/><label text="Over here!"/></uielement>)",
         ".bubble { position: absolute; left: 150px; top: 60px; width: 200px; border-radius: 14px; padding: 12px 16px; }\n"
         ".bubble-tail { position: absolute; left: 6px; bottom: -46px; width: 84px; height: 44px; shape-join: add; "
         "shape-part: polygon(31% 0, 100% 0, 0 100%); }\nlabel { color: #f2efe6; font-size: 16px; }\n"},
        {"joined-shapes-tab.png",
         R"(<uielement id="shape" class="tab-view card-paint"><uielement class="tab-strip"><uielement class="tab"><label text="Lighting"/></uielement><uielement class="tab tab-selected"><label text="Audio"/></uielement></uielement><uielement class="tab-page"/></uielement>)",
         ".tab-view { position: absolute; left: 120px; top: 40px; width: 280px; height: 220px; display: flex; "
         "flex-direction: column; shape-group: parts; }\n"
         ".tab-strip { display: flex; flex-direction: row; }\n"
         ".tab { padding: 6px 14px; border-radius: 8px 8px 0px 0px; background-color: rgba(13, 15, 19, 0.4); }\n"
         ".tab-page { flex-grow: 1; border-radius: 8px; shape-join: add; }\n"
         ".tab-selected { border-radius: 8px 8px 0px 0px; shape-join: add round 12px; }\n"
         "label { color: #f2efe6; font-size: 16px; }\n"},
        {"joined-shapes-notched-card.png",
         R"(<uielement id="shape" class="ticket card-paint"><uielement class="ticket-punch ticket-punch-top"/><uielement class="ticket-punch ticket-punch-left"/><uielement class="ticket-punch ticket-punch-right"/></uielement>)",
         ".ticket { position: absolute; left: 130px; top: 60px; width: 260px; height: 150px; border-radius: 12px; }\n"
         ".ticket-punch { position: absolute; width: 32px; height: 32px; border-radius: 50%; shape-join: subtract; }\n"
         ".ticket-punch-top { top: -18px; left: 112px; }\n.ticket-punch-left { left: -18px; top: 57px; }\n"
         ".ticket-punch-right { right: -18px; top: 57px; }\n"},
        {"joined-shapes-badge.png",
         R"(<uielement id="shape" class="inbox-button card-paint"><label text="Inbox"/><label class="inbox-count" text="12"/></uielement>)",
         ".inbox-button { position: absolute; left: 180px; top: 90px; padding: 10px 18px; border-radius: 12px; }\n"
         ".inbox-count { position: absolute; top: -12px; right: -36px; padding: 4px 12px; border-radius: 17px; "
         "shape-join: add round 12px; }\nlabel { color: #f2efe6; font-size: 16px; }\n"},
        {"joined-shapes-radial-segment.png",
         R"(<uielement id="shape" class="radial-item card-paint"><uielement class="radial-hole"/><uielement class="radial-wedge"/></uielement>)",
         ".radial-item { position: absolute; left: 140px; top: 60px; width: 240px; height: 240px; border-radius: 50%; }\n"
         ".radial-hole { position: absolute; left: 60px; top: 60px; width: 116px; height: 116px; border-radius: 50%; "
         "shape-join: subtract; }\n"
         ".radial-wedge { position: absolute; left: -2px; top: -2px; width: 240px; height: 240px; "
         "shape-join: intersect; shape-part: polygon(50% 50%, -12% -58%, 112% -58%); }\n",
         0.18f, 0.0f, 0.82f, 0.45f},
        {"joined-shapes-two-arrows.png",
         R"(<uielement id="shape" class="link-tip card-paint"><PopoverArrow class="link-tip-from" side="up"/><PopoverArrow class="link-tip-to" side="down"/><label text="Linked to Door 3"/></uielement>)",
         ".link-tip { position: absolute; left: 150px; top: 80px; padding: 12px 18px; border-radius: 10px; }\n"
         ".link-tip-from { position: absolute; top: -18px; left: 42px; width: 32px; height: 16px; }\n"
         ".link-tip-to { position: absolute; bottom: -18px; right: 42px; width: 32px; height: 16px; }\n"
         "label { color: #f2efe6; font-size: 16px; }\n"},
        {"joined-shapes-panel-header.png",
         R"(<uielement id="shape" class="window card-paint"><label class="window-title" text="Inventory"/><uielement class="window-body"/></uielement>)",
         ".window { position: absolute; left: 130px; top: 40px; width: 260px; height: 220px; display: flex; "
         "flex-direction: column; shape-group: parts; align-items: center; }\n"
         ".window-title { padding: 8px 24px; border-radius: 12px 12px 0px 0px; shape-join: add round 16px; "
         "color: #f2efe6; font-size: 16px; }\n"
         ".window-body { align-self: stretch; flex-grow: 1; border-radius: 10px; shape-join: add; }\n"},
    };
    for (const Picture& picture : kPictures)
        WritePicture(picture, 1.5f, folder, picture.File);
}

// The review sheets: the game card with an arrow on each edge and one beside a rounded corner; a card
// with four side colors and two widths, an arrow on each side and a tail across a corner; a part moved,
// scaled and rotated; a dashed group with a part; a translucent join; joints at fractional device pixels.
// At 100, 125 and 150 percent.
TEST(JoinedShapePictures, DISABLED_WritesTheReviewSheets)
{
    const std::filesystem::path folder = PicturesFolder();
    if (folder.empty())
        GTEST_SKIP() << "GE_JOINED_PICTURES_DIR is not set";
    const Picture kSheets[] = {
        {"sheet-hud-card",
         R"(<uielement id="shape" class="hud"><PopoverArrow class="hud-up" side="up"/><PopoverArrow class="hud-down" side="down"/><PopoverArrow class="hud-left" side="left"/><PopoverArrow class="hud-right" side="right"/><PopoverArrow class="hud-corner" side="up"/></uielement>)",
         ".hud { position: absolute; left: 120px; top: 80px; width: 240px; height: 120px; border-radius: 12px; "
         "background-color: rgba(13, 15, 19, 0.64); border: 2px solid rgba(255, 255, 255, 0.13); }\n"
         ".hud-up { position: absolute; left: 100px; top: -14px; width: 24px; height: 12px; }\n"
         ".hud-down { position: absolute; left: 60px; bottom: -14px; width: 24px; height: 12px; }\n"
         ".hud-left { position: absolute; left: -14px; top: 40px; width: 12px; height: 24px; }\n"
         ".hud-right { position: absolute; right: -14px; top: 60px; width: 12px; height: 24px; }\n"
         ".hud-corner { position: absolute; left: 10px; top: -14px; width: 24px; height: 12px; }\n"},
        {"sheet-side-colors",
         R"(<uielement id="shape" class="sides"><PopoverArrow class="sides-up" side="up"/><PopoverArrow class="sides-down" side="down"/><PopoverArrow class="sides-left" side="left"/><PopoverArrow class="sides-right" side="right"/><uielement class="sides-tail"/></uielement>)",
         ".sides { position: absolute; left: 120px; top: 80px; width: 240px; height: 140px; border-radius: 10px; "
         "background-color: rgba(13, 15, 19, 0.64); border-style: solid; border-width: 2px 4px; "
         "border-color: #e05050 #50c050 #5080e0 #e0c040; }\n"
         ".sides-up { position: absolute; left: 100px; top: -26px; width: 28px; height: 24px; }\n"
         ".sides-down { position: absolute; left: 60px; bottom: -26px; width: 28px; height: 24px; }\n"
         ".sides-left { position: absolute; left: -28px; top: 40px; width: 24px; height: 28px; }\n"
         ".sides-right { position: absolute; right: -28px; top: 60px; width: 24px; height: 28px; }\n"
         ".sides-tail { position: absolute; right: -30px; bottom: -30px; width: 40px; height: 40px; shape-join: add; "
         "shape-part: polygon(0 0, 100% 100%, 0 70%); }\n"},
        {"sheet-transformed-parts",
         R"(<uielement id="shape" class="card card-paint"><uielement class="moved"/><uielement class="scaled"/><uielement class="rotated"/></uielement>)",
         ".card { position: absolute; left: 120px; top: 80px; width: 260px; height: 120px; border-radius: 12px; }\n"
         ".moved { position: absolute; left: 20px; top: 100px; width: 30px; height: 30px; border-radius: 6px; "
         "shape-join: add; transform: translate(10px, 6px); }\n"
         ".scaled { position: absolute; left: 110px; top: 100px; width: 30px; height: 30px; border-radius: 6px; "
         "shape-join: add; transform: scale(1.5); }\n"
         ".rotated { position: absolute; left: 200px; top: 100px; width: 30px; height: 30px; border-radius: 6px; "
         "shape-join: add; transform: rotate(30deg); }\n"},
        {"sheet-dashed-group",
         R"(<uielement id="shape" class="dashed"><uielement class="dashed-tail"/></uielement>)",
         ".dashed { position: absolute; left: 140px; top: 80px; width: 220px; height: 110px; border-radius: 12px; "
         "background-color: rgba(13, 15, 19, 0.64); border: 2px dashed rgba(255, 255, 255, 0.6); }\n"
         ".dashed-tail { position: absolute; left: 80px; bottom: -42px; width: 44px; height: 40px; shape-join: add; "
         "shape-part: polygon(0 0, 100% 0, 50% 100%); }\n"},
        {"sheet-translucent-join",
         R"(<uielement id="shape" class="bubble card-paint"><uielement class="bubble-tail"/></uielement>)",
         ".bubble { position: absolute; left: 150px; top: 80px; width: 220px; height: 100px; border-radius: 14px; }\n"
         ".bubble-tail { position: absolute; left: 84px; bottom: -42px; width: 52px; height: 40px; shape-join: add; "
         "shape-part: polygon(0 0, 100% 0, 50% 100%); }\n"},
        // Joints at fractional device pixels: two boxes that meet at x 122.5, a 25 px tall tab on its page,
        // and an arrow under a card 100.4 px tall.
        {"sheet-joint-two-boxes",
         R"(<uielement id="shape" class="pair card-paint"><uielement class="pair-a"/><uielement class="pair-b"/></uielement>)",
         ".pair { position: absolute; left: 40px; top: 60px; width: 200px; height: 120px; shape-group: parts; }\n"
         ".pair-a { position: absolute; left: 0px; top: 0px; width: 80.5px; height: 120px; shape-join: add; }\n"
         ".pair-b { position: absolute; left: 80.5px; top: 0px; width: 120px; height: 120px; shape-join: add; }\n"},
        {"sheet-joint-tab",
         R"(<uielement id="shape" class="view card-paint"><uielement class="strip"><uielement class="tab"/><uielement class="tab tab-on"/></uielement><uielement class="page"/></uielement>)",
         ".view { position: absolute; left: 40px; top: 40px; width: 280px; height: 160px; flex-direction: column; "
         "shape-group: parts; }\n.strip { flex-direction: row; }\n.tab { width: 60px; height: 25px; }\n"
         ".tab-on { border-radius: 8px 8px 0px 0px; shape-join: add round 12px; }\n"
         ".page { flex-grow: 1; border-radius: 8px; shape-join: add; }\n"},
        {"sheet-joint-bottom-arrow",
         R"(<uielement id="shape" class="card card-paint"><PopoverArrow class="card-down" side="down"/></uielement>)",
         ".card { position: absolute; left: 40px; top: 40px; width: 200px; height: 100.4px; border-radius: 10px; }\n"
         ".card-down { position: absolute; left: 88px; bottom: -14px; width: 20px; height: 12px; }\n"},
    };
    for (const Picture& sheet : kSheets)
    {
        for (const int percent : {100, 125, 150})
            WritePicture(sheet, static_cast<float>(percent) / 100.0f, folder,
                         std::string(sheet.File) + "-" + std::to_string(percent) + ".png");
    }
}

// Two review sheets that read the edges of a part's ring: a card with an opaque 2 px border and a part
// skewed by skewX(30deg), one mirrored by scaleX(-1) and one stretched by scale(2, 1), at 100 and 150
// percent; and the two boxes that meet at x 122.5 over a flat light ground with a strong shadow, at 100
// and 200 percent.
TEST(JoinedShapePictures, DISABLED_WritesTheRingAndShadowSheets)
{
    const std::filesystem::path folder = PicturesFolder();
    if (folder.empty())
        GTEST_SKIP() << "GE_JOINED_PICTURES_DIR is not set";
    const Picture kSkewMirror{
        "sheet-skew-mirror",
        R"(<uielement id="shape" class="opaque"><uielement class="skewed"/><uielement class="mirrored"/><uielement class="stretched"/></uielement>)",
        ".opaque { position: absolute; left: 100px; top: 60px; width: 300px; height: 110px; border-radius: 10px; "
        "background-color: #26303c; border: 2px solid #e8e4d8; }\n"
        ".skewed { position: absolute; left: 30px; top: 106px; width: 40px; height: 40px; shape-join: add; "
        "transform: skewX(30deg); }\n"
        ".mirrored { position: absolute; left: 130px; top: 106px; width: 44px; height: 40px; shape-join: add; "
        "shape-part: polygon(0 0, 100% 0, 0 100%); transform: scaleX(-1); }\n"
        ".stretched { position: absolute; left: 225px; top: 106px; width: 20px; height: 30px; shape-join: add; "
        "transform: scale(2, 1); }\n"};
    for (const int percent : {100, 150})
        WritePicture(kSkewMirror, static_cast<float>(percent) / 100.0f, folder,
                     std::string(kSkewMirror.File) + "-" + std::to_string(percent) + ".png");

    const Picture kShadowedPair{
        "sheet-joint-two-boxes-light-shadow",
        R"(<uielement id="shape" class="pair"><uielement class="pair-a"/><uielement class="pair-b"/></uielement>)",
        "#root { background-color: #e8e4d8; }\n.stripe { display: none; }\n"
        ".pair { position: absolute; left: 40px; top: 60px; width: 200px; height: 120px; shape-group: parts; "
        "background-color: rgba(13, 15, 19, 0.64); border: 2px solid rgba(255, 255, 255, 0.13); "
        "box-shadow: 0px 6px 12px rgba(0, 0, 0, 0.85); }\n"
        ".pair-a { position: absolute; left: 0px; top: 0px; width: 80.5px; height: 120px; shape-join: add; }\n"
        ".pair-b { position: absolute; left: 80.5px; top: 0px; width: 120px; height: 120px; shape-join: add; }\n"};
    for (const int percent : {100, 200})
        WritePicture(kShadowedPair, static_cast<float>(percent) / 100.0f, folder,
                     std::string(kShadowedPair.File) + "-" + std::to_string(percent) + ".png");
}

// The hover tooltip with its arrow, as the engine paints it at 125 percent over a dark and over a light
// ground: the first three frames from the frame it first shows, each written as a PNG.
TEST(JoinedShapePictures, DISABLED_WritesTheTooltipPictures)
{
    const std::filesystem::path folder = PicturesFolder();
    if (folder.empty())
        GTEST_SKIP() << "GE_JOINED_PICTURES_DIR is not set";
    constexpr float kScale = 1.25f;
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="source"/></uielement>)";
    struct Ground
    {
        const char* Name;
        const char* Color;
    };
    for (const Ground ground : {Ground{"dark", "#1b1d22"}, Ground{"light", "#e8e4d8"}})
    {
        SCOPED_TRACE(ground.Name);
        const std::string css = std::string("#root { width: 500px; height: 360px; background-color: ") + ground.Color +
                                "; }\n#source { position: absolute; left: 200px; top: 120px; width: 60px; height: 28px; "
                                "background-color: #4a5060; }\n";
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(kScale, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        UIElement* source = fixture.Element("source");
        source->SetTooltip("Scene View camera settings");
        source->SetTooltipPlacement(UIElement::TooltipPlacement::Below);
        fixture.Manager().OnMouseMove(source->GetLayoutX() + 10.0f, source->GetLayoutY() + 10.0f);
        int shown = 0;
        for (int frame = 0; frame < 60 && shown < 3; ++frame)
        {
            fixture.PumpSeconds(0.05f);
            const UIElement* bubble = fixture.Element("ui-tooltip");
            if (!bubble || bubble->GetLayoutX() < 0.0f || bubble->GetLayoutWidth() <= 0.0f)
                continue;
            ++shown;
            const std::vector<uint8_t> pixels = Render(fixture);
            ASSERT_FALSE(pixels.empty());
            constexpr float kMarginPx = 24.0f;
            const float left = std::min(source->GetLayoutX(), bubble->GetLayoutX()) - kMarginPx;
            const float top = source->GetLayoutY() - kMarginPx;
            const float right = std::max(source->GetLayoutX() + source->GetLayoutWidth(),
                                         bubble->GetLayoutX() + bubble->GetLayoutWidth()) + kMarginPx;
            const float bottom = bubble->GetLayoutY() + bubble->GetLayoutHeight() + kMarginPx;
            const uint32_t x0 = static_cast<uint32_t>(std::max(0.0f, std::floor(left * kScale)));
            const uint32_t y0 = static_cast<uint32_t>(std::max(0.0f, std::floor(top * kScale)));
            const uint32_t w = static_cast<uint32_t>(std::ceil(right * kScale)) - x0;
            const uint32_t h = static_cast<uint32_t>(std::ceil(bottom * kScale)) - y0;
            std::vector<uint8_t> crop(static_cast<size_t>(w) * h * 4);
            for (uint32_t y = 0; y < h; ++y)
                std::memcpy(&crop[static_cast<size_t>(y) * w * 4],
                            &pixels[(static_cast<size_t>(y0 + y) * kReadbackW + x0) * 4], static_cast<size_t>(w) * 4);
            for (size_t alpha = 3; alpha < crop.size(); alpha += 4)
                crop[alpha] = 255;
            const std::string file =
                std::string("tooltip-") + ground.Name + "-125-frame" + std::to_string(shown) + ".png";
            EXPECT_TRUE(Image::WritePngFile(folder / file, crop, w, h)) << file;
        }
        EXPECT_EQ(shown, 3) << "the tooltip did not show";
    }
}
