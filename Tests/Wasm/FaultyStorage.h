#pragma once

#include <cstddef>
#include <functional>
#include <utility>

/// A storage of WASMFS in memory that fails as a browser's storage can, with the codes of StorageErrors_Web.js. An open
/// file that another one replaces gives no more bytes, as in Chromium and Firefox.
class FaultyStorage
{
public:
    static constexpr std::size_t kUnlimited = static_cast<std::size_t>(-1);

    /// Mounts it as the folder `mountPoint`. WASMFS keeps a storage until the program ends.
    static FaultyStorage& Mount(const char* mountPoint);

    /// The bytes that its files can hold together. A write past them is refused.
    void SetCapacity(std::size_t bytes) { m_Capacity = bytes; }

    /// The bytes that can be read from the start of each file. A read past them is refused.
    void SetReadableBytes(std::size_t bytes) { m_ReadableBytes = bytes; }

    /// Runs `work` one time, before the next read of a file: after its open and the look at its size.
    void RunBeforeTheNextRead(std::function<void()> work) { m_BeforeTheNextRead = std::move(work); }

    /// Runs `work` one time, at the start of the next move.
    void RunAtTheNextMove(std::function<void()> work) { m_AtTheNextMove = std::move(work); }

    /// Refuses each move, as the browser does while something else writes to the file.
    void SetRefusesMoves(bool refuses) { m_RefusesMoves = refuses; }

    /// An open file that another one replaces reads on in the new one, as in Safari.
    void SetReadsOnInTheNewFile(bool readsOn) { m_ReadsOnInTheNewFile = readsOn; }

    /// Each of the next `moves` moves removes its target and then fails, as Firefox's does on an error between its two
    /// steps.
    void SetMovesHalfDone(int moves) { m_MovesHalfDone = moves; }

protected:
    FaultyStorage() = default;
    ~FaultyStorage() = default;

    std::size_t m_Capacity = kUnlimited;
    std::size_t m_ReadableBytes = kUnlimited;
    std::size_t m_Used = 0;
    bool m_RefusesMoves = false;
    bool m_ReadsOnInTheNewFile = false;
    int m_MovesHalfDone = 0;
    std::function<void()> m_BeforeTheNextRead;
    std::function<void()> m_AtTheNextMove;
};
