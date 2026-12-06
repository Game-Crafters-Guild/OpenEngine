#pragma once

#include "Platform/FileDragEvent.h"

#include <filesystem>
#include <functional>
#include <vector>

#include <windows.h>
#include <ole2.h>
#include <wrl/implements.h>

namespace GameEngine::Platform
{

/// The system drop target of one window, made with Microsoft::WRL::Make. It turns a drag of a file list
/// from another program into FileDragEvent steps; a drag that holds no file list raises no event and is
/// refused.
class FileDropTarget_Win32 final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDropTarget>
{
  public:
    /// Answers whether the window takes the files at the event's position. The answer of Leave is not read.
    using Sink = std::function<bool(const FileDragEvent&)>;
    /// The most files that one drag takes; a longer list is refused. The handler checks every path on the
    /// main thread, and a list from another program has no bound of its own.
    static constexpr UINT kMaxFiles = 1024;

    /// @param window The window whose client area the event positions are relative to.
    /// @param sink Receives every step.
    FileDropTarget_Win32(HWND window, Sink sink);

    /// Drops the sink. Every call after it raises no event and refuses the drag. Every member runs on the
    /// window's thread, a single-threaded apartment.
    void Disconnect();

    IFACEMETHODIMP DragEnter(IDataObject* data, DWORD keyState, POINTL point, DWORD* effect) override;
    IFACEMETHODIMP DragOver(DWORD keyState, POINTL point, DWORD* effect) override;
    IFACEMETHODIMP DragLeave() override;
    IFACEMETHODIMP Drop(IDataObject* data, DWORD keyState, POINTL point, DWORD* effect) override;

  private:
    /// The file list (CF_HDROP) of `data`; empty when it holds none.
    static std::vector<std::filesystem::path> ReadFileList(IDataObject* data);
    /// An event of `phase` at the screen point, in the window's client coordinates.
    FileDragEvent EventAtScreenPoint(FileDragPhase phase, POINTL screenPoint) const;
    /// Sends the event to the sink and returns its answer. The OLE caller holds a reference for the call, so a
    /// sink that releases the window's reference leaves this target alive until the call returns.
    /// A sink that throws refuses the rest of the drag, and gets a Leave to end what the failed step began.
    bool Raise(const FileDragEvent& event);
    static void RaiseLeaveAfterFailure(const Sink& sink);

    HWND m_Window = nullptr;
    Sink m_Sink;
    // True from the Enter of a file list that allows a copy until its Leave or its Drop.
    bool m_DraggingFiles = false;
};

} // namespace GameEngine::Platform
