#include "FaultyStorage.h"

// The private headers of WASMFS (system/lib/wasmfs).
#include "backend.h"
#include "memory_backend.h"
#include "wasmfs.h"

#include <emscripten/wasmfs.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

class StoredFile;
class StoredFolder;

class Storage final : public wasmfs::Backend, public FaultyStorage
{
public:
    std::shared_ptr<wasmfs::DataFile> createFile(mode_t mode) override;
    std::shared_ptr<wasmfs::Directory> createDirectory(mode_t mode) override;
    std::shared_ptr<wasmfs::Symlink> createSymlink(std::string target) override
    {
        return std::make_shared<wasmfs::MemorySymlink>(target, this);
    }

    bool RefusesMoves() const { return m_RefusesMoves; }
    std::size_t ReadableBytes() const { return m_ReadableBytes; }
    bool TakesAMoveHalfDone() { return m_MovesHalfDone > 0 && m_MovesHalfDone-- > 0; }

    bool ReadsOnInTheNewFile() const { return m_ReadsOnInTheNewFile; }

    void PrepareRead()
    {
        if (const std::function<void()> work = std::exchange(m_BeforeTheNextRead, nullptr))
            work();
    }

    void PrepareMove()
    {
        if (const std::function<void()> work = std::exchange(m_AtTheNextMove, nullptr))
            work();
    }

    // Changes the size of a file; false when the storage has no room for it.
    bool Resize(std::vector<uint8_t>& bytes, std::size_t size)
    {
        const std::size_t used = m_Used - bytes.size() + size;
        if (size > bytes.size() && used > m_Capacity)
            return false;
        m_Used = used;
        bytes.resize(size);
        return true;
    }
};

class StoredFile final : public wasmfs::DataFile
{
public:
    StoredFile(mode_t mode, Storage& storage) : DataFile(mode, &storage), m_Storage(storage) {}
    ~StoredFile() override { m_Storage.Resize(m_Bytes, 0); }

    void SetReplacedBy(std::shared_ptr<StoredFile> file)
    {
        m_IsReplaced = true;
        m_NewFile = std::move(file);
    }

    void SetRemoved()
    {
        // The folder keeps the entry, so the next half-done move meets the same file.
        if (std::exchange(m_IsRemoved, true))
            return;
        m_SizeOfRemoved = static_cast<off_t>(m_Bytes.size());
        m_Storage.Resize(m_Bytes, 0);
    }

private:
    int open(wasmfs::oflags_t) override
    {
        if (m_IsRemoved && m_Opens == 0)
            return -EIO;
        ++m_Opens;
        return 0;
    }
    int close() override
    {
        --m_Opens;
        return 0;
    }
    int flush() override { return 0; }
    // An open file keeps the size that the browser gave at its open.
    off_t getSize() override
    {
        if (m_IsRemoved)
            return m_Opens > 0 ? m_SizeOfRemoved : -EIO;
        return static_cast<off_t>(m_Bytes.size());
    }
    int setSize(off_t size) override
    {
        return m_Storage.Resize(m_Bytes, static_cast<std::size_t>(size)) ? 0 : -ENOSPC;
    }

    ssize_t read(uint8_t* out, std::size_t length, off_t offset) override
    {
        m_Storage.PrepareRead();
        // A browser reads no byte of an empty file, so it does not see that the file is gone.
        if (m_IsRemoved)
            return m_SizeOfRemoved == 0 ? 0 : -EIO;
        if (m_IsReplaced && !m_Storage.ReadsOnInTheNewFile())
            return -EIO;
        const std::vector<uint8_t>& bytes = m_IsReplaced ? m_NewFile->m_Bytes : m_Bytes;
        const std::size_t begin = std::min(static_cast<std::size_t>(offset), bytes.size());
        const std::size_t count = std::min(length, bytes.size() - begin);
        if (begin + count > m_Storage.ReadableBytes())
            return -EIO;
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(begin), count, out);
        return static_cast<ssize_t>(count);
    }

    ssize_t write(const uint8_t* bytes, std::size_t length, off_t offset) override
    {
        const std::size_t begin = static_cast<std::size_t>(offset);
        if (begin + length > m_Bytes.size() && !m_Storage.Resize(m_Bytes, begin + length))
            return -ENOSPC;
        std::copy_n(bytes, length, m_Bytes.begin() + offset);
        return static_cast<ssize_t>(length);
    }

    Storage& m_Storage;
    std::vector<uint8_t> m_Bytes;
    std::shared_ptr<StoredFile> m_NewFile;
    int m_Opens = 0;
    off_t m_SizeOfRemoved = 0;
    bool m_IsReplaced = false;
    bool m_IsRemoved = false;
};

class StoredFolder final : public wasmfs::MemoryDirectory
{
public:
    StoredFolder(mode_t mode, Storage& storage) : MemoryDirectory(mode, &storage), m_Storage(storage) {}

private:
    int insertMove(const std::string& name, std::shared_ptr<wasmfs::File> file) override
    {
        m_Storage.PrepareMove();
        if (m_Storage.RefusesMoves())
            return -EACCES;
        const std::shared_ptr<wasmfs::File> child = getChild(name);
        StoredFile* const replaced =
            child && child->is<wasmfs::DataFile>() ? static_cast<StoredFile*>(child.get()) : nullptr;
        // The folder keeps the entry of a removed file, as WASMFS does after a move that the browser fails.
        if (m_Storage.TakesAMoveHalfDone())
        {
            if (replaced)
                replaced->SetRemoved();
            return -EIO;
        }
        if (replaced)
            replaced->SetReplacedBy(std::static_pointer_cast<StoredFile>(file));
        return MemoryDirectory::insertMove(name, std::move(file));
    }

    Storage& m_Storage;
};

std::shared_ptr<wasmfs::DataFile> Storage::createFile(mode_t mode)
{
    return std::make_shared<StoredFile>(mode, *this);
}

std::shared_ptr<wasmfs::Directory> Storage::createDirectory(mode_t mode)
{
    return std::make_shared<StoredFolder>(mode, *this);
}

} // namespace

FaultyStorage& FaultyStorage::Mount(const char* mountPoint)
{
    auto owned = std::make_unique<Storage>();
    Storage& storage = *owned;
    constexpr mode_t kAllMayUse = 0777;
    const wasmfs::backend_t backend = wasmfs::wasmFS.addBackend(std::move(owned));
    // The public header has a name of its own for the same pointer.
    wasmfs_create_directory(mountPoint, kAllMayUse, reinterpret_cast<::backend_t>(backend));
    return storage;
}
