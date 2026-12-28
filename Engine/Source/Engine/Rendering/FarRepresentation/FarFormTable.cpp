#include "FarFormTable.h"

#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "FileSystem/FileIdentity.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/HalfFloat.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>

namespace GameEngine::Engine::Renderer
{

// What one read gives back. The job writes it once, before its handle reports done.
struct FarFormTable::ReadJob
{
    std::filesystem::path File;
    GUID Model;
    FarCombination Combination;
    float DensityBudget = 0.0f;
    FarMatchPreset Preset = FarMatchPreset::Default;
    // The entry is refused at this file: the job reads the content only when the facts differ from Facts.
    bool Refused = false;
    JobSystem::TaskHandle Task;

    // Read before the file, so a change during the read gives other facts at the next Locate.
    std::optional<FileSystem::FileFacts> Facts;
    // The facts equal those of the refused read, so the job read no content.
    bool Unchanged = false;
    FarFormStatus Status = FarFormStatus::Missing;
    FarFormFile Read;
    uint32 BakedFrameSize = 0;
    uint32 FrameSize = 0;
    std::string Refusal;
};

namespace
{

// Keeps the levels of `levels` from frame side `frameSize` down, of a chain whose top level has `bakedFrameSize`.
void KeepLevelsFrom(Vector<Vector<uint8>>& levels, uint32 bakedFrameSize, uint32 frameSize)
{
    const auto dropped = static_cast<std::ptrdiff_t>(std::countr_zero(bakedFrameSize) - std::countr_zero(frameSize));
    levels.erase(levels.begin(), levels.begin() + dropped);
}

} // namespace

float FarFormShownSizePx(const FarMatchRecord& match, float densityBudget, FarMatchPreset preset)
{
    if (!(densityBudget > 0.0f) || !(match.SwitchSizePx > 0.0f))
        return 0.0f;
    const FarMatch matched = EvaluateFarMatch(match, FarMatchThresholdsOf(preset));
    if (matched.Result == FarMatch::Kind::NoSize)
        return 0.0f;
    // The triangle diameter goes as 1 / sqrt(budget) (LodDensityDiameterPx), and the anchor is at the ladder's budget.
    const float budgetSizePx = match.SwitchSizePx * std::sqrt(kFarMatchLadder.DensityBudget / densityBudget);
    return std::min(matched.SizePx, budgetSizePx);
}

float FarDensityTermPx(float switchSizePx)
{
    // The anchor is the diameter at which the far form's triangles fill its disc at the ladder's budget
    // (LodDensityDiameterPx), so sqrt(triangles / pi) is the anchor's radius times sqrt(budget).
    const float term = 0.5f * switchSizePx * std::sqrt(kFarMatchLadder.DensityBudget);
    return Mathematics::HalfToFloat(Mathematics::FloatToHalf(term));
}

uint32 FarFormUploadFrameSize(uint32 bakedFrameSize, float shownSizePx)
{
    if (!(shownSizePx > 0.0f) || bakedFrameSize == 0u)
        return 0u;
    const float limited = std::min(shownSizePx, static_cast<float>(bakedFrameSize));
    const uint32 frameSize = std::bit_ceil(static_cast<uint32>(std::ceil(limited)));
    return std::clamp(frameSize, std::min(kFarFormSmallestSwitchFrameSize, bakedFrameSize), bakedFrameSize);
}

uint32 FarFormMap0FrameSize(uint32 bakedFrameSize, uint32 frameSize)
{
    return std::min(bakedFrameSize, 2u * frameSize);
}

uint64 FarFormMapBytes(const FarFormMaps& maps)
{
    uint64 bytes = 0;
    for (const Vector<Vector<uint8>>* map : {&maps.Map0, &maps.Map1, &maps.Map2, &maps.Map3})
        for (const Vector<uint8>& level : *map)
            bytes += level.size();
    return bytes;
}

void FarFormTable::RunRead(ReadJob& job)
{
    std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(job.File);
    if (job.Refused && facts == job.Facts)
    {
        job.Unchanged = true;
        return;
    }
    job.Facts = std::move(facts);
    job.Status = ReadFarFormFile(job.File, job.Model, job.Combination, nullptr, job.Read);
    if (job.Status != FarFormStatus::Hit)
    {
        job.Refusal = std::format("the file does not read, because {}. Bake the impostor again",
                                  FarFormStatusWords(job.Status));
        return;
    }
    FarFormLayout& layout = job.Read.Layout;
    job.BakedFrameSize = layout.FrameSize;
    job.FrameSize = FarFormUploadFrameSize(layout.FrameSize,
                                           FarFormShownSizePx(job.Read.Match, job.DensityBudget, job.Preset));
    if (job.FrameSize == 0u)
        return;
    // The read checked every level against the layout; the kept chain is the chain of the smaller side, and map 0
    // keeps one level more where the bake has it.
    KeepLevelsFrom(job.Read.Maps.Map0, layout.FrameSize, FarFormMap0FrameSize(layout.FrameSize, job.FrameSize));
    KeepLevelsFrom(job.Read.Maps.Map1, layout.FrameSize, job.FrameSize);
    KeepLevelsFrom(job.Read.Maps.Map2, layout.FrameSize, job.FrameSize);
    if (!job.Read.Maps.Map3.empty())
        KeepLevelsFrom(job.Read.Maps.Map3, layout.FrameSize, job.FrameSize);
    layout.FrameSize = job.FrameSize;
    layout.MipCount = FarFormMipCount(job.FrameSize);
}

FarFormTable::FarFormTable(const AssetRegistry& registry, JobSystem::WorkStealingThreadPool& jobs)
    : m_Registry(registry), m_Jobs(jobs)
{
}

FarFormTable::~FarFormTable() = default;

void FarFormTable::SetFileLocator(FileLocator locator)
{
    m_Locator = std::move(locator);
    FilesChanged();
}

void FarFormTable::FilesChanged()
{
    for (auto& [identity, entry] : m_Entries)
        entry.NeedsLocate = true;
}

void FarFormTable::SetNamedFarForms(uint64 world,
                                    std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results)
{
    Vector<uint64> named;
    for (const auto& [root, result] : results)
        if (result.Admitted && result.Identity != 0u)
            named.push_back(result.Identity);
    std::sort(named.begin(), named.end());
    named.erase(std::unique(named.begin(), named.end()), named.end());

    Vector<uint64> before;
    if (Vector<uint64>* kept = m_Worlds.Find(world))
        before = std::move(*kept);
    for (const uint64 identity : named)
        if (!std::binary_search(before.begin(), before.end(), identity))
        {
            const auto result = std::find_if(results.begin(), results.end(), [identity](const auto& placement)
                                             { return placement.second.Admitted && placement.second.Identity == identity; });
            Add(identity, result->second);
        }
    for (const uint64 identity : before)
        if (!std::binary_search(named.begin(), named.end(), identity))
            Remove(identity);
    if (named.empty())
        m_Worlds.Erase(world);
    else
        m_Worlds.InsertOrAssign(world, std::move(named));
}

void FarFormTable::ForgetWorld(uint64 world)
{
    SetNamedFarForms(world, {});
}

void FarFormTable::Add(uint64 identity, const FarPlacementResult& result)
{
    if (Entry* entry = m_Entries.Find(identity))
    {
        ++entry->Worlds;
        return;
    }
    Entry entry;
    entry.Model = result.Model;
    entry.Combination = result.Placement.Combination;
    entry.Worlds = 1;
    m_Entries.InsertOrAssign(identity, std::move(entry));
}

void FarFormTable::Remove(uint64 identity)
{
    Entry* entry = m_Entries.Find(identity);
    if (entry == nullptr || --entry->Worlds > 0u)
        return;
    Drop(identity, *entry);
    m_Entries.Erase(identity);
}

void FarFormTable::Drop(uint64 identity, Entry& entry)
{
    if (entry.HandedOut)
        m_Releases.push_back(identity);
    m_ResidentBytes.Subtract(entry.ResidentBytes);
    entry.ResidentBytes = 0;
    entry.FrameSize = 0;
    entry.HandedOut = false;
}

void FarFormTable::Update(float densityBudget, FarMatchPreset preset)
{
    m_DensityBudget = densityBudget;
    m_Preset = preset;
    for (auto& [identity, entry] : m_Entries)
    {
        if (entry.NeedsLocate)
            Locate(identity, entry);
        if (entry.CheckedBudget != densityBudget || entry.CheckedPreset != preset)
            CheckShownSize(identity, entry);
        if (entry.State == EntryState::Reading && entry.Read->Task.IsDone())
            FinishRead(identity, entry);
    }
}

std::optional<uint32> FarFormTable::FarTerms(uint64 identity) const
{
    const Entry* entry = m_Entries.Find(identity);
    if (entry == nullptr || !entry->HandedOut)
        return std::nullopt;
    return PackFarTerms(*entry);
}

std::optional<FarSwitchRadius> FarFormTable::SwitchRadiusPx(uint64 identity, float viewDensityBudget) const
{
    const Entry* entry = m_Entries.Find(identity);
    if (entry == nullptr || entry->State != EntryState::Resident)
        return std::nullopt;
    const uint32 terms = PackFarTerms(*entry);
    const float densityTerm = Mathematics::HalfToFloat(static_cast<uint16_t>(terms & 0xFFFFu));
    FarSwitchRadius radius;
    // A far form whose match is at no size carries a match term of 0, which the far decision never takes.
    radius.MatchRadiusPx = Mathematics::HalfToFloat(static_cast<uint16_t>(terms >> 16u));
    radius.BudgetRadiusPx = ViewLodPolicy::FarBudgetEdgeRadiusPx(densityTerm, viewDensityBudget);
    radius.BudgetRules = radius.BudgetRadiusPx <= radius.MatchRadiusPx;
    radius.RadiusPx = std::min(radius.BudgetRadiusPx, radius.MatchRadiusPx);
    return radius;
}

uint32 FarFormTable::PackFarTerms(const Entry& entry) const
{
    const float matchRadiusPx = EvaluateFarMatch(entry.Match, FarMatchThresholdsOf(m_Preset)).SizePx / 2.0f;
    return static_cast<uint32>(Mathematics::FloatToHalf(FarDensityTermPx(entry.Match.SwitchSizePx))) |
           (static_cast<uint32>(Mathematics::FloatToHalf(matchRadiusPx)) << 16u);
}

void FarFormTable::CheckShownSize(uint64 identity, Entry& entry)
{
    // Levels that are read or uploaded now are checked when they settle.
    if (entry.State == EntryState::Reading || entry.State == EntryState::Uploading)
        return;
    entry.CheckedBudget = m_DensityBudget;
    entry.CheckedPreset = m_Preset;
    if (entry.State != EntryState::NotShown && entry.State != EntryState::Resident)
        return;
    const uint32 frameSize =
        FarFormUploadFrameSize(entry.BakedFrameSize, FarFormShownSizePx(entry.Match, m_DensityBudget, m_Preset));
    if (frameSize == 0u)
    {
        Drop(identity, entry);
        entry.State = EntryState::NotShown;
        return;
    }
    if (frameSize > entry.FrameSize)
        StartRead(entry, ReadMode::Full);
}

void FarFormTable::Locate(uint64 identity, Entry& entry)
{
    entry.NeedsLocate = false;
    std::optional<std::filesystem::path> file =
        m_Locator ? m_Locator(entry.Model, entry.Combination) : std::optional<std::filesystem::path>{};
    if (!file)
    {
        // The file went: the far form is not baked now.
        if (!entry.File.empty())
        {
            Drop(identity, entry);
            entry.File.clear();
            entry.Read.reset();
            entry.State = EntryState::NoFile;
        }
        return;
    }
    const bool samePath = *file == entry.File;
    // A read of this file ends first: a change during the read is located at a later Update.
    if (samePath && entry.State == EntryState::Reading)
    {
        entry.NeedsLocate = true;
        return;
    }
    // A refused entry reads again when its file changed: the bake can write a new file at the same path.
    if (samePath && entry.State != EntryState::Refused)
        return;
    entry.File = std::move(*file);
    StartRead(entry, samePath ? ReadMode::CompareFactsFirst : ReadMode::Full);
}

void FarFormTable::StartRead(Entry& entry, ReadMode mode)
{
    auto job = std::make_shared<ReadJob>();
    job->File = entry.File;
    job->Model = entry.Model;
    job->Combination = entry.Combination;
    job->DensityBudget = m_DensityBudget;
    job->Preset = m_Preset;
    job->Refused = mode == ReadMode::CompareFactsFirst;
    if (job->Refused)
        job->Facts = entry.Facts;
    entry.CheckedBudget = m_DensityBudget;
    entry.CheckedPreset = m_Preset;
    entry.State = EntryState::Reading;
    entry.Read = job;
    // The job may run inline, inside Submit: it writes only *job, which the handle's IsDone publishes.
    ReadJob& state = *job;
    state.Task = m_Jobs.Submit([job = std::move(job)] { RunRead(*job); });
}

void FarFormTable::FinishRead(uint64 identity, Entry& entry)
{
    const ReadJob& job = *entry.Read;
    if (job.Unchanged)
    {
        // The refused file is the same, so the entry stays refused and logs nothing again.
        entry.Read.reset();
        entry.State = EntryState::Refused;
        return;
    }
    entry.Facts = job.Facts;
    if (job.Status != FarFormStatus::Hit)
    {
        const std::string refusal = job.Refusal;
        entry.Read.reset();
        Refuse(identity, entry, refusal);
        return;
    }
    entry.Match = job.Read.Match;
    entry.BakedFrameSize = job.BakedFrameSize;
    if (job.FrameSize == 0u)
    {
        // A file that shows at no size replaces the levels of an earlier file.
        entry.Read.reset();
        Drop(identity, entry);
        entry.State = EntryState::NotShown;
        return;
    }
    entry.State = EntryState::Uploading;
}

Vector<FarFormUpload> FarFormTable::TakeUploads()
{
    Vector<FarFormUpload> uploads;
    for (auto& [identity, entry] : m_Entries)
    {
        if (entry.State != EntryState::Uploading || !entry.Read)
            continue;
        FarFormFile& read = entry.Read->Read;
        uploads.push_back({identity, entry.Model, read.Layout, std::move(read.Maps)});
        entry.FrameSize = read.Layout.FrameSize;
        entry.HandedOut = true;
        entry.Read.reset();
    }
    return uploads;
}

void FarFormTable::MarkResident(uint64 identity, uint64 bytes)
{
    Entry* entry = m_Entries.Find(identity);
    if (entry == nullptr || entry->State != EntryState::Uploading)
        return;
    // The far material of the new levels replaced the one of the earlier levels, if there was one.
    m_ResidentBytes.Subtract(entry->ResidentBytes);
    m_ResidentBytes.Add(bytes);
    entry->ResidentBytes = bytes;
    entry->State = EntryState::Resident;
}

void FarFormTable::MarkRefused(uint64 identity, std::string_view why)
{
    if (Entry* entry = m_Entries.Find(identity))
        Refuse(identity, *entry, why);
}

void FarFormTable::Refuse(uint64 identity, Entry& entry, std::string_view why)
{
    Drop(identity, entry);
    entry.State = EntryState::Refused;
    Logger::Log::Warning("Impostors: the impostor of {} is not used, and its placements draw their LODs: {}.",
                         DescribeFarForm(m_Registry, entry.Model, entry.Combination), why);
}

Vector<uint64> FarFormTable::TakeReleases()
{
    Vector<uint64> releases = std::move(m_Releases);
    m_Releases.clear();
    return releases;
}

void FarFormTable::ReadUploadedAgain()
{
    for (auto& [identity, entry] : m_Entries)
    {
        if (!entry.HandedOut)
            continue;
        Drop(identity, entry);
        StartRead(entry, ReadMode::Full);
    }
}

} // namespace GameEngine::Engine::Renderer
