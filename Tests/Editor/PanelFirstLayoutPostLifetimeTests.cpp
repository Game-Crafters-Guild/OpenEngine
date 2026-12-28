// A dock panel closed before the drain must not be read by the action its first layout posted.
// Freed heap memory keeps old bytes, so each panel sits on pages of its own that refuse every
// access once it is destroyed: a read of the closed panel faults in the drain.

#include <gtest/gtest.h>

#include "Panels/MonitorsPanel.h"
#include "Panels/UIDemoPanel.h"
#include "UI/Controls/Mount.h"
#include "UI/UiContext.h"
#include "UI/UiDispatcher.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <cstddef>
#include <memory>
#include <new>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

using GameEngine::Mount;
using GameEngine::MonitorsPanel;
using GameEngine::UIDemoPanel;
using GameEngine::UIElement;
using GameEngine::UIManager;

namespace
{

std::size_t PageSize()
{
#if defined(_WIN32)
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    return static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
}

// Holds one PanelT on pages of its own. After Destroy the pages refuse every read and write, so
// an action that reaches the destroyed panel faults at that access.
template <typename PanelT>
class FaultOnUsePanelStorage
{
  public:
    FaultOnUsePanelStorage()
    {
        const std::size_t page = PageSize();
        m_Bytes = (sizeof(PanelT) + page - 1) / page * page;
#if defined(_WIN32)
        m_Pages = VirtualAlloc(nullptr, m_Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        m_Pages = mmap(nullptr, m_Bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m_Pages == MAP_FAILED)
            m_Pages = nullptr;
#endif
        if (m_Pages)
            m_Panel = new (m_Pages) PanelT();
    }

    ~FaultOnUsePanelStorage()
    {
        if (m_Panel)
            m_Panel->~PanelT();
        if (!m_Pages)
            return;
#if defined(_WIN32)
        VirtualFree(m_Pages, 0, MEM_RELEASE);
#else
        munmap(m_Pages, m_Bytes);
#endif
    }

    FaultOnUsePanelStorage(const FaultOnUsePanelStorage&) = delete;
    FaultOnUsePanelStorage& operator=(const FaultOnUsePanelStorage&) = delete;

    PanelT* Panel() const { return m_Panel; }

    // Runs the panel's destructor, then closes its pages to every access.
    bool Destroy()
    {
        m_Panel->~PanelT();
        m_Panel = nullptr;
#if defined(_WIN32)
        DWORD previous = 0;
        return VirtualProtect(m_Pages, m_Bytes, PAGE_NOACCESS, &previous) != 0;
#else
        return mprotect(m_Pages, m_Bytes, PROT_NONE) == 0;
#endif
    }

  private:
    void* m_Pages = nullptr;
    std::size_t m_Bytes = 0;
    PanelT* m_Panel = nullptr;
};

// root +- mount -> panel. The test owns the panel, as the panel manager owns a docked one. The
// manager's dispatcher is the UI context, as inside UIManager::Update, where OnPostLayout runs.
template <typename PanelT>
struct DockedPanel
{
    UIManager Manager{nullptr};
    GameEngine::UI::UiContextScope Scope{Manager.GetDispatcher(), nullptr};
    Mount* Dock = nullptr;
    FaultOnUsePanelStorage<PanelT> Storage;

    DockedPanel()
    {
        auto root = std::make_unique<UIElement>();
        auto mount = std::make_unique<Mount>();
        Dock = mount.get();
        root->AddChild(std::move(mount));
        Manager.SetRoot(std::move(root));
        if (Storage.Panel())
            Dock->SetTarget(Storage.Panel());
    }

    std::size_t Pending() { return Manager.GetDispatcher()->PendingCount(); }

    // The tab closes: the dock lets go of the panel, and the panel is destroyed.
    bool Close()
    {
        Dock->SetTarget(nullptr);
        return Storage.Destroy();
    }
};

// Lays out the panel once, closes it before the drain, then drains. A posted action that reads
// the closed panel faults in the drain.
template <typename PanelT>
void ExpectClosedPanelIsNotReadByItsFirstLayoutPost()
{
    DockedPanel<PanelT> docked;
    PanelT* panel = docked.Storage.Panel();
    ASSERT_NE(panel, nullptr) << "the test could not reserve pages for the panel";
    ASSERT_EQ(panel->GetOwnerManager(), &docked.Manager);

    panel->OnPostLayout();
    ASSERT_EQ(docked.Pending(), 1u) << "the first layout posted nothing, so this test proves nothing";

    ASSERT_TRUE(docked.Close()) << "the test could not close the destroyed panel's pages";
    docked.Manager.DrainDeferredActionsOnce();
    EXPECT_EQ(docked.Pending(), 0u);
}

} // namespace

// MonitorsPanel.cpp: OnPostLayout posts the panel style load.
TEST(PanelFirstLayoutPostLifetimeTests, MonitorsPanelClosedBeforeItsStyleLoadRunsIsNotRead)
{
    ExpectClosedPanelIsNotReadByItsFirstLayoutPost<MonitorsPanel>();
}

// UIDemoPanel.cpp: OnPostLayout latches and posts the deferred bind of the panel layout, the
// same form as the Scene View, Game View and Web panels.
TEST(PanelFirstLayoutPostLifetimeTests, UIDemoPanelClosedBeforeItsBindRunsIsNotRead)
{
    ExpectClosedPanelIsNotReadByItsFirstLayoutPost<UIDemoPanel>();
}
