// What an element pays for its own style sheet. A control asks for its sheet by path, and its
// manager attaches the sheet when the element joins the tree. The counts are style bindings read
// and heap allocations, so they do not depend on the machine.
#include "AssetCore/AssetEvents.h"
#include "Assets/AssetManager.h"
#include "FileSystem/FileReadQueue.h"
#include "Memory/AllocationCountScope.h"
#include "Types/PathUtils.h"
#include "UI/Assets/UIStyleAsset.h"
#include "UI/UIManager.h"
#include "UIHotReloadTestAccess.h"
#include "UIRgTestHarness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>

using namespace GameEngine;

namespace
{

class StyleBindingCostTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No device";
        std::filesystem::create_directories(m_Directory);
        WriteSheet("control.css", 40);
        WriteSheet("other.css", 50);
        std::ofstream(m_Directory / "panel.css") << "@import \"control.css\";\n.panel { height: 10px; }\n";
        ASSERT_TRUE(m_Assets.Initialize(m_Directory, &m_ReadQueue));
        m_Assets.WaitForStartupScan();
        m_Ui = std::make_unique<UIManager>(m_Device.get(), &m_Assets);
        m_Ui->SetRoot(std::make_unique<UIElement>());
    }

    void TearDown() override
    {
        m_Ui.reset();
        std::error_code error;
        std::filesystem::remove_all(m_Directory, error);
    }

    void WriteSheet(const char* name, int width) const
    {
        std::ofstream(m_Directory / name, std::ios::trunc) << ".control { width: " << width << "px; }\n";
    }

    // Writes a new width into a sheet and reloads its asset. The event waits for the next Update.
    void ReloadSheet(const char* name, int width)
    {
        WriteSheet(name, width);
        const GUID guid = m_Assets.GetRegistry().GetAssetGUID(m_Directory / name);
        ASSERT_EQ(m_Assets.ReloadAssetNow(guid), ReloadOutcome::Reloaded);
        m_Assets.GetEventDispatcher().DispatchEvent(
            AssetEvent(AssetEventType::AssetReloaded, guid, AssetType::UIStyle, m_Directory / name));
    }

    std::unique_ptr<UIElement> MakeControl(const char* sheet = "control.css") const
    {
        auto control = std::make_unique<UIElement>();
        control->AddClass("control");
        control->RequestSubtreeStyleAssetPath(PathToUtf8(m_Directory / sheet));
        return control;
    }

    UIElement* AddControl(const char* sheet = "control.css")
    {
        auto control = MakeControl(sheet);
        UIElement* raw = control.get();
        m_Ui->GetRootElement()->AddChild(std::move(control));
        return raw;
    }

    void AddControls(size_t count, const char* sheet = "control.css")
    {
        for (size_t i = 0; i < count; ++i)
            AddControl(sheet);
    }

    float WidthOf(const UIElement& control) const { return control.GetResolvedStyle().Layout.Width.Value; }

#if GE_DEBUG_INSTRUMENTATION
    uint64 BindingsRead() const { return UIHotReloadTestAccess::ReadStyleBindings(*m_Ui); }
#endif

    const std::filesystem::path m_Directory =
        std::filesystem::temp_directory_path() / ("ui-style-cost-" + GUID::Generate().ToString());
    std::unique_ptr<Rendering::IDevice> m_Device;
    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Assets;
    std::unique_ptr<UIManager> m_Ui;
};

} // namespace

#if GE_DEBUG_INSTRUMENTATION
TEST_F(StyleBindingCostTest, AnElementThatGetsItsSheetReadsNoBindingOfAnother)
{
    AddControls(1);
    uint64 before = BindingsRead();
    AddControls(1);
    const uint64 besideOne = BindingsRead() - before;

    AddControls(200);
    before = BindingsRead();
    AddControls(1);
    EXPECT_EQ(BindingsRead() - before, besideOne) << "the cost grows with the elements that have the sheet already";
}

TEST_F(StyleBindingCostTest, APanelReadsBindingsInProportionToItsControls)
{
    const auto open = [this](size_t controls)
    {
        auto panel = std::make_unique<UIElement>();
        for (size_t i = 0; i < controls; ++i)
            panel->AddChild(MakeControl(i % 2 == 0 ? "control.css" : "other.css"));
        const uint64 before = BindingsRead();
        m_Ui->GetRootElement()->AddChild(std::move(panel));
        return BindingsRead() - before;
    };
    open(2);
    const uint64 hundred = open(100);
    EXPECT_LE(open(400), 4u * hundred);
}

TEST_F(StyleBindingCostTest, AReloadAppliesToTheUsersOfItsSheetOnly)
{
    AddControls(3);
    AddControls(100, "other.css");
    m_Ui->Update(0.0f, false);
    ReloadSheet("control.css", 45);
    const uint64 before = BindingsRead();
    m_Ui->Update(0.0f, false);
    // The search for destroyed elements reads each of the 103 bindings once, and each user reads its own.
    EXPECT_LE(BindingsRead() - before, 2u * 103u);
}
#endif

TEST_F(StyleBindingCostTest, AnElementThatGetsItsSheetAllocatesNoMoreBesideTwoHundred)
{
#if defined(_WIN32) && !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << "this configuration does not count the allocations of the engine";
#endif
    // A new element can also grow a table, and small tables grow more often. The cheapest of eight grows the fewest.
    const auto cheapestOfEight = [this]()
    {
        uint64 cheapest = std::numeric_limits<uint64>::max();
        for (int i = 0; i < 8; ++i)
        {
            auto control = MakeControl();
            const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
            m_Ui->GetRootElement()->AddChild(std::move(control));
            cheapest = std::min<uint64>(cheapest, allocations.Count());
        }
        return cheapest;
    };
    AddControls(1);
    const uint64 besideFew = cheapestOfEight();
    ASSERT_GT(besideFew, 0u) << "the allocations of the engine are not counted";
    AddControls(200);
    EXPECT_LE(cheapestOfEight(), besideFew);
}

TEST_F(StyleBindingCostTest, AReloadReachesEveryUserAlsoADetachedOneAndOneBelowANewParent)
{
    UIElement* attached = AddControl();
    UIElement* parked = AddControl();
    UIElement* moved = AddControl();
    UIElement* other = AddControl("other.css");
    auto newParent = std::make_unique<UIElement>();
    UIElement* newParentRaw = newParent.get();
    m_Ui->GetRootElement()->AddChild(std::move(newParent));
    newParentRaw->AddChild(m_Ui->GetRootElement()->TakeChild(moved));
    std::unique_ptr<UIElement> detached = m_Ui->GetRootElement()->TakeChild(parked);
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*attached), 40.0f);

    ReloadSheet("control.css", 45);
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*attached), 45.0f);
    EXPECT_FLOAT_EQ(WidthOf(*moved), 45.0f) << "the element below its new parent keeps the old sheet";
    EXPECT_FLOAT_EQ(WidthOf(*other), 50.0f);

    EXPECT_EQ(detached->GetStylesheets(), attached->GetStylesheets()) << "the detached element keeps the old sheet";
    m_Ui->GetRootElement()->AddChild(std::move(detached));
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*parked), 45.0f);
    EXPECT_EQ(parked->GetStylesheets().size(), 1u) << "the new sheet lies beside the old one";
}

TEST_F(StyleBindingCostTest, AReloadOfAnImportedSheetReachesTheUsersOfItsImporter)
{
    UIElement* importer = AddControl("panel.css");
    UIElement* direct = AddControl();
    m_Ui->Update(0.0f, false);
    ReloadSheet("control.css", 45);
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*importer), 45.0f);
    EXPECT_FLOAT_EQ(WidthOf(*direct), 45.0f);

    // The first user of a sheet can leave before the reload.
    m_Ui->GetRootElement()->RemoveChild(importer);
    m_Ui->Update(0.0f, false);
    UIElement* later = AddControl("panel.css");
    ReloadSheet("control.css", 47);
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*later), 47.0f);
}

TEST_F(StyleBindingCostTest, AnAttachBeforeTheReloadEventLeavesTheOtherUsersToTheNextUpdate)
{
    UIElement* first = AddControl();
    m_Ui->Update(0.0f, false);
    ReloadSheet("control.css", 45);
    UIElement* second = AddControl();
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*first), 45.0f);
    EXPECT_FLOAT_EQ(WidthOf(*second), 45.0f);
    EXPECT_EQ(first->GetStylesheets().size(), 1u);
    EXPECT_EQ(second->GetStylesheets().size(), 1u);
}

TEST_F(StyleBindingCostTest, AnElementThatAttachesItsSheetAgainBeforeTheReloadEventKeepsOneSheet)
{
    UIElement* control = AddControl();
    m_Ui->Update(0.0f, false);
    ReloadSheet("control.css", 45);
    ASSERT_TRUE(m_Ui->AttachStyleToSubtreeFromAssetPath(control, PathToUtf8(m_Directory / "control.css")));
    EXPECT_EQ(control->GetStylesheets().size(), 1u) << "the new sheet lies beside the old one";
    m_Ui->Update(0.0f, false);
    EXPECT_FLOAT_EQ(WidthOf(*control), 45.0f);
    EXPECT_EQ(control->GetStylesheets().size(), 1u);
}

TEST_F(StyleBindingCostTest, ADestroyedElementLeavesTheIndexAndAReplacedStyleLeavesItsTarget)
{
    AddControls(5);
    UIElement* swapped = AddControl();
    const GUID control = m_Assets.GetRegistry().GetAssetGUID(m_Directory / "control.css");
    EXPECT_EQ(UIHotReloadTestAccess::StyleBindingCount(*m_Ui), 6u);
    EXPECT_EQ(UIHotReloadTestAccess::StyleUserCount(*m_Ui), 6u);

    m_Ui->ClearSubtreeStyle(swapped, control);
    EXPECT_EQ(UIHotReloadTestAccess::StyleBindingCount(*m_Ui), 5u);
    EXPECT_EQ(UIHotReloadTestAccess::StyleUserCount(*m_Ui), 5u);

    m_Ui->GetRootElement()->RemoveAllChildren();
    m_Ui->Update(0.0f, false);
    EXPECT_EQ(UIHotReloadTestAccess::StyleBindingCount(*m_Ui), 0u);
    EXPECT_EQ(UIHotReloadTestAccess::StyleUserCount(*m_Ui), 0u);
}
