#include "AssetCore/SnapshotFingerprint.h"

#include "FileSystem/SharedFileRead.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <bit>
#include <cstdio>

namespace GameEngine::AssetCore
{

// FoldHash folds the size and the offsets in memory order; the saved value is their little-endian bytes.
static_assert(std::endian::native == std::endian::little);

std::vector<SnapshotFingerprint::Sample> SnapshotFingerprint::HashSamples(int64_t size, int64_t prefixFormMaxFileBytes)
{
    constexpr uint64_t kPrefixBytes = 64 * 1024;
    constexpr uint64_t kSampleBytes = 4096;
    const uint64_t fileBytes = size > 0 ? static_cast<uint64_t>(size) : 0;
    if (fileBytes <= static_cast<uint64_t>(prefixFormMaxFileBytes))
        return {{0, std::min(fileBytes, kPrefixBytes)}};
    return {{0, kSampleBytes},
            {fileBytes / 4, kSampleBytes},
            {fileBytes / 2, kSampleBytes},
            {(fileBytes * 3) / 4, kSampleBytes},
            {fileBytes - kSampleBytes, kSampleBytes}};
}

std::string SnapshotFingerprint::FoldHash(int64_t size, int64_t prefixFormMaxFileBytes,
                                          std::span<const std::span<const uint8_t>> samples)
{
    // The five-sample form folds each offset before its bytes, so equal bytes at other places give another value.
    const std::vector<Sample> plan = HashSamples(size, prefixFormMaxFileBytes);
    const bool foldsOffsets = plan.size() > 1;
    uint64_t hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, static_cast<uint64_t>(size));
    for (size_t i = 0; i < plan.size(); ++i)
    {
        if (foldsOffsets)
            hash = Hashing::Fnv1a64Value(hash, plan[i].Offset);
        if (i < samples.size())
            hash = Hashing::Fnv1a64(samples[i].data(), samples[i].size(), hash);
    }
    char hex[32]{};
    std::snprintf(hex, sizeof(hex), "%016llX", static_cast<unsigned long long>(hash));
    return std::string(hex);
}

std::string SnapshotFingerprint::ReadHash(const std::filesystem::path& path, int64_t size,
                                          int64_t prefixFormMaxFileBytes)
{
    SharedFileReader in(path);
    if (!in.IsOpen())
        return {};

    // A sample whose seek fails stays empty; its offset is hashed all the same.
    const std::vector<Sample> plan = HashSamples(size, prefixFormMaxFileBytes);
    uint64_t totalBytes = 0;
    for (const Sample& sample : plan)
        totalBytes += sample.Bytes;
    std::vector<uint8_t> buffer(static_cast<size_t>(totalBytes));
    std::vector<std::span<const uint8_t>> samples(plan.size());
    uint8_t* next = buffer.data();
    for (size_t i = 0; i < plan.size(); ++i)
    {
        uint8_t* const sampleBytes = next;
        next += plan[i].Bytes;
        if (plan[i].Bytes == 0 || !in.SeekTo(plan[i].Offset))
            continue;
        const int64_t got = in.Read(sampleBytes, static_cast<size_t>(plan[i].Bytes));
        samples[i] = {sampleBytes, static_cast<size_t>(std::max<int64_t>(got, 0))};
    }
    return FoldHash(size, prefixFormMaxFileBytes, samples);
}

} // namespace GameEngine::AssetCore
