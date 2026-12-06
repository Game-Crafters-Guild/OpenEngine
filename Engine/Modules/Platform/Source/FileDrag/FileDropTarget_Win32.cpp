#include "FileDrag/FileDropTarget_Win32.h"

#include "Logger/Logger.h"

#include <shellapi.h>

#include <string>
#include <utility>

namespace GameEngine::Platform
{
namespace
{
// The file index that makes DragQueryFileW return the number of files.
constexpr UINT kQueryFileCount = 0xFFFFFFFF;
} // namespace

FileDropTarget_Win32::FileDropTarget_Win32(HWND window, Sink sink) : m_Window(window), m_Sink(std::move(sink)) {}

void FileDropTarget_Win32::Disconnect()
{
    m_Sink = nullptr;
    m_DraggingFiles = false;
}

HRESULT STDMETHODCALLTYPE FileDropTarget_Win32::DragEnter(IDataObject* data, DWORD, POINTL point, DWORD* effect)
{
    if (!effect)
        return E_INVALIDARG;
    const DWORD allowed = *effect;
    *effect = DROPEFFECT_NONE;
    m_DraggingFiles = false;
    // The editor copies dropped files and never moves them, so a source that forbids a copy is refused.
    if (!m_Sink || !data || (allowed & DROPEFFECT_COPY) == 0)
        return S_OK;
    FileDragEvent event = EventAtScreenPoint(FileDragPhase::Enter, point);
    event.Paths = ReadFileList(data);
    if (event.Paths.empty())
        return S_OK;
    m_DraggingFiles = true;
    if (Raise(event))
        *effect = DROPEFFECT_COPY;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FileDropTarget_Win32::DragOver(DWORD, POINTL point, DWORD* effect)
{
    if (!effect)
        return E_INVALIDARG;
    *effect = DROPEFFECT_NONE;
    if (!m_DraggingFiles)
        return S_OK;
    if (Raise(EventAtScreenPoint(FileDragPhase::Over, point)))
        *effect = DROPEFFECT_COPY;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FileDropTarget_Win32::DragLeave()
{
    if (!m_DraggingFiles)
        return S_OK;
    m_DraggingFiles = false;
    FileDragEvent event;
    event.Phase = FileDragPhase::Leave;
    Raise(event);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FileDropTarget_Win32::Drop(IDataObject* data, DWORD, POINTL point, DWORD* effect)
{
    if (!effect)
        return E_INVALIDARG;
    *effect = DROPEFFECT_NONE;
    if (!m_DraggingFiles)
        return S_OK;
    m_DraggingFiles = false;
    FileDragEvent event = EventAtScreenPoint(FileDragPhase::Drop, point);
    event.Paths = data ? ReadFileList(data) : std::vector<std::filesystem::path>{};
    if (event.Paths.empty())
    {
        // The list that the drag entered with is gone at the release: the session ends without a drop.
        FileDragEvent leave;
        leave.Phase = FileDragPhase::Leave;
        Raise(leave);
        return S_OK;
    }
    if (Raise(event))
        *effect = DROPEFFECT_COPY;
    return S_OK;
}

std::vector<std::filesystem::path> FileDropTarget_Win32::ReadFileList(IDataObject* data)
{
    std::vector<std::filesystem::path> paths;
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (FAILED(data->GetData(&format, &medium)))
        return paths;
    if (medium.tymed == TYMED_HGLOBAL && medium.hGlobal)
    {
        if (const auto drop = static_cast<HDROP>(GlobalLock(medium.hGlobal)))
        {
            const UINT count = DragQueryFileW(drop, kQueryFileCount, nullptr, 0);
            if (count > kMaxFiles)
            {
                Logger::Log::Warning("Window: a file drag from another program holds {} files, more than the {} "
                                     "that one drop takes; the drag is refused. Drag at most {} files at a time.",
                                     count, kMaxFiles, kMaxFiles);
                GlobalUnlock(medium.hGlobal);
                ReleaseStgMedium(&medium);
                return paths;
            }
            paths.reserve(count);
            std::wstring name;
            for (UINT index = 0; index < count; ++index)
            {
                const UINT length = DragQueryFileW(drop, index, nullptr, 0);
                if (length == 0)
                    continue;
                name.resize(length + 1);
                const UINT copied = DragQueryFileW(drop, index, name.data(), length + 1);
                name.resize(copied);
                if (!name.empty())
                    paths.emplace_back(name);
            }
            GlobalUnlock(medium.hGlobal);
        }
    }
    ReleaseStgMedium(&medium);
    return paths;
}

FileDragEvent FileDropTarget_Win32::EventAtScreenPoint(FileDragPhase phase, POINTL screenPoint) const
{
    POINT client{screenPoint.x, screenPoint.y};
    ScreenToClient(m_Window, &client);
    FileDragEvent event;
    event.Phase = phase;
    event.Position.x = static_cast<float>(client.x);
    event.Position.y = static_cast<float>(client.y);
    return event;
}

bool FileDropTarget_Win32::Raise(const FileDragEvent& event)
{
    const Sink sink = m_Sink;
    if (!sink)
        return false;
    try
    {
        return sink(event);
    }
    catch (...)
    {
        // An exception must not unwind through the system's frames of the drag.
        Logger::Log::Error("Window: the handler of a file drag from another program failed; the drag is refused");
    }
    m_DraggingFiles = false;
    if (event.Phase != FileDragPhase::Leave)
        RaiseLeaveAfterFailure(sink);
    return false;
}

void FileDropTarget_Win32::RaiseLeaveAfterFailure(const Sink& sink)
{
    FileDragEvent leave;
    leave.Phase = FileDragPhase::Leave;
    try
    {
        sink(leave);
    }
    catch (...)
    {
        // The failure is logged once, at the step that failed first.
    }
}

} // namespace GameEngine::Platform
