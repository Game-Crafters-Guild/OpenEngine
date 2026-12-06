#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::AssetCore
{

/// Cached fingerprint for a previously-observed file, captured during a
/// warm-start snapshot and used by the asset registry's reconcile pass to
/// skip stat'ing files whose (mtime, size, fileId) match the snapshot.
///
/// Lives in AssetCore (not AssetDatabase) so AssetRegistry.h can expose
/// the type in its public API without forcing every consumer of
/// AssetRegistry.h to link the AssetDatabase module. Its static functions make
/// the Hash value, so the registry and the store reconciler share one plan, read and fold.
struct SnapshotFingerprint
{
    /// A range of a file that Hash reads: Bytes bytes at Offset.
    struct Sample
    {
        uint64_t Offset = 0;
        uint64_t Bytes = 0;
    };

    /// The registry's scan: a file of at most this size takes the prefix form, a larger file the five samples.
    static constexpr int64_t kScanPrefixFormMaxFileBytes = 256 * 1024;
    /// The store reconciler's limit between the same two forms.
    static constexpr int64_t kReconcilePrefixFormMaxFileBytes = 16 * 1024 * 1024;

    /**
     * @brief The ranges of a file of `size` bytes that Hash reads: the first min(size, 64 KiB) bytes when size is at
     * most prefixFormMaxFileBytes, else 4 KiB at 0, size / 4, size / 2, 3 * size / 4 and size - 4 KiB.
     */
    static std::vector<Sample> HashSamples(int64_t size, int64_t prefixFormMaxFileBytes);

    /**
     * @brief Hash of a file of `size` bytes, from the bytes read at HashSamples(size, prefixFormMaxFileBytes) in that
     * order. A read shorter than its range gives a shorter span.
     */
    static std::string FoldHash(int64_t size, int64_t prefixFormMaxFileBytes,
                                std::span<const std::span<const uint8_t>> samples);

    /// Hash of the file at path with `size` bytes, read at HashSamples; empty when the file does not open.
    static std::string ReadHash(const std::filesystem::path& path, int64_t size, int64_t prefixFormMaxFileBytes);

    int64_t Mtime = 0;
    int64_t Size = 0;
    std::string FileId;
    std::string Hash; // Cached content hash; reuse if stat-confirm passes.
    // True when the asset store held a row for this path when the snapshot loaded.
    // The warm-start scan skips a file with this mtime and size only when it is true.
    bool StoreHadRowAtLoad = false;
    // FNV-1a-64 of every byte of the file at this Mtime, Size and FileId (AssetRegistry::TryGetWholeFileHash).
    // Empty when no load asked for it.
    std::optional<uint64_t> WholeFileHash;
};

} // namespace GameEngine::AssetCore
