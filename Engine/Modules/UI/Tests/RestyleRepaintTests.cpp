// A style change paints in the frame where the cascade resolves it.
//
// A class or an inline style written after the frame's cascade waits for the
// next cascade. The paint must follow the style that cascade resolves, not the
// style the element had when the write happened. Each test reads the rendered
// pixels of the element and the primitive the paint holds for it, frame by
// frame, with no input after the write.

#include <gtest/gtest.h>

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

#include "IsolatedUIFixture.h"
#include "UIPixelReadback.h"

#include "Input/KeyCodes.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"
#include "UI/UITargetSpace.h"

using GameEngine::UITesting::IsolatedUIFixture;
using GameEngine::UITesting::PhysicalRect;
using GameEngine::UITesting::PixelAt;
using GameEngine::UITesting::RenderUiToBytes;
using GameEngine::UITesting::Rgb;
using namespace GameEngine;

namespace
{

constexpr char kXml[] = R"(<uielement id="root">
  <uielement id="cell" class="cell">
    <uielement id="mark" class="mark"/>
  </uielement>
  <uielement id="other" class="other"/>
  <uielement id="popup" class="popup"/>
  <uielement id="fade" class="fade"/>
</uielement>)";

// The lit look is blue and every plain look is gray, so the pixel test is a
// channel comparison that the encoded readback cannot blur.
constexpr char kCss[] = R"(
#root { position: relative; width: 800px; height: 600px; background-color: #000000; }
.cell { position: absolute; left: 100px; top: 100px; width: 200px; height: 100px; background-color: #202020; }
.cell.lit { background-color: #0053BF; }
.cell:active { background-color: #0053BF; }
.cell:focus { background-color: #0053BF; }
.mark { position: absolute; left: 10px; top: 10px; width: 40px; height: 40px; background-color: #404040; }
.mark.lit { background-color: #0053BF; }
.parent-lit .mark { background-color: #0053BF; }
.other { position: absolute; left: 400px; top: 100px; width: 200px; height: 100px; background-color: #303030; }
.other.busy { background-color: #00A000; }
.popup { position: absolute; left: 400px; top: 300px; width: 200px; height: 100px; background-color: #303030; }
.popup.lit { background-color: #0053BF; }
.fade { position: absolute; left: 100px; top: 400px; width: 200px; height: 100px; background-color: #FFFFFF; transition: opacity 40ms linear; }
.fade.gone { opacity: 0; }
)";

constexpr uint32_t kLitArgb = 0xFF0053BFu;
constexpr const char* kLitClass = "lit";
constexpr int kChannelMargin = 40;
constexpr float kFrameSeconds = 0.016f;
constexpr float kOpacityTolerance = 0.001f;
// Below this sum of R, G and B the pixel is the black root, with no trace of a white element.
constexpr int kBlackChannelSum = 12;

// The frames that run after the write, with no input.
constexpr int kFramesAfterWrite = 5;

// Builds the tree with no frame run yet. The test settles it after its setup.
bool LoadOrSkip(IsolatedUIFixture& fx, std::string& why)
{
    if (fx.Load(1.0f, kXml, kCss))
    {
        fx.Manager().SetUpdateProfilingEnabled(true);
        return true;
    }
    why = fx.DeviceAvailable() ? ("fixture load failed: " + fx.Diagnostic()) : "no Vulkan device";
    return false;
}

bool IsLit(const Rgb& pixel)
{
    return pixel.B > pixel.R + kChannelMargin && pixel.B > pixel.G + kChannelMargin;
}

// What one frame did, and what the watched element looks like after it.
struct FrameRecord
{
    bool IdleFrame = false;
    uint32_t CascadeCalls = 0;
    bool PrimitiveGenSkipped = false;
    uint32_t RegenCause = 0;
    uint32_t DrainItems = 0;
    bool StyleDirty = false;
    uint32_t ResolvedBackground = 0;
    uint32_t PaintedFill = 0;
    Rgb Pixel;
};

FrameRecord ReadElement(IsolatedUIFixture& fx, const std::string& id)
{
    FrameRecord record;
    UIManager::UpdateProfileFrame profile;
    if (fx.Manager().GetLastUpdateProfileFrame(profile))
    {
        record.IdleFrame = profile.IdleFrame != 0;
        record.CascadeCalls = profile.CascadeCalls;
        record.PrimitiveGenSkipped = profile.GenAllPrimitivesSkipped != 0;
        record.RegenCause = profile.GenAllPrimitivesRegenCause;
        record.DrainItems = profile.DrainItems;
    }
    const UIElement* element = fx.Element(id);
    record.StyleDirty = element->IsDirty(UIElement::StyleDirty);
    record.ResolvedBackground = element->GetResolvedStyle().Visual.BackgroundColor;
    if (const UI::UIPrimitive* primitive = fx.Manager().PeekPrimitiveForTesting(*element, 0))
        record.PaintedFill = primitive->FillColor;
    // The readback renders again, so the frame's profile is read before it.
    const std::vector<uint8_t> pixels = RenderUiToBytes(fx.Manager(), UI::UITargetSpace::EncodedSrgb());
    const PhysicalRect box = fx.BorderBox(id);
    record.Pixel = PixelAt(pixels, static_cast<uint32_t>(box.X + box.W * 0.5f),
                           static_cast<uint32_t>(box.Y + box.H * 0.5f));
    return record;
}

std::string Describe(const std::vector<FrameRecord>& frames)
{
    std::ostringstream text;
    for (size_t index = 0; index < frames.size(); ++index)
    {
        const FrameRecord& record = frames[index];
        text << "frame " << (index + 1) << ": idle=" << record.IdleFrame << " cascades=" << record.CascadeCalls
             << " genSkipped=" << record.PrimitiveGenSkipped << " regenCause=0x" << std::hex << record.RegenCause
             << std::dec << " drainItems=" << record.DrainItems << " | styleDirty=" << record.StyleDirty
             << " resolvedBg=0x" << std::hex << record.ResolvedBackground << " paintedFill=0x"
             << record.PaintedFill << std::dec << " pixel=(" << record.Pixel.R << "," << record.Pixel.G << ","
             << record.Pixel.B << ")\n";
    }
    return text.str();
}

// Runs frames with no input until `frames` holds kFramesAfterWrite records of `id`.
void RunFrames(IsolatedUIFixture& fx, const std::string& id, std::vector<FrameRecord>& frames)
{
    while (frames.size() < static_cast<size_t>(kFramesAfterWrite))
    {
        fx.StepFrame();
        frames.push_back(ReadElement(fx, id));
    }
}

// The element shows the lit look in pixels and in the paint from `firstLitFrame`
// (1 is the frame of the write) to the last frame.
void ExpectLitFrom(const std::vector<FrameRecord>& frames, int firstLitFrame)
{
    const uint32_t litFill = UI::PackFromARGB(kLitArgb);
    for (int frame = firstLitFrame; frame <= static_cast<int>(frames.size()); ++frame)
    {
        const FrameRecord& record = frames[static_cast<size_t>(frame - 1)];
        EXPECT_TRUE(IsLit(record.Pixel)) << "frame " << frame << " does not show the lit look\n" << Describe(frames);
        EXPECT_EQ(record.PaintedFill, litFill) << "frame " << frame << " paints a stale fill\n" << Describe(frames);
    }
}

// The opacity the paint holds for the element's first primitive, or -1 when it holds none.
float PaintedOpacity(const IsolatedUIFixture& fx, const std::string& id)
{
    const UI::UIPrimitive* primitive = fx.Manager().PeekPrimitiveForTesting(*fx.Element(id), 0);
    return primitive ? primitive->Opacity : -1.0f;
}

void AddLitClass(UIEvent& event)
{
    if (event.CurrentTarget)
        event.CurrentTarget->AddClass(kLitClass);
}

void AddLitClassToFirstChild(UIEvent& event)
{
    if (event.CurrentTarget && !event.CurrentTarget->GetChildren().empty())
        event.CurrentTarget->GetChildren().front()->AddClass(kLitClass);
}

void AddParentLitClass(UIEvent& event)
{
    if (event.CurrentTarget)
        event.CurrentTarget->AddClass("parent-lit");
}

void ResetInlineBackground(UIEvent& event)
{
    if (event.CurrentTarget)
        event.CurrentTarget->Style().Reset(Style::BackgroundColor);
}

void AddLitClassLater(UIEvent& event)
{
    UIElement* target = event.CurrentTarget;
    if (target)
        target->PostSafeAction([target]() { target->AddClass(kLitClass); });
}

// Gives the next frame other style work, so it takes the full pass and
// dispatches the pointer move after its cascade.
void MakeTheNextFrameBusy(IsolatedUIFixture& fx)
{
    fx.Element("other")->AddClass("busy");
}

void MovePointerOntoCell(IsolatedUIFixture& fx)
{
    const PhysicalRect box = fx.BorderBox("cell");
    // OnMouseMove takes logical px; the fixture runs at content scale 1.
    fx.Manager().OnMouseMove(box.X + box.W * 0.5f, box.Y + box.H * 0.5f);
}

} // namespace

// The pointer move is the only change of its frame: the pointer-only route
// dispatches the move, sees the handler's mark and runs the full pass after it,
// so the class paints in the frame of the move.
TEST(RestyleRepaintTests, AClassThatAPointerHandlerSetsInAQuietFrameIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove, AddLitClass);

    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 1);
}

// The pointer move shares its frame with another style change, so the frame
// takes the full pass and dispatches the move after its cascade. The next
// frame's cascade resolves the class, and that frame paints it.
TEST(RestyleRepaintTests, AClassThatAPointerHandlerSetsInABusyFrameIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove, AddLitClass);

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 2);
}

// After the frame that paints the restyle, frames with no change take the idle
// gate and generate no primitives.
TEST(RestyleRepaintTests, FramesAfterTheRestyleIsPaintedStayIdle)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove, AddLitClass);

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    constexpr size_t kFirstIdleFrame = 3;
    for (size_t frame = kFirstIdleFrame; frame <= frames.size(); ++frame)
    {
        EXPECT_TRUE(frames[frame - 1].IdleFrame) << "frame " << frame << "\n" << Describe(frames);
        EXPECT_TRUE(frames[frame - 1].PrimitiveGenSkipped) << "frame " << frame << "\n" << Describe(frames);
    }
}

// A class written after Update and before the render, as a game system that
// runs between the two does, or a handler of one window that writes into
// another window whose Update already ran. Frame 2's cascade resolves it and
// frame 2 paints it.
TEST(RestyleRepaintTests, AClassSetBetweenUpdateAndRenderIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();

    fx.Manager().Update(kFrameSeconds, /*interactive=*/true);
    fx.Element("cell")->AddClass(kLitClass);
    // Frame 1's render. The readback in ReadElement renders the stored paint again.
    RenderUiToBytes(fx.Manager(), UI::UITargetSpace::EncodedSrgb());
    std::vector<FrameRecord> frames{ReadElement(fx, "cell")};
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 2);
}

// The handler of the element under the pointer restyles that element's child.
TEST(RestyleRepaintTests, AClassThatAPointerHandlerSetsOnAChildIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove, AddLitClassToFirstChild);

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "mark", frames);
    ExpectLitFrom(frames, 2);
}

// The handler changes a class of the parent, and a rule restyles the child.
TEST(RestyleRepaintTests, AChildRestyledByItsParentsClassIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove, AddParentLitClass);

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "mark", frames);
    ExpectLitFrom(frames, 2);
}

// The handler removes an inline style, so only the cascade can give the
// element its stylesheet look back.
TEST(RestyleRepaintTests, AnInlineStyleThatAPointerHandlerRemovesIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    UIElement* cell = fx.Element("cell");
    cell->AddClass(kLitClass);
    constexpr uint32_t kPlainArgb = 0xFF202020u;
    cell->Style().Set(Style::BackgroundColor, kPlainArgb);
    fx.Settle();
    cell->RegisterEventHandler(kEventMouseMove, ResetInlineBackground);

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 2);
}

// The handler posts the class change, and the action runs later in the same
// Update, after the cascade.
TEST(RestyleRepaintTests, AClassThatAPointerHandlerPostsIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove, AddLitClassLater);

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 2);
}

// The handler restyles an element of an overlay layer, as a field restyles the
// open list of its dropdown.
TEST(RestyleRepaintTests, AClassThatAPointerHandlerSetsOnAnOverlayIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    UIElement* popup = fx.Element("popup");
    popup->SetOverlayLayer(OverlayLayer::Dropdown);
    fx.Settle();
    fx.Element("cell")->RegisterEventHandler(kEventMouseMove,
                                             [popup](UIEvent&) { popup->AddClass(kLitClass); });

    MakeTheNextFrameBusy(fx);
    MovePointerOntoCell(fx);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "popup", frames);
    ExpectLitFrom(frames, 2);
}

// A subtree property set by code between Update and the render reaches the
// element and its child in the same frame.
TEST(RestyleRepaintTests, AnOpacitySetBetweenUpdateAndRenderReachesTheChild)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();

    constexpr float kOpacity = 0.35f;
    fx.Manager().Update(kFrameSeconds, /*interactive=*/true);
    fx.Element("cell")->Style().Set(Style::Opacity, kOpacity);
    RenderUiToBytes(fx.Manager(), UI::UITargetSpace::EncodedSrgb());
    EXPECT_NEAR(PaintedOpacity(fx, "cell"), kOpacity, kOpacityTolerance) << "frame 1";
    EXPECT_NEAR(PaintedOpacity(fx, "mark"), kOpacity, kOpacityTolerance) << "frame 1";
    fx.StepFrame();
    EXPECT_NEAR(PaintedOpacity(fx, "cell"), kOpacity, kOpacityTolerance) << "frame 2";
    EXPECT_NEAR(PaintedOpacity(fx, "mark"), kOpacity, kOpacityTolerance) << "frame 2";
    for (int frame = 3; frame <= 5; ++frame)
    {
        fx.StepFrame();
        const FrameRecord record = ReadElement(fx, "cell");
        EXPECT_TRUE(record.IdleFrame && record.PrimitiveGenSkipped) << "frame " << frame << " is not idle";
    }
}

// A transition that fades an element out ends with no paint left of it: the
// frame of completion repaints the element the last full paint drew.
TEST(RestyleRepaintTests, AnElementThatATransitionFadesOutLeavesNoPaint)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();

    UIElement* fade = fx.Element("fade");
    fade->AddClass("gone");
    constexpr int kFrames = 8;
    constexpr int kFirstGoneFrame = 5;
    for (int frame = 1; frame <= kFrames; ++frame)
    {
        fx.StepFrame();
        if (frame < kFirstGoneFrame)
            continue;
        EXPECT_EQ(fx.Manager().FindDrawOrderPosForTesting(*fade), -1) << "frame " << frame;
        const std::vector<uint8_t> pixels = RenderUiToBytes(fx.Manager(), UI::UITargetSpace::EncodedSrgb());
        const PhysicalRect box = fx.BorderBox("fade");
        const Rgb pixel = PixelAt(pixels, static_cast<uint32_t>(box.X + box.W * 0.5f),
                                  static_cast<uint32_t>(box.Y + box.H * 0.5f));
        EXPECT_LT(pixel.R + pixel.G + pixel.B, kBlackChannelSum) << "frame " << frame;
    }
}

// A press that lands in a busy frame shows its :active look in that frame.
TEST(RestyleRepaintTests, APressInABusyFrameIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Settle();
    // Over the cell and outside its child, so the press targets the cell.
    const PhysicalRect box = fx.BorderBox("cell");
    fx.Manager().OnMouseMove(box.X + box.W * 0.75f, box.Y + box.H * 0.5f);
    fx.Settle();

    MakeTheNextFrameBusy(fx);
    fx.Manager().OnMouseButton(0, true);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 1);
}

// Tab in a busy frame shows the :focus look in that frame.
TEST(RestyleRepaintTests, AKeyboardFocusInABusyFrameIsPainted)
{
    IsolatedUIFixture fx;
    std::string why;
    if (!LoadOrSkip(fx, why))
        GTEST_SKIP() << why;
    fx.Element("cell")->SetFocusable(true);
    fx.Settle();

    MakeTheNextFrameBusy(fx);
    constexpr int kKeyActionPress = 1;
    fx.Manager().OnKey(Input::kKeyCode_Tab, kKeyActionPress, 0);
    std::vector<FrameRecord> frames;
    RunFrames(fx, "cell", frames);
    ExpectLitFrom(frames, 1);
}
