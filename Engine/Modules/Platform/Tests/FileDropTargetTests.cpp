// The system drop target of a window: the first file drag handler registers it in place of GLFW's drop
// message, and its callbacks, driven here with a fake data object, become FileDragEvent steps. No test
// starts a real system drag or moves the pointer, and every window is hidden.
#include <gtest/gtest.h>

#include "FileDrag/FileDropTarget_Win32.h"
#include "Platform/FileDragEvent.h"
#include "Platform/Window.h"

#define GLFW_INCLUDE_NONE
#define GLFW_EXPOSE_NATIVE_WIN32
#include <windows.h>
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
using GameEngine::Platform::FileDragEvent;
using GameEngine::Platform::FileDragPhase;
using GameEngine::Platform::FileDropTarget_Win32;
using GameEngine::Platform::Window;
using GameEngine::Platform::WindowDesc;

constexpr DWORD kAnyEffect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;

// A data object that holds a file list (CF_HDROP) or, with no paths, only text.
class FakeDataObject final : public IDataObject
{
  public:
    explicit FakeDataObject(std::vector<std::wstring> paths) : m_Paths(std::move(paths)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override
    {
        if (id == IID_IUnknown || id == IID_IDataObject)
        {
            *object = static_cast<IDataObject*>(this);
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    // Lives on the test's stack.
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override
    {
        if (m_Paths.empty() || format->cfFormat != CF_HDROP || (format->tymed & TYMED_HGLOBAL) == 0)
            return DV_E_FORMATETC;
        std::wstring list;
        for (const std::wstring& path : m_Paths)
            list += path + L'\0';
        list += L'\0';
        const size_t bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        auto* header = static_cast<DROPFILES*>(GlobalLock(memory));
        header->pFiles = sizeof(DROPFILES);
        header->fWide = TRUE;
        std::memcpy(reinterpret_cast<char*>(header) + sizeof(DROPFILES), list.data(), list.size() * sizeof(wchar_t));
        GlobalUnlock(memory);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = memory;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override
    {
        return !m_Paths.empty() && format->cfFormat == CF_HDROP ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override
    {
        out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

  private:
    std::vector<std::wstring> m_Paths;
};

class OleSession
{
  public:
    OleSession() : m_Entered(SUCCEEDED(OleInitialize(nullptr))) {}
    ~OleSession()
    {
        if (m_Entered)
            OleUninitialize();
    }
    bool Entered() const { return m_Entered; }

  private:
    bool m_Entered;
};

// A hidden window, so the target has a real client area to map screen points into.
class FileDropTargetTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Ole.Entered());
        ASSERT_TRUE(Window::Initialize());
        WindowDesc desc;
        desc.Title = "File drop target test (hidden)";
        desc.Width = 120;
        desc.Height = 90;
        desc.StartHidden = true;
        ASSERT_TRUE(m_Window.Create(desc));
        m_Handle = glfwGetWin32Window(m_Window.GetGLFWHandle());
        ASSERT_NE(m_Handle, nullptr);
    }
    void TearDown() override
    {
        m_Window.Destroy();
        Window::Terminate();
    }

    // The screen point of a client point of the window.
    POINTL Screen(LONG clientX, LONG clientY) const
    {
        POINT point{clientX, clientY};
        ClientToScreen(m_Handle, &point);
        return POINTL{point.x, point.y};
    }

    // A target whose sink records each event and answers `takes`. The caller holds its one reference.
    FileDropTarget_Win32* MakeTarget(bool takes)
    {
        return Microsoft::WRL::Make<FileDropTarget_Win32>(m_Handle,
                                                          [this, takes](const FileDragEvent& event)
                                                          {
                                                              m_Events.push_back(event);
                                                              return takes;
                                                          })
            .Detach();
    }

    OleSession m_Ole;
    Window m_Window;
    HWND m_Handle = nullptr;
    std::vector<FileDragEvent> m_Events;
};

const std::vector<std::wstring> kFiles{L"C:\\Drop\\rock.png", L"C:\\Drop\\caf\u00e9 notes.txt"};

std::vector<std::filesystem::path> Paths(const std::vector<std::wstring>& names)
{
    return {names.begin(), names.end()};
}

// True when the calling thread is in a single-threaded COM apartment, which OleInitialize enters.
bool InSingleThreadedApartment()
{
    APTTYPE type{};
    APTTYPEQUALIFIER qualifier{};
    if (FAILED(CoGetApartmentType(&type, &qualifier)))
        return false;
    return type == APTTYPE_STA || type == APTTYPE_MAINSTA;
}

// Whether a system drop target is registered on the window. Call it in an OLE apartment.
bool HasRegisteredDropTarget(HWND handle)
{
    const Microsoft::WRL::ComPtr<FileDropTarget_Win32> probe =
        Microsoft::WRL::Make<FileDropTarget_Win32>(handle, FileDropTarget_Win32::Sink{});
    const HRESULT registered = RegisterDragDrop(handle, probe.Get());
    if (SUCCEEDED(registered))
        RevokeDragDrop(handle);
    return registered == DRAGDROP_E_ALREADYREGISTERED;
}

bool TakeEveryStep(const FileDragEvent&)
{
    return true;
}

// Hidden windows with no OLE apartment of the test's own, so the window's own registration shows.
class WindowFileDropRegistrationTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_FALSE(InSingleThreadedApartment()) << "an earlier test left this thread in an OLE apartment";
        ASSERT_TRUE(Window::Initialize());
        m_Desc.Title = "File drop registration test (hidden)";
        m_Desc.Width = 120;
        m_Desc.Height = 90;
        m_Desc.StartHidden = true;
    }
    void TearDown() override
    {
        m_Window.Destroy();
        Window::Terminate();
    }
    HWND Handle() const { return glfwGetWin32Window(m_Window.GetGLFWHandle()); }

    WindowDesc m_Desc;
    Window m_Window;
};
} // namespace

TEST_F(WindowFileDropRegistrationTest, AWindowWithNoHandlerEntersNoOleApartmentAndTakesNoDropMessage)
{
    ASSERT_TRUE(m_Window.Create(m_Desc));
    EXPECT_FALSE(InSingleThreadedApartment()) << "a window that takes no files put the thread in an OLE apartment";
    EXPECT_EQ(GetWindowLongPtrW(Handle(), GWL_EXSTYLE) & WS_EX_ACCEPTFILES, 0)
        << "the window still takes WM_DROPFILES, which reports only the release";
}

TEST_F(WindowFileDropRegistrationTest, TheFirstHandlerRegistersTheDropTargetAndDestroyRevokesIt)
{
    ASSERT_TRUE(m_Window.Create(m_Desc));
    m_Window.SetFileDragHandler(&TakeEveryStep);
    ASSERT_TRUE(InSingleThreadedApartment()) << "the handler did not start OLE on the window's thread";
    EXPECT_TRUE(HasRegisteredDropTarget(Handle())) << "the handler registered no system drop target";

    m_Window.Destroy();
    EXPECT_FALSE(InSingleThreadedApartment()) << "Destroy left the thread in the window's OLE apartment";
}

TEST_F(WindowFileDropRegistrationTest, AHandlerSetBeforeCreateRegistersAtCreate)
{
    m_Window.SetFileDragHandler(&TakeEveryStep);
    ASSERT_TRUE(m_Window.Create(m_Desc));
    ASSERT_TRUE(InSingleThreadedApartment());
    EXPECT_TRUE(HasRegisteredDropTarget(Handle()));
}

TEST_F(WindowFileDropRegistrationTest, AnEmptyHandlerRevokesTheDropTarget)
{
    ASSERT_TRUE(m_Window.Create(m_Desc));
    m_Window.SetFileDragHandler(&TakeEveryStep);
    m_Window.SetFileDragHandler({});
    EXPECT_FALSE(InSingleThreadedApartment()) << "an empty handler left the window's OLE apartment entered";
}

TEST_F(FileDropTargetTest, AFileListRaisesEnterOverAndDropWithItsPathsAtClientPoints)
{
    FileDropTarget_Win32* target = MakeTarget(true);
    FakeDataObject files(kFiles);

    DWORD effect = kAnyEffect;
    EXPECT_EQ(target->DragEnter(&files, MK_LBUTTON, Screen(10, 20), &effect), S_OK);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_COPY));
    effect = kAnyEffect;
    EXPECT_EQ(target->DragOver(MK_LBUTTON, Screen(30, 40), &effect), S_OK);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_COPY));
    effect = kAnyEffect;
    EXPECT_EQ(target->Drop(&files, 0, Screen(31, 42), &effect), S_OK);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_COPY));
    target->Release();

    ASSERT_EQ(m_Events.size(), 3u);
    EXPECT_EQ(m_Events[0].Phase, FileDragPhase::Enter);
    EXPECT_EQ(m_Events[0].Paths, Paths(kFiles));
    EXPECT_EQ(m_Events[0].Position.x, 10.0f);
    EXPECT_EQ(m_Events[0].Position.y, 20.0f);
    EXPECT_EQ(m_Events[1].Phase, FileDragPhase::Over);
    EXPECT_EQ(m_Events[1].Position.x, 30.0f);
    EXPECT_EQ(m_Events[1].Position.y, 40.0f);
    EXPECT_EQ(m_Events[2].Phase, FileDragPhase::Drop);
    EXPECT_EQ(m_Events[2].Paths, Paths(kFiles));
    EXPECT_EQ(m_Events[2].Position.x, 31.0f);
    EXPECT_EQ(m_Events[2].Position.y, 42.0f);
}

TEST_F(FileDropTargetTest, TheCopyCursorShowsOnlyWhereTheWindowTakesTheFiles)
{
    FileDropTarget_Win32* target = MakeTarget(false);
    FakeDataObject files(kFiles);

    DWORD effect = kAnyEffect;
    target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    effect = kAnyEffect;
    target->DragOver(MK_LBUTTON, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    effect = kAnyEffect;
    target->Drop(&files, 0, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->Release();

    EXPECT_EQ(m_Events.size(), 3u) << "a step the window refuses must still reach it, so its frame can follow";
}

TEST_F(FileDropTargetTest, ADragOfSomethingThatIsNotAFileListRaisesNothingAndIsRefused)
{
    FileDropTarget_Win32* target = MakeTarget(true);
    FakeDataObject text({});

    DWORD effect = kAnyEffect;
    target->DragEnter(&text, MK_LBUTTON, Screen(5, 5), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    effect = kAnyEffect;
    target->DragOver(MK_LBUTTON, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->DragLeave();
    target->DragEnter(&text, MK_LBUTTON, Screen(5, 5), &effect);
    effect = kAnyEffect;
    target->Drop(&text, 0, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->Release();

    EXPECT_TRUE(m_Events.empty()) << "a drag that holds no file list raised an event";
}

TEST_F(FileDropTargetTest, ASourceThatForbidsACopyIsRefused)
{
    FileDropTarget_Win32* target = MakeTarget(true);
    FakeDataObject files(kFiles);

    DWORD effect = DROPEFFECT_MOVE;
    target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->Release();

    EXPECT_TRUE(m_Events.empty()) << "a drag that only allows a move began a session; the editor only copies";
}

TEST_F(FileDropTargetTest, ALeaveEndsTheDragAndNothingFollowsIt)
{
    FileDropTarget_Win32* target = MakeTarget(true);
    FakeDataObject files(kFiles);

    DWORD effect = kAnyEffect;
    target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect);
    target->DragLeave();
    effect = kAnyEffect;
    target->DragOver(MK_LBUTTON, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->DragLeave();
    target->Drop(&files, 0, Screen(6, 6), &effect);
    target->Release();

    ASSERT_EQ(m_Events.size(), 2u);
    EXPECT_EQ(m_Events[0].Phase, FileDragPhase::Enter);
    EXPECT_EQ(m_Events[1].Phase, FileDragPhase::Leave);
}

TEST_F(FileDropTargetTest, ADisconnectedTargetRaisesNothing)
{
    FileDropTarget_Win32* target = MakeTarget(true);
    FakeDataObject files(kFiles);

    DWORD effect = kAnyEffect;
    target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect);
    target->Disconnect();
    effect = kAnyEffect;
    target->DragOver(MK_LBUTTON, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->Drop(&files, 0, Screen(6, 6), &effect);
    effect = kAnyEffect;
    target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    target->Release();

    ASSERT_EQ(m_Events.size(), 1u) << "a disconnected target raised an event";
    EXPECT_EQ(m_Events[0].Phase, FileDragPhase::Enter);
}

TEST_F(FileDropTargetTest, AReleaseFromInsideADropFreesTheTargetAtTheLastRelease)
{
    FakeDataObject files(kFiles);
    FileDropTarget_Win32* target = nullptr;
    int drops = 0;
    // The window's reference, released from inside the drop as a window closed by its drop handler does.
    target = Microsoft::WRL::Make<FileDropTarget_Win32>(m_Handle,
                                                        [&target, &drops](const FileDragEvent& event)
                                                        {
                                                            if (event.Phase != FileDragPhase::Drop)
                                                                return true;
                                                            ++drops;
                                                            target->Disconnect();
                                                            target->Release();
                                                            return true;
                                                        })
                 .Detach();
    // The caller's reference, as OLE holds one during a call.
    target->AddRef();

    DWORD effect = kAnyEffect;
    target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect);
    effect = kAnyEffect;
    EXPECT_EQ(target->Drop(&files, 0, Screen(6, 6), &effect), S_OK);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_COPY));
    EXPECT_EQ(drops, 1);
    EXPECT_EQ(target->Release(), 0u) << "the target was not freed at its last release";
}

TEST_F(FileDropTargetTest, AHandlerThatThrowsRefusesTheDragAndEndsIt)
{
    FileDropTarget_Win32* target = Microsoft::WRL::Make<FileDropTarget_Win32>(
                                       m_Handle,
                                       [this](const FileDragEvent& event) -> bool
                                       {
                                           m_Events.push_back(event);
                                           if (event.Phase == FileDragPhase::Enter)
                                               throw std::runtime_error("the handler failed");
                                           return true;
                                       })
                                       .Detach();
    FakeDataObject files(kFiles);

    DWORD effect = kAnyEffect;
    EXPECT_EQ(target->DragEnter(&files, MK_LBUTTON, Screen(5, 5), &effect), S_OK);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    effect = kAnyEffect;
    target->DragOver(MK_LBUTTON, Screen(6, 6), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE)) << "the drag went on after its handler failed";
    target->Release();

    ASSERT_EQ(m_Events.size(), 2u);
    EXPECT_EQ(m_Events[0].Phase, FileDragPhase::Enter);
    EXPECT_EQ(m_Events[1].Phase, FileDragPhase::Leave) << "the window got no Leave to end what the Enter began";
}

TEST_F(FileDropTargetTest, AListLongerThanTheBoundIsRefusedAndOneAtTheBoundIsTaken)
{
    std::vector<std::wstring> atTheBound;
    for (UINT index = 0; index < FileDropTarget_Win32::kMaxFiles; ++index)
        atTheBound.push_back(L"C:\\Drop\\file" + std::to_wstring(index) + L".txt");
    std::vector<std::wstring> overTheBound = atTheBound;
    overTheBound.push_back(L"C:\\Drop\\one-more.txt");
    FileDropTarget_Win32* target = MakeTarget(true);

    FakeDataObject tooMany(overTheBound);
    DWORD effect = kAnyEffect;
    target->DragEnter(&tooMany, MK_LBUTTON, Screen(5, 5), &effect);
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_NONE));
    EXPECT_TRUE(m_Events.empty()) << "a list over the bound began a drag";
    target->DragLeave();

    FakeDataObject enough(atTheBound);
    effect = kAnyEffect;
    target->DragEnter(&enough, MK_LBUTTON, Screen(5, 5), &effect);
    target->Release();
    EXPECT_EQ(effect, static_cast<DWORD>(DROPEFFECT_COPY));
    ASSERT_EQ(m_Events.size(), 1u);
    EXPECT_EQ(m_Events[0].Paths.size(), static_cast<size_t>(FileDropTarget_Win32::kMaxFiles));
}
