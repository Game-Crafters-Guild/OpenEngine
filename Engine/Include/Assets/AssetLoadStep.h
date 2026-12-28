#pragma once

#include "FileSystem/FileReadQueue.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"
#include <any>
#include <filesystem>
#include <optional>

namespace GameEngine
{

/// The most batches of reads that the steps of one load can name. The longest load reads four: a texture
/// whose cook key changed reads its source digest, its artifacts, its source bytes and the new artifacts.
inline constexpr size_t kMaxBatchesPerLoad = 4;

/// One read that a load step names. `Read` gives the range, the want and the retry rule; the load sets
/// `Read.Path` to point at `Path`.
struct AssetLoadFile
{
    std::filesystem::path Path;
    FileSystem::FileRead Read{.Bytes = FileSystem::FileRead::kToEnd};
};

/// What a load step asks for next: one batch of reads, or nothing, which starts the decode.
struct AssetLoadStep
{
    /// Read the asset's payload (the parser's ResolveReadPath) with the save window.
    bool ReadAsset = false;
    /// Other reads in the same batch, each read as named: a path may be named more than once, with other
    /// ranges or wants.
    Vector<AssetLoadFile> Files;

    bool NamesReads() const { return ReadAsset || !Files.empty(); }
};

/// AssetLoadState::Plan of a reload whose payload the live asset holds (AssetLoadState::HeldPayload): the decode
/// has nothing to do, and the asset keeps its payload.
struct KeepsHeldPayload
{
};

/// What the batches of one load read so far, and the parser's own data. Only the load's steps and
/// its decode use it, one at a time.
struct AssetLoadState
{
    /// The asset's payload, set when a batch read it.
    std::optional<ByteBuffer> AssetBytes;
    /// The results of the last batch's Files, in the order its step named them.
    Vector<FileSystem::FileReadResult> Files;
    /// The files the decode reads besides the payload (ReadAssetDecodeInputFile), by the path's generic string;
    /// nullopt reads as absent. Only what a step hands over with GiveToDecode.
    FastHashMap<String, std::optional<ByteBuffer>> DecodeFiles;
    /// Asset::GetPayloadName of the live asset that this load reloads; empty for a first load.
    String HeldPayload;
    /// The parser's own data. The decode gets it through CurrentAssetDecodePlan (Assets/AssetDecodeInputFiles.h).
    std::any Plan;

    /// Gives the decode `result`, a read of `path`: its bytes when it read them all, else the path as absent.
    void GiveToDecode(const std::filesystem::path& path, FileSystem::FileReadResult& result)
    {
        const bool hasBytes = result.Status == FileSystem::FileReadStatus::Complete && !result.Digest;
        DecodeFiles.insert_or_assign(PathToUtf8(path),
                                     hasBytes ? std::optional<ByteBuffer>(std::move(result.Bytes)) : std::nullopt);
    }
};

/// The step of a parser that reads only its asset: read the payload, then decode it.
inline AssetLoadStep ReadTheAssetThenDecode(const AssetLoadState& state)
{
    return {.ReadAsset = !state.AssetBytes.has_value()};
}

} // namespace GameEngine
