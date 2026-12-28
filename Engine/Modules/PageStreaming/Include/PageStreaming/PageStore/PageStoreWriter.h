#pragma once

#include "PageStreaming/PageStore/PageStoreFormat.h"

#include <cstdio>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
class ByteBuffer;
}

namespace GameEngine::PageStreaming
{

struct EncodedPage;

/// Writes one page store, a page at a time in any order, then publishes it whole.
///
/// The store is assembled in a temporary sibling of its target and put in place by rename in
/// Finish, so a reader never opens a partial store. A writer destroyed before Finish abandons the
/// store (Abandon). WritePage and ReadPage may be called from any number of threads at once;
/// Create, OpenForPatch, AddPresentPages, Finish and Abandon from one thread with no page call in flight.
class PageStoreWriter
{
public:
    PageStoreWriter() = default;
    ~PageStoreWriter();

    PageStoreWriter(const PageStoreWriter&) = delete;
    PageStoreWriter& operator=(const PageStoreWriter&) = delete;

    /// Starts a new store with `layout` (MakePageStoreLayout) for `target`. Every present page must
    /// be written before Finish; pages go into the file in the order they are written. Returns an empty string, else the reason.
    std::string Create(const std::filesystem::path& target, PageStoreLayout layout);

    /// Rewrites the store at `existing` (validated layout `layout`) as `target` under the key in `layout.Header`,
    /// by rename, not copy: a page not written keeps its bytes. Pages that `layout` adds (AddPresentPages) are
    /// written before Finish. A patch abandoned before a write reaches the old store's bytes puts the old store
    /// back at `existing`, byte for byte; after such a write it discards the store. Returns an empty string, else
    /// the reason.
    std::string OpenForPatch(const std::filesystem::path& existing, const std::filesystem::path& target,
                             PageStoreLayout layout);

    /// Adds the pages of `added` (in any order; a page the store holds is skipped) to the store being
    /// written, unwritten, and moves the pages under the longer index to the end of the store. Not while
    /// a page call runs. Returns an empty string, else the reason (an address outside the store, a failed
    /// move); the store is abandoned then (Abandon).
    std::string AddPresentPages(std::span<const PageAddress> added);

    const PageStoreLayout& Layout() const { return m_Layout; }

    /// Writes a present page's bytes and records its entry. A page keeps its place in the file while
    /// its size does; a first write, or one that changes the size, appends. False on an absent or
    /// out-of-store address, bytes that do not match the store's format and the page's flags, or an
    /// I/O failure.
    bool WritePage(const PageAddress& address, const EncodedPage& page);

    /// Reads back the stored bytes and the entry of a present page already written (or kept by a
    /// patch). False, with `outBytes` empty, when the page is absent, not written yet
    /// (`outEntry.Offset` 0) or the read fails.
    bool ReadPage(const PageAddress& address, ByteBuffer& outBytes, PageIndexEntry& outEntry) const;

    /// Writes the header and index and publishes the store at its target. Returns an empty
    /// string, else the reason (the temporary file is removed).
    std::string Finish();

    /// Drops the store being written and removes its temporary file, or puts back the store a patch kept whole.
    void Abandon();

private:
    friend class PageStoreAccess;
    // Enables or disables recording the pages WritePage writes with new or changed bytes.
    void TrackUncommitted(bool track);
    // Moves the recorded uncommitted pages into `out` and clears the list.
    void TakeUncommitted(std::vector<PageAddress>& out);

    /// Moves the pages under the index of m_Layout to the end of the store. False on an I/O failure.
    bool MovePagesUnderHead();
    /// Cuts the moved-aside file to the old store's size and renames it back to m_Existing. A failure is in the log.
    void PutBackKeptStore();
    bool WriteAt(uint64 offset, const void* data, std::size_t bytes);
    bool WriteAtLocked(uint64 offset, const void* data, std::size_t bytes);
    bool ReadAt(uint64 offset, void* data, std::size_t bytes);
    bool ReadAtLocked(uint64 offset, void* data, std::size_t bytes) const;

    std::filesystem::path m_Target;
    std::filesystem::path m_Temp;
    std::FILE* m_File = nullptr;
    // One file position: every seek + transfer holds it, and every write of an entry's fields.
    mutable std::mutex m_FileMutex;
    PageStoreLayout m_Layout;
    uint64 m_End = 0; // the file's end: where the next appended page goes; under m_FileMutex
    // Where an abandoned patch puts the old store back, and the old store's size. Empty when there is no old
    // store, or once a write reaches below m_KeptBytes; under m_FileMutex.
    std::filesystem::path m_Existing;
    uint64 m_KeptBytes = 0;
    bool m_Failed = false;
    bool m_TrackUncommitted = false;
    std::vector<PageAddress> m_Uncommitted; // written with new or changed bytes since TakeUncommitted; under m_FileMutex
};

} // namespace GameEngine::PageStreaming
