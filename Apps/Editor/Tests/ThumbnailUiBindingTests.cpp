// A window's ready thumbnails bound to a real UIManager through the Editor's per-frame
// call: a still window keeps its UI primitives, and each real change asks for at most one
// regeneration. Headless device; the frames are declared, never executed.

#include "Inspectors/CubeLut/CubeLutThumbnailHandler.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailHandler.h"
#include "Thumbnails/ThumbnailService.h"

#include "Assets/AssetManager.h"
#include "RGPassQuery.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
// Puts a ready slot in a window as a finished render (or a baked PNG) leaves it.
struct ModelThumbnailHandlerTestAccess
{
    static std::string Key(const GUID& guid, bool listStatic)
    {
        return ModelThumbnailHandler::MakeUITextureKey(guid, listStatic);
    }

    static void ShowReadyTexture(ModelThumbnailHandler& handler, uint64_t windowId, const GUID& guid,
                                 bool listStatic, Rendering::TextureHandle texture, uint32_t width,
                                 uint32_t height, bool baked)
    {
        ModelThumbnailHandler::WindowState& window = handler.GetOrCreateWindowState(windowId);
        auto& guidMap = listStatic ? window.guidToListSlot : window.guidToSlot;
        size_t index = 0;
        if (const auto it = guidMap.find(guid); it != guidMap.end())
            index = it->second;
        else
        {
            while (window.slots[index].occupied)
                ++index;
            guidMap[guid] = index;
        }
        ModelThumbnailHandler::Slot& slot = window.slots[index];
        slot.guid = guid;
        slot.uiKey = Key(guid, listStatic);
        slot.listStaticThumb = listStatic;
        slot.occupied = true;
        slot.ready = true;
        slot.inFlight = false;
        slot.deviceTex = texture;
        slot.deviceTexInitialized = true;
        slot.showsBakedImage = baked;
        slot.texWidth = width;
        slot.texHeight = height;
    }
};

// Puts a band in a window as a finished render leaves it.
struct CubeLutThumbnailHandlerTestAccess
{
    static void ShowRenderedBand(CubeLutThumbnailHandler& handler, uint64_t windowId, const std::string& key,
                                 Rendering::TextureHandle texture)
    {
        CubeLutStripBands& bands = handler.m_Windows[windowId];
        bands.Open(key);
        CubeLutStripBands::Band& band = bands.Live().at(key);
        band.Texture = texture;
        band.Rendered = true;
    }
};
} // namespace GameEngine

namespace
{
using namespace GameEngine;
namespace RG = Rendering::RenderGraph;
namespace RGQuery = GameEngine::Testing::RGQuery;

constexpr uint64_t kWindow = 1;
constexpr uint32_t kTextureSlotsBit = static_cast<uint32_t>(UIManager::PrimitiveRegenCause::TextureSlots);
// Settle() adds this bit when the window never keeps its primitives. No PrimitiveRegenCause uses it.
constexpr uint32_t kNeverSettledBit = 0x80000000u;

// How the UI generated its primitives in one window frame.
struct FrameResult
{
    bool Skipped = false;
    uint32_t RegenCause = 0;
};

Rendering::TextureHandle MakeTexture(Rendering::IDevice& device, uint32_t side, Rendering::TextureFormat format)
{
    Rendering::TextureDesc desc{};
    desc.width = side;
    desc.height = side;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::RenderTarget) |
                 static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    desc.debugName = "ThumbnailUiBindingTests.Texture";
    return device.CreateTexture(desc);
}

// The UI texture key of a cube LUT inspector's band, 16 px square.
std::string LutBandKey()
{
    CubeLutStripRequest request{};
    request.Lut = GUID{"44444444-4444-4444-4444-444444444444"};
    request.Width = 16;
    request.Height = 16;
    return MakeCubeLutStripKey(request);
}

// Whether the frame's UI pass reads a texture. An import of a handle that the frame holds already
// returns the frame's id for it.
bool UiPassReads(RG::RGFrame& frame, RG::RGPassId uiPass, Rendering::TextureHandle texture)
{
    const size_t before = frame.Graph().ResourceCount();
    const RG::RGTexture held = frame.ImportExternalTexture("ThumbnailUiBindingTests.Probe", texture,
                                                           Rendering::ResourceState::ShaderResource,
                                                           Rendering::TextureFormat::R16G16B16A16_FLOAT);
    return frame.Graph().ResourceCount() == before && frame.Graph().HasReadAccess(uiPass, held.Id);
}

// The Hierarchy's list icon, the Asset View's live render target, a grid tile's baked PNG and a cube
// LUT inspector's band, each shown by one element of the window.
struct WindowFixture
{
    AssetManager Assets;
    ThumbnailService Service{&Assets};
    ModelThumbnailHandler* Models = nullptr;
    CubeLutThumbnailHandler* Luts = nullptr;
    Rendering::IDevice* Device = nullptr;
    std::unique_ptr<UIManager> Ui;
    std::unique_ptr<UiRgHarness> Harness;
    GUID ListGuid{"11111111-1111-1111-1111-111111111111"};
    GUID ViewGuid{"22222222-2222-2222-2222-222222222222"};
    GUID BakedGuid{"33333333-3333-3333-3333-333333333333"};
    std::vector<Rendering::TextureHandle> Textures;
    Rendering::TextureHandle ViewTexture{};
    Rendering::TextureHandle LutTexture{};
    // The last frame's UI pass read ViewTexture, and LutTexture.
    bool LastViewRead = false;
    bool LastLutRead = false;

    // Needs SharedHeadlessDevice().
    bool Build()
    {
        Device = SharedHeadlessDevice();
        auto handler = std::make_unique<ModelThumbnailHandler>(&Assets, nullptr);
        Models = handler.get();
        Service.RegisterHandler(AssetType::Model, std::move(handler));
        auto lutHandler = std::make_unique<CubeLutThumbnailHandler>(&Assets, nullptr);
        Luts = lutHandler.get();
        Service.RegisterHandler(AssetType::CubeLut, std::move(lutHandler));

        UIRegistration::RegisterBuiltInControls();
        std::unique_ptr<UIElement> root;
        const std::string xml = "<uielement id='root'><uielement id='hierarchy' /><uielement id='view' />"
                                "<uielement id='tile' /><uielement id='lut' /></uielement>";
        if (!UIParsing::XMLParser::ParseLayoutFromString(xml, root) || !root)
            return false;
        // The root draws a background: a UI that draws nothing never keeps its primitives.
        const std::string css =
            "#root { display: flex; width: 256px; height: 128px; background-color: #202020; }\n"
            "#hierarchy { width: 16px; height: 16px; background-image: engine(" +
            ModelThumbnailHandlerTestAccess::Key(ListGuid, true) + "); }\n" +
            "#view { width: 128px; height: 128px; background-image: engine(" +
            ModelThumbnailHandlerTestAccess::Key(ViewGuid, false) + "); }\n" +
            "#tile { width: 64px; height: 64px; background-image: engine(" +
            ModelThumbnailHandlerTestAccess::Key(BakedGuid, false) + "); }\n" +
            "#lut { width: 16px; height: 16px; background-image: engine(" + LutBandKey() + "); }\n";
        Stylesheet sheet;
        if (!UIParsing::CSSParser::ParseStylesFromString(css, sheet))
            return false;
        Ui = std::make_unique<UIManager>(Device);
        // No swapchain: the window's size comes from the override.
        Ui->SetLayoutSizeOverride(256, 128);
        Ui->SetRoot(std::move(root));
        Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        Ui->SetUpdateProfilingEnabled(true);
        Harness = std::make_unique<UiRgHarness>(Device);
        return true;
    }

    ~WindowFixture()
    {
        Ui.reset();
        for (const Rendering::TextureHandle texture : Textures)
            if (Device && texture.IsValid())
                Device->DestroyTexture(texture);
    }

    Rendering::TextureHandle NewTexture(uint32_t side, Rendering::TextureFormat format)
    {
        Textures.push_back(MakeTexture(*Device, side, format));
        return Textures.back();
    }

    // One Editor window frame: the UI update, then the frame's thumbnail binding, then the UI's
    // declare (which generates the primitives).
    FrameResult Frame()
    {
        Ui->Update(1.0f / 60.0f, /*interactive=*/false);
        RG::RGFrame frame(Device, &Harness->Persistent, &Harness->Transient, &Harness->Ring);
        frame.BeginFrame(++Harness->FrameIndex);
        Service.RegisterReadyThumbnailsRG(kWindow, Ui.get(), frame);

        Rendering::TextureDesc target{};
        target.width = 256;
        target.height = 128;
        target.mipLevels = 1;
        target.arrayLayers = 1;
        target.sampleCount = 1;
        target.format = static_cast<uint32_t>(Rendering::TextureFormat::R16G16B16A16_FLOAT);
        target.usage = static_cast<uint32_t>(Rendering::TextureUsage::RenderTarget) |
                       static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
        target.debugName = "ThumbnailUiBindingTests.Target";
        Ui->RenderRG(frame, frame.CreateTexture("ThumbnailUiBindingTests.Target", target),
                     UI::UITargetSpace::EncodedSrgb());
        const RG::RGPassId uiPass = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        LastViewRead = ViewTexture.IsValid() && UiPassReads(frame, uiPass, ViewTexture);
        LastLutRead = LutTexture.IsValid() && UiPassReads(frame, uiPass, LutTexture);
        return Read();
    }

    FrameResult Read() const
    {
        const UIManager::UpdateProfileFrame& profile = Ui->GetUpdateProfilingHistory().back();
        return {profile.GenAllPrimitivesSkipped != 0, profile.GenAllPrimitivesRegenCause};
    }

    void ShowView(Rendering::TextureHandle texture, uint32_t side)
    {
        ViewTexture = texture;
        ModelThumbnailHandlerTestAccess::ShowReadyTexture(*Models, kWindow, ViewGuid, false, texture, side, side,
                                                          /*baked=*/false);
    }

    // Runs frames until the window keeps its primitives (its first layout and font loads are done).
    // Returns the regeneration cause of the last frame: 0 when the window settled.
    uint32_t Settle()
    {
        FrameResult result;
        for (int i = 0; i < 32; ++i)
        {
            result = Frame();
            if (result.Skipped)
                return 0;
        }
        return result.RegenCause | kNeverSettledBit;
    }
};

// Frames in a row that a check reads.
constexpr int kStillFrames = 8;

// Counts the frames that asked for a regeneration of the window's primitives because a texture binding changed.
int CountTextureSlotMarks(WindowFixture& fx, int frames, int& skipped)
{
    int marks = 0;
    skipped = 0;
    for (int i = 0; i < frames; ++i)
    {
        const FrameResult result = fx.Frame();
        marks += (result.RegenCause & kTextureSlotsBit) != 0 ? 1 : 0;
        skipped += result.Skipped ? 1 : 0;
    }
    return marks;
}

} // namespace

// The Hierarchy's model icons, the Asset View's preview and a cube LUT band bind each frame. A
// window that shows them and changes nothing keeps its primitives; the frame a thumbnail becomes
// ready asks for one regeneration.
TEST(ThumbnailUiBinding, ReadyThumbnailsKeepTheWindowsPrimitivesInAStillFrame)
{
    WindowFixture fx;
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "no headless Vulkan device";
    ASSERT_TRUE(fx.Build());
    ASSERT_EQ(fx.Settle(), 0u) << "the window does not settle";

    ModelThumbnailHandlerTestAccess::ShowReadyTexture(*fx.Models, kWindow, fx.ListGuid, true,
                                                      fx.NewTexture(64, Rendering::TextureFormat::R16G16B16A16_FLOAT),
                                                      64, 64, /*baked=*/false);
    fx.ShowView(fx.NewTexture(64, Rendering::TextureFormat::R16G16B16A16_FLOAT), 64);
    ModelThumbnailHandlerTestAccess::ShowReadyTexture(*fx.Models, kWindow, fx.BakedGuid, false,
                                                      fx.NewTexture(64, Rendering::TextureFormat::RGBA8_SRGB),
                                                      64, 64, /*baked=*/true);
    fx.LutTexture = fx.NewTexture(16, Rendering::TextureFormat::R16G16B16A16_FLOAT);
    CubeLutThumbnailHandlerTestAccess::ShowRenderedBand(*fx.Luts, kWindow, LutBandKey(), fx.LutTexture);
    const FrameResult ready = fx.Frame();
    EXPECT_NE(ready.RegenCause & kTextureSlotsBit, 0u) << "the frame they become ready shows them";
    EXPECT_FALSE(ready.Skipped);

    int skipped = 0;
    EXPECT_EQ(CountTextureSlotMarks(fx, kStillFrames, skipped), 0);
    EXPECT_EQ(skipped, kStillFrames) << "a still window generated its primitives again";
    EXPECT_TRUE(fx.LastViewRead) << "the UI pass does not read the Asset View's texture";
    EXPECT_TRUE(fx.LastLutRead) << "the UI pass does not read the cube LUT band's texture";
}

// A re-render into a new texture of the same size (an asset edit) is shown with no
// regeneration: the UI pass reads the new texture. A new size asks for one regeneration.
TEST(ThumbnailUiBinding, ANewThumbnailTextureIsShownInPlace)
{
    WindowFixture fx;
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "no headless Vulkan device";
    ASSERT_TRUE(fx.Build());
    fx.ShowView(fx.NewTexture(64, Rendering::TextureFormat::R16G16B16A16_FLOAT), 64);
    ASSERT_EQ(fx.Settle(), 0u) << "the window does not settle";

    fx.ShowView(fx.NewTexture(64, Rendering::TextureFormat::R16G16B16A16_FLOAT), 64);
    int skipped = 0;
    EXPECT_EQ(CountTextureSlotMarks(fx, kStillFrames, skipped), 0);
    EXPECT_EQ(skipped, kStillFrames);
    EXPECT_TRUE(fx.LastViewRead) << "the UI pass does not read the new texture";

    fx.ShowView(fx.NewTexture(128, Rendering::TextureFormat::R16G16B16A16_FLOAT), 128);
    EXPECT_EQ(CountTextureSlotMarks(fx, kStillFrames, skipped), 1) << "a new size is one real change";
    EXPECT_EQ(skipped, kStillFrames - 1);
    EXPECT_TRUE(fx.LastViewRead);
}
