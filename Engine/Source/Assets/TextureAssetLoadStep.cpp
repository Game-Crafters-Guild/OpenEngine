#include "TextureAssetLoadPlan.h"

#include "Assets/TextureAsset.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetLoadStep.h"
#include "Assets/AssetRegistry.h"
#include "AssetCore/SnapshotFingerprint.h"
#include "Assets/TextureCook.h"
#include "Assets/PackagedTexturePayload.h"
#include "Assets/Textures/EmbeddedTextureLoad.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <any>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine {

namespace
{
    // The progress of a texture load's steps: AssetLoadState::Plan until the last step puts the cook plan there.
    struct TextureLoadSteps
    {
        enum class Awaits : uint8
        {
            Asset,        // the payload, with the files the decode gets
            Digest,       // the source's whole-file digest
            Artifacts,    // the artifacts the digest keys, then the fingerprint's samples when the record is stale
            Source,       // the source's bytes
            NewArtifacts, // the artifacts the source's bytes key
        };
        Awaits Next = Awaits::Asset;
        // The cook plan; the decode gets it when HasPlan, else it resolves its own.
        ResolvedTextureCookPlan Resolved;
        bool HasPlan = false;
        // The paths of the first Files of the batch in flight that the decode gets, in their order.
        Vector<std::filesystem::path> DecodeFiles;
        std::optional<AssetRegistry::WholeFileRecord> Record;
        // The source's hash that keys the artifacts, and the facts it was taken at.
        std::optional<uint64> KeyHash;
        FileSystem::FileFacts KeyFacts;
        bool ReadsSamples = false;
    };

    Vector<std::filesystem::path> CookArtifactFiles(const TextureCookPlan& plan)
    {
        Vector<std::filesystem::path> files;
        for (const TextureCookArtifact& artifact : plan.Artifacts)
        {
            files.push_back(artifact.Path);
            if (!artifact.VarianceCompanion.empty())
                files.push_back(artifact.VarianceCompanion);
        }
        return files;
    }

    // A batch that reads `steps.DecodeFiles` whole, then `extra`.
    AssetLoadStep ReadDecodeFiles(const TextureLoadSteps& steps, bool readAsset, Vector<AssetLoadFile> extra = {})
    {
        AssetLoadStep step{.ReadAsset = readAsset};
        for (const std::filesystem::path& path : steps.DecodeFiles)
            step.Files.push_back({.Path = path});
        for (AssetLoadFile& file : extra)
            step.Files.push_back(std::move(file));
        return step;
    }

    // Reads the payload with `decodeFiles`, then decodes; the decode resolves its own plan unless `steps` has one.
    AssetLoadStep ReadTheAsset(AssetLoadState& state, TextureLoadSteps steps, Vector<std::filesystem::path> decodeFiles)
    {
        steps.Next = TextureLoadSteps::Awaits::Asset;
        steps.DecodeFiles = std::move(decodeFiles);
        AssetLoadStep step = ReadDecodeFiles(steps, /*readAsset=*/true);
        state.Plan = std::move(steps);
        return step;
    }

    void GiveDecodeFiles(AssetLoadState& state, const TextureLoadSteps& steps)
    {
        for (size_t i = 0; i < steps.DecodeFiles.size(); ++i)
            state.GiveToDecode(steps.DecodeFiles[i], state.Files[i]);
    }

    // True when the live texture of a reload holds the artifact that this plan adopts or cooks.
    bool LiveTextureHoldsTheArtifact(const AssetLoadState& state, const TextureLoadSteps& steps)
    {
        const Vector<TextureCookArtifact>& artifacts = steps.Resolved.Plan.Artifacts;
        return !state.HeldPayload.empty() && steps.HasPlan &&
               steps.Resolved.Resolution == TextureCookResolution::Cook && !artifacts.empty() &&
               PathToUtf8(artifacts.front().Path.filename()) == state.HeldPayload;
    }

    // The last step: gives the decode the batch's files and the cook plan, or nothing to do.
    AssetLoadStep Decode(AssetLoadState& state, TextureLoadSteps& steps)
    {
        if (LiveTextureHoldsTheArtifact(state, steps))
        {
            state.Plan = KeepsHeldPayload{};
            return {};
        }
        GiveDecodeFiles(state, steps);
        if (!steps.HasPlan)
        {
            state.Plan.reset();
            return {};
        }
        ResolvedTextureCookPlan resolved = std::move(steps.Resolved);
        state.Plan = std::move(resolved);
        return {};
    }

    // Resolves the cook plan with the source's hash `hash`. False when a meta value is known only through the disk.
    bool ResolveKeyedPlan(const AssetMetadata& metadata, const AssetRegistry& registry, TextureLoadSteps& steps,
                          uint64 hash)
    {
        const TextureMetaLookup meta{registry, /*WithoutDisk=*/true};
        steps.Resolved = {};
        steps.Resolved.Resolution = ResolveTextureCookPlan(meta, metadata.Guid, LowerCaseExtension(metadata.Path),
                                                           [hash] { return std::optional<uint64>(hash); },
                                                           steps.Resolved.Plan);
        steps.HasPlan = !meta.Unknown;
        return steps.HasPlan;
    }

    // Names the artifacts of the plan keyed by `hash`, with `extra`; reads the asset instead when there is no cook,
    // and nothing when the live texture holds the artifact.
    AssetLoadStep ReadTheArtifacts(const AssetMetadata& metadata, AssetLoadState& state, const AssetRegistry& registry,
                                   TextureLoadSteps& steps, uint64 hash, TextureLoadSteps::Awaits next,
                                   Vector<AssetLoadFile> extra = {})
    {
        if (!ResolveKeyedPlan(metadata, registry, steps, hash))
            return ReadTheAsset(state, {}, {});
        if (steps.Resolved.Resolution != TextureCookResolution::Cook)
            return state.AssetBytes ? Decode(state, steps) : ReadTheAsset(state, std::move(steps), {});
        if (extra.empty() && LiveTextureHoldsTheArtifact(state, steps))
            return Decode(state, steps);
        steps.Next = next;
        steps.DecodeFiles = CookArtifactFiles(steps.Resolved.Plan);
        return ReadDecodeFiles(steps, /*readAsset=*/false, std::move(extra));
    }

    AssetLoadStep FirstTextureLoadStep(const AssetMetadata& metadata, AssetLoadState& state,
                                       const AssetRegistry& registry)
    {
        const TextureMetaLookup meta{registry, /*WithoutDisk=*/true};
        TextureLoadSteps steps;
        // A packaged payload loads as it is read (LoadPackagedTexture), never through the cook.
        if (const std::optional<std::filesystem::path> payload = ResolvePackagedTexturePayload(meta, metadata.Guid))
        {
            Vector<std::filesystem::path> companion;
            if (!payload->empty() && SettingsCallForVarianceCompanion(meta, metadata.Guid))
                companion.push_back(TextureCookVarianceCompanionPath(*payload));
            return ReadTheAsset(state, {}, meta.Unknown ? Vector<std::filesystem::path>{} : std::move(companion));
        }
        const String extensionLower = LowerCaseExtension(metadata.Path);
        if (meta.Unknown || TextureBytesDecoderFor(extensionLower) != TextureBytesDecoder::Source)
            return ReadTheAsset(state, {}, {});

        bool keyedByHash = false;
        steps.Resolved.Resolution = ResolveTextureCookPlan(meta, metadata.Guid, extensionLower,
                                                           [&keyedByHash]
                                                           {
                                                               keyedByHash = true;
                                                               return std::optional<uint64>();
                                                           },
                                                           steps.Resolved.Plan);
        if (meta.Unknown)
            return ReadTheAsset(state, {}, {});
        steps.HasPlan = !keyedByHash;
        if (!keyedByHash)
            return ReadTheAsset(state, std::move(steps), {});

        // The artifacts are keyed by the source's hash: its digest, which the record gives when its facts are unchanged.
        steps.Record = registry.FindWholeFileRecord(metadata.Path);
        AssetLoadFile digest{.Path = metadata.Path,
                             .Read = {.Bytes = FileSystem::FileRead::kToEnd, .Want = FileSystem::ReadWant::Fnv1a64}};
        if (steps.Record && steps.Record->WholeFileHash)
            digest.Read.SkipIfFactsEqual = steps.Record->Facts;
        steps.Next = TextureLoadSteps::Awaits::Digest;
        state.Plan = std::move(steps);
        return {.Files = {std::move(digest)}};
    }

    // Reads the source's bytes; the next step keys the artifacts by them when they differ from steps.KeyHash.
    AssetLoadStep ReadTheSource(TextureLoadSteps& steps)
    {
        steps.Next = TextureLoadSteps::Awaits::Source;
        steps.DecodeFiles.clear();
        return {.ReadAsset = true};
    }

    AssetLoadStep AfterTheDigest(const AssetMetadata& metadata, AssetLoadState& state, const AssetRegistry& registry,
                                 TextureLoadSteps& steps)
    {
        const FileSystem::FileReadResult& digest = state.Files[0];
        const bool unchanged = digest.Status == FileSystem::FileReadStatus::Unchanged;
        if (!unchanged && !(digest.Status == FileSystem::FileReadStatus::Complete && digest.Digest))
            return ReadTheSource(steps);
        steps.KeyFacts = digest.Facts;
        steps.KeyHash = unchanged ? steps.Record->WholeFileHash : digest.Digest;
        // A record with other facts has a stale fingerprint (the scan may have skipped the file): it is taken
        // again from the samples, as RegisterAsset does.
        steps.ReadsSamples = !unchanged && steps.Record && steps.Record->Facts != steps.KeyFacts;
        Vector<AssetLoadFile> samples;
        if (steps.ReadsSamples)
        {
            for (const AssetCore::SnapshotFingerprint::Sample& sample : AssetCore::SnapshotFingerprint::HashSamples(
                     steps.KeyFacts.Size, AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes))
                if (sample.Bytes > 0)
                    samples.push_back({.Path = metadata.Path, .Read = {.Offset = sample.Offset, .Bytes = sample.Bytes}});
        }
        else if (!unchanged)
            registry.RecordWholeFileHash(GUID::Null(), metadata.Path, steps.KeyFacts, *steps.KeyHash,
                                         steps.Record ? steps.Record->Fingerprint : std::string{});
        return ReadTheArtifacts(metadata, state, registry, steps, *steps.KeyHash, TextureLoadSteps::Awaits::Artifacts,
                                std::move(samples));
    }

    // Records the source's hash with the fingerprint folded from the samples that follow the artifacts in
    // state.Files; records nothing when a sample did not read the file at the digest's facts.
    void RecordTheFingerprint(const AssetMetadata& metadata, const AssetLoadState& state, const AssetRegistry& registry,
                              const TextureLoadSteps& steps)
    {
        constexpr int64_t kPrefixFormMax = AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes;
        std::vector<std::span<const uint8>> samples;
        size_t next = steps.DecodeFiles.size();
        for (const AssetCore::SnapshotFingerprint::Sample& sample :
             AssetCore::SnapshotFingerprint::HashSamples(steps.KeyFacts.Size, kPrefixFormMax))
        {
            if (sample.Bytes == 0)
            {
                samples.emplace_back();
                continue;
            }
            const FileSystem::FileReadResult& read = state.Files[next++];
            if (read.Status != FileSystem::FileReadStatus::Complete || read.Facts != steps.KeyFacts)
                return;
            samples.push_back(read.Bytes);
        }
        registry.RecordWholeFileHash(metadata.Guid, metadata.Path, steps.KeyFacts, *steps.KeyHash,
                                     AssetCore::SnapshotFingerprint::FoldHash(steps.KeyFacts.Size, kPrefixFormMax, samples));
    }

    AssetLoadStep AfterTheArtifacts(const AssetMetadata& metadata, AssetLoadState& state,
                                    const AssetRegistry& registry, TextureLoadSteps& steps)
    {
        if (steps.ReadsSamples)
            RecordTheFingerprint(metadata, state, registry, steps);
        const auto artifacts = std::span(state.Files).first(steps.DecodeFiles.size());
        const bool hit = !artifacts.empty() && std::ranges::all_of(artifacts, [](const FileSystem::FileReadResult& read)
                                                                   { return read.Status == FileSystem::FileReadStatus::Complete; });
        if (hit)
            return Decode(state, steps);
        // A miss reads the source; the decode cooks with these artifacts' results while the source keeps its key.
        GiveDecodeFiles(state, steps);
        return ReadTheSource(steps);
    }

    AssetLoadStep AfterTheSource(const AssetMetadata& metadata, AssetLoadState& state, const AssetRegistry& registry,
                                 TextureLoadSteps& steps)
    {
        const ByteBuffer& source = *state.AssetBytes;
        const uint64 hash = ComputeTextureCookSourceHash(source.Data(), source.Size());
        if (steps.KeyHash == hash)
            return Decode(state, steps);
        // The source changed since its digest, or had none: its artifacts are those of the bytes read.
        state.DecodeFiles.clear();
        steps.KeyHash = hash;
        return ReadTheArtifacts(metadata, state, registry, steps, hash, TextureLoadSteps::Awaits::NewArtifacts);
    }
} // namespace

AssetLoadStep TextureAsset::NextLoadStep(const AssetMetadata& metadata, AssetLoadState& state,
                                         const AssetRegistry& registry)
{
    auto* steps = std::any_cast<TextureLoadSteps>(&state.Plan);
    if (!steps)
        return FirstTextureLoadStep(metadata, state, registry);
    switch (steps->Next)
    {
    case TextureLoadSteps::Awaits::Digest:
        return AfterTheDigest(metadata, state, registry, *steps);
    case TextureLoadSteps::Awaits::Artifacts:
        return AfterTheArtifacts(metadata, state, registry, *steps);
    case TextureLoadSteps::Awaits::Source:
        return AfterTheSource(metadata, state, registry, *steps);
    case TextureLoadSteps::Awaits::Asset:
    case TextureLoadSteps::Awaits::NewArtifacts:
        break;
    }
    return Decode(state, *steps);
}

AssetLoadStep TextureAsset::NextEmbeddedLoadStep(const EmbeddedTextureLoad& load, AssetLoadState& state,
                                                 const AssetRegistry& registry)
{
    auto* read = std::any_cast<ResolvedTextureCookPlan>(&state.Plan);
    if (!read)
    {
        ResolvedTextureCookPlan resolved;
        resolved.Resolution = ResolveEmbeddedTextureCookPlan(registry, load.Key, LowerCaseExtension(load.DisplayPath),
                                                             load.ModelGuid, load.ContentHash, load.Inputs, resolved.Plan);
        AssetLoadStep step;
        for (std::filesystem::path& file : CookArtifactFiles(resolved.Plan))
            step.Files.push_back({.Path = std::move(file)});
        state.Plan = std::move(resolved);
        return step;
    }
    const Vector<std::filesystem::path> files = CookArtifactFiles(read->Plan);
    // A package's model whose export cooked no payload for the image decodes it raw, and says so.
    if (read->Resolution == TextureCookResolution::Cook && !read->Plan.CooksOnMiss &&
        std::ranges::none_of(state.Files, [](const auto& file)
                             { return file.Status == FileSystem::FileReadStatus::Complete; }))
        read->Resolution = TextureCookResolution::PackagedWithoutPayload;
    for (size_t i = 0; i < files.size(); ++i)
        state.GiveToDecode(files[i], state.Files[i]);
    return {};
}

} // namespace GameEngine
