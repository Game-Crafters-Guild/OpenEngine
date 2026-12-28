#include "Platform/Trash.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

namespace GameEngine::Platform
{

namespace
{
using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

// What the shell does with one item. Without a question the system deletes for good what no Recycle Bin takes, as on a
// network drive, and calls that a success. The sink stops such a delete before it starts.
class RecycleOnly final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IFileOperationProgressSink>
{
  public:
    explicit RecycleOnly(std::filesystem::path path) : m_Path(std::move(path)) {}

    // Empty when the operation ended before this item.
    std::optional<TrashResult> GetResult() const { return m_Result; }

    IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override
    {
        if ((flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) != 0)
            return S_OK;
        m_Result = TrashResult::NoTrash;
        return E_ABORT; // ends the operation, also for the items after this one
    }
    IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT result, IShellItem* recycled) override
    {
        if (m_Result == TrashResult::NoTrash)
            return S_OK;
        if (FAILED(result))
            Logger::Log::Warning("Platform: the Recycle Bin did not take '{}' (0x{:08x})", PathToNativeUtf8(m_Path),
                                 static_cast<unsigned>(result));
        m_Result = FAILED(result) ? TrashResult::Failed
                   : recycled     ? TrashResult::Moved
                                  : TrashResult::DeletedForGood;
        return S_OK;
    }

    IFACEMETHODIMP StartOperations() override { return S_OK; }
    IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override
    {
        return S_OK;
    }
    IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override
    {
        return S_OK;
    }
    IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override
    {
        return S_OK;
    }
    IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    IFACEMETHODIMP ResetTimer() override { return S_OK; }
    IFACEMETHODIMP PauseTimer() override { return S_OK; }
    IFACEMETHODIMP ResumeTimer() override { return S_OK; }

  private:
    std::filesystem::path m_Path;
    std::optional<TrashResult> m_Result;
};

struct Item
{
    std::filesystem::path Path;   // full, with backslashes: the shell reads no other form
    std::filesystem::path Volume; // decides whether there is a Recycle Bin
    TrashResult* Result;
};

// The volume that has `path`, a full path. Windows names the drive of a link in the path, not of its target, so the
// links in the folder are read first. The last name can be a link that is an item of its own.
std::filesystem::path VolumeOf(const std::filesystem::path& path)
{
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::canonical(path.parent_path(), ec);
    const std::filesystem::path& place = ec ? path : folder;
    std::array<wchar_t, MAX_PATH + 1> volume{};
    return GetVolumePathNameW(place.c_str(), volume.data(), static_cast<DWORD>(volume.size()))
               ? std::filesystem::path(volume.data())
               : place.root_path();
}

// Moves the items of one volume in one operation. The shell decides one time for all items of an operation whether they
// have a Recycle Bin, and one item without a bin makes that a no. So items of two volumes must not share an operation.
void RecycleOnOneVolume(std::span<const Item> items)
{
    ComPtr<IFileOperation> operation;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation))) ||
        FAILED(operation->SetOperationFlags(FOF_ALLOWUNDO | FOF_NO_UI)))
        return;

    std::vector<ComPtr<RecycleOnly>> sinks;
    sinks.reserve(items.size());
    for (const Item& item : items)
    {
        sinks.push_back(Make<RecycleOnly>(item.Path));
        ComPtr<IShellItem> shellItem;
        if (sinks.back() && SUCCEEDED(SHCreateItemFromParsingName(item.Path.c_str(), nullptr, IID_PPV_ARGS(&shellItem))))
            (void)operation->DeleteItem(shellItem.Get(), sinks.back().Get());
    }
    (void)operation->PerformOperations(); // reports a success also for items that stay

    const auto resultOf = [](const ComPtr<RecycleOnly>& sink)
    { return sink ? sink->GetResult() : std::optional<TrashResult>(); };
    const bool hasTrash = std::ranges::none_of(sinks, [&resultOf](const ComPtr<RecycleOnly>& sink)
                                               { return resultOf(sink) == TrashResult::NoTrash; });
    for (std::size_t index = 0; index < items.size(); ++index)
    {
        TrashResult result =
            resultOf(sinks[index]).value_or(hasTrash ? TrashResult::Failed : TrashResult::NoTrash);
        // Only without an item in the bin: after a move, what is at the path is new.
        std::error_code ec;
        if (result == TrashResult::DeletedForGood &&
            std::filesystem::exists(std::filesystem::symlink_status(items[index].Path, ec)))
            result = TrashResult::Failed;
        *items[index].Result = result;
    }
}

void Recycle(std::span<const Item> items)
{
    // The shell deletes only from a single-threaded apartment.
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
        return;
    for (std::size_t begin = 0; begin < items.size();)
    {
        const auto rest = items.subspan(begin);
        const auto end = std::ranges::find_if(
            rest, [&rest](const Item& item)
            { return item.Volume != rest.front().Volume; });
        const std::size_t count = static_cast<std::size_t>(end - rest.begin());
        RecycleOnOneVolume(rest.first(count));
        begin += count;
    }
    CoUninitialize();
}
} // namespace

std::vector<TrashResult> MoveToTrash(std::span<const std::filesystem::path> paths)
{
    std::vector<TrashResult> results(paths.size(), TrashResult::Failed);
    std::vector<Item> items;
    items.reserve(paths.size());
    for (std::size_t index = 0; index < paths.size(); ++index)
    {
        std::error_code ec;
        std::filesystem::path full = std::filesystem::absolute(paths[index], ec).lexically_normal().make_preferred();
        if (paths[index].empty() || ec)
            continue;
        std::filesystem::path volume = VolumeOf(full);
        items.push_back({std::move(full), std::move(volume), &results[index]});
    }
    std::ranges::stable_sort(items, {}, &Item::Volume);
    // A thread of its own, so the caller can have any apartment and gets no window message in the middle of its work.
    if (!items.empty())
        std::thread(Recycle, std::span<const Item>(items)).join();
    return results;
}

} // namespace GameEngine::Platform
