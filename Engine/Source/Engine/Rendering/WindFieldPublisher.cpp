#include "Engine/Rendering/WindFieldPublisher.h"

#include "WindFieldData.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <ranges>

namespace GameEngine::Engine::Renderer
{

// Publication is exclusive in the world schedule. Readers copy the current frame before
// handing it to jobs. Retaining a frame does not keep its world or registration alive.
struct WindPublication
{
    std::shared_ptr<WindFieldData> Current;
    std::shared_ptr<const std::string> OverrideWarning;
    Components::Name FirstName{};
    Components::Name WinnerName{};
};

namespace
{

// The registry changes only on publisher creation/destruction. Cache the small directory
// per thread so neither publishing a frame nor a script lookup takes the registry lock.
struct WindDirectory
{
    FlatMap<uint64, std::weak_ptr<WindPublication>> Worlds;
    uint64 Version = 0;
};

struct PublishedFields
{
    std::mutex Mutex;
    WindDirectory Directory;
    std::atomic<uint64> Version{0};
};

PublishedFields& Fields()
{
    static PublishedFields fields;
    return fields;
}

std::shared_ptr<WindPublication> FindPublication(uint64 worldId)
{
    static thread_local WindDirectory local;
    auto& fields = Fields();
    if (fields.Version.load(std::memory_order_acquire) != local.Version)
    {
        std::lock_guard lock(fields.Mutex);
        local = fields.Directory;
    }
    const auto* entry = local.Worlds.Find(worldId);
    return entry ? entry->lock() : nullptr;
}

bool FullGlobal(const Components::WindVolume& volume)
{
    return volume.IsGlobal && volume.BlendMode == Components::WindVolumeBlendMode::Override && volume.Weight == 1.0f;
}

Components::Name VolumeName(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Components::Name>(entity);
    return name ? *name : Components::Name{};
}

std::string VolumeLabel(const ExtractedWindVolume& volume, std::string_view name, bool repeated)
{
    const auto id = volume.SavedId.View();
    std::string label = id.empty() ? std::format("entity {}", volume.Entity.Index) : std::string(id);
    if (repeated)
        label += std::format(" (entity {})", volume.Entity.Index);
    return name.empty() || name == id ? label : std::format("{} / {}", name, label);
}

// The last full override sets the base. Reuse the notice until the group or its labels change.
void UpdateOverrideWarning(const ECS::World& world, const WindFieldData& next, WindPublication& publication)
{
    auto& warning = publication.OverrideWarning;
    if (next.FirstOverlay < 2)
    {
        warning.reset();
        return;
    }
    const auto& winner = next.Volumes[next.FirstOverlay - 1];
    const auto priority = winner.Volume.Priority;
    const auto contender = [priority](const ExtractedWindVolume& v)
    {
        return v.Volume.Priority == priority && FullGlobal(v.Volume);
    };
    auto ties = next.Volumes | std::views::filter(contender);
    const auto& first = *ties.begin();
    if (first.Entity == winner.Entity)
    {
        warning.reset();
        return;
    }
    const auto& current = publication.Current;
    const bool sameGroup = warning && current && current->FirstOverlay > 0 &&
        current->Volumes[current->FirstOverlay - 1].Volume.Priority == priority &&
        std::ranges::equal(ties, current->Volumes | std::views::filter(contender), std::ranges::equal_to{},
                           &ExtractedWindVolume::Entity, &ExtractedWindVolume::Entity);
    const auto firstName = VolumeName(world, first.Entity);
    const auto winnerName = VolumeName(world, winner.Entity);
    if (sameGroup && firstName.View() == publication.FirstName.View() &&
        winnerName.View() == publication.WinnerName.View() &&
        std::ranges::equal(ties, current->Volumes | std::views::filter(contender),
                           [](const auto& a, const auto& b) { return a.SavedId.View() == b.SavedId.View(); }))
        return;

    publication.FirstName = firstName;
    publication.WinnerName = winnerName;
    const auto repeated = [&ties](std::string_view id)
    {
        return !id.empty() &&
            std::ranges::count_if(ties, [id](const auto& v) { return v.SavedId.View() == id; }) > 1;
    };
    const bool repeatedWinner = repeated(winner.SavedId.View());
    const auto applies = VolumeLabel(winner, winnerName.View(), repeatedWinner);
    const bool pending = winner.SavedId.View().empty() || repeatedWinner;
    warning = std::make_shared<const std::string>(std::format(
        "Wind Volume {} shares Priority {} with {}. {} applies.{} "
        "Give the intended wind a higher Priority or remove the other override.",
        VolumeLabel(first, firstName.View(), repeated(first.SavedId.View())), priority, applies, applies,
        pending ? " Saving may change which wind applies." : ""));
    if (!sameGroup)
        Logger::Log::Warning("{}", *warning);
}

} // namespace

std::shared_ptr<const WindFieldData> WindDetails::PublishedData(const ECS::World& world)
{
    const auto publication = FindPublication(world.GetWorldId());
    if (publication && publication->Current &&
        publication->Current->ResetGeneration == world.GetLifecycleResetGeneration())
        return publication->Current;
    return {};
}

std::shared_ptr<const std::string> WindFieldPublisher::GetOverrideWarning(const ECS::World& world,
                                                                         ECS::EntityHandle entity)
{
    const auto publication = FindPublication(world.GetWorldId());
    if (!publication || !publication->OverrideWarning)
        return {};
    const auto& data = *publication->Current;
    if (data.ResetGeneration != world.GetLifecycleResetGeneration())
        return {};
    const auto priority = data.Volumes[data.FirstOverlay - 1].Volume.Priority;
    for (const auto& entry : data.Volumes)
    {
        if (entry.Entity == entity && FullGlobal(entry.Volume) && entry.Volume.Priority == priority)
            return publication->OverrideWarning;
    }
    return {};
}

void WindFieldPublisher::Unregister()
{
    if (!m_Publication)
        return;
    auto& fields = Fields();
    std::lock_guard lock(fields.Mutex);
    auto& directory = fields.Directory;
    const auto* entry = directory.Worlds.Find(m_WorldId);
    if (entry && entry->lock() == m_Publication)
    {
        directory.Worlds.Erase(m_WorldId);
        fields.Version.store(++directory.Version, std::memory_order_release);
    }
    m_Publication.reset();
}

WindFieldPublisher::~WindFieldPublisher()
{
    Unregister();
}

void WindFieldPublisher::Update(ECS::World& world, const Wind::WindFrame& frame, float64 clockSeconds)
{
    if (!m_Publication || m_WorldId != world.GetWorldId())
    {
        Unregister();
        m_WorldId = world.GetWorldId();
        m_Publication = std::make_shared<WindPublication>();
        auto& fields = Fields();
        std::lock_guard lock(fields.Mutex);
        fields.Directory.Worlds.InsertOrAssign(m_WorldId, m_Publication);
        fields.Version.store(++fields.Directory.Version, std::memory_order_release);
    }
    auto& current = m_Publication->Current;
    if (current && current->ResetGeneration != world.GetLifecycleResetGeneration())
        current.reset();
    if (!m_Next || m_Next.use_count() != 1)
        m_Next = std::make_shared<WindFieldData>();
    auto& next = *m_Next;
    const float64 step = current ? std::max(0.0, clockSeconds - current->Clock) : 0.0;
    next.Clock = clockSeconds;
    next.ResetGeneration = world.GetLifecycleResetGeneration();
    next.FirstOverlay = 0;
    // Even without a global profile, a local zone needs the world's height frame.
    next.Calm = Wind::WindQuery({}, frame, {});
    WindDetails::Gather(world, next.Volumes);
    for (std::size_t index = 0; index < next.Volumes.size(); ++index)
    {
        auto& entry = next.Volumes[index];
        auto& volume = entry.Volume;
        const auto settings = WindDetails::SettingsOf(volume);
        if (FullGlobal(volume))
            next.FirstOverlay = index + 1;

        // Keep phase by entity even if changing priority or removing a neighbor moves this record.
        if (current)
        {
            const auto& old = current->Volumes;
            const auto* previous = index < old.size() && old[index].Entity == entry.Entity ? &old[index] : nullptr;
            if (!previous)
            {
                const auto found = std::ranges::find(old, entry.Entity, &ExtractedWindVolume::Entity);
                if (found != old.end())
                    previous = &*found;
            }
            if (previous)
            {
                // At the default frequency the pattern travels with the air.
                const float64 rate = volume.GustFrequency / Components::WindVolume{}.GustFrequency;
                entry.Travel = previous->Travel + Mathematics::Vector3F64(WindDetails::Velocity(volume)) * (step * rate);
            }
        }
        entry.Profile = Wind::WindQuery(settings, volume.IsGlobal ? frame : Wind::WindFrame{}, entry.Travel);
    }
    WindDetails::AdvanceGlobalAirTravel(current.get(), step, next);
    UpdateOverrideWarning(world, next, *m_Publication);
    m_Next.swap(current);
}

} // namespace GameEngine::Engine::Renderer
