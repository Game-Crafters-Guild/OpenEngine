#include "Inspectors/AudioEmitterInspector.h"

#include "InspectorRegistry.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Audio/AudioEmitter.h"
#include "Core/Engine.h"
#include "Editor/Entities/EditorComponentTraits.h"

#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorOverrideRows.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Types/ParseNumber.h"
#include "UI/AssetField.h"
#include "UI/Controls/Dropdown.h"
#include "UndoRedo/History/HistoryWorldRef.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{

struct AudioEmitterEditTarget
{
    Editor::HistoryWorldRef WorldRef{};
    std::function<ECS::World*()> GetWorld;
    ECS::EntityHandle Entity{};
    std::vector<ECS::EntityHandle> AdditionalEntities;
    Editor::EditorChangeNotifications* Notifications = nullptr;
    Editor::UndoRedoService* Undo = nullptr;
};

template <typename ApplyFn>
void CommitAudioEmitterEdit(const AudioEmitterEditTarget& target,
                            const char* undoLabel,
                            ApplyFn&& apply)
{
    ECS::World* const expectedWorld = target.WorldRef.Resolve();
    ECS::World* const liveWorld = target.GetWorld ? target.GetWorld() : expectedWorld;
    if (!expectedWorld || liveWorld != expectedWorld || !target.Entity.IsValid() || !liveWorld->IsValid(target.Entity))
        return;
    InspectorDrag::CommitComponentsWithUndo<Components::AudioEmitter>(
        expectedWorld, target.Entity, target.AdditionalEntities, target.Notifications, target.Undo,
        undoLabel, std::forward<ApplyFn>(apply));
}

void AddAudioClipRow(const InspectorContext& context,
                     const Components::AudioEmitter& emitter,
                     const AudioEmitterEditTarget& editTarget)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    AssetRegistry* registry = assetManager ? &assetManager->GetRegistry() : nullptr;

    AssetField* clipField = InspectorUI::AddAssetFieldRow(
        context.Parent,
        "Audio Clip",
        emitter.clipGuid.ToGuid(),
        {AssetType::Audio},
        registry,
        [editTarget](const GUID& picked)
        {
            CommitAudioEmitterEdit(
                editTarget, "Change Audio Emitter Clip",
                [picked](Components::AudioEmitter& updated) { updated.clipGuid.Set(picked); });
        },
        context.Thumbnails,
        "Audio clip played by this emitter");
    if (!clipField)
        return;

    clipField->SetCandidateText({
        .Placeholder = "Search audio clips",
        .NoCandidates = "Drag a .wav, .ogg, .mp3 or .flac file into Assets.",
        .Refusal = "Drop an audio clip (.wav, .ogg, .mp3 or .flac).",
    });
    clipField->SetOnReveal(context.PingAssetPreserveInspector);
    BindFieldRow(context, ECS::GetComponentTypeId<Components::AudioEmitter>(),
                 InspectorUI::RowOfControl(clipField), "clipGuid");
}

// The smallest Min Distance the inspector offers, in world units (1 cm at the engine's meter
// scale): Inverse and Exponential divide by it, so a value near 0 drops the sound below
// audibility from the first unit out.
constexpr float kMinDistanceFloor = 0.01f;
constexpr int kDefaultBusIndex = 2;
constexpr int kMaxBusIndex = 5;

constexpr EnumEntry<Components::AudioEmitterAttenuation> kAttenuationModels[] = {
    {Components::AudioEmitterAttenuation::Inverse,     "Inverse"},
    {Components::AudioEmitterAttenuation::Linear,      "Linear"},
    {Components::AudioEmitterAttenuation::Exponential, "Exponential"},
    {Components::AudioEmitterAttenuation::None,        "None"},
};

void BuildAudioEmitterInspector(const InspectorContext& context)
{
    if (!context.Parent || !context.World || !context.Entity.IsValid())
    {
        return;
    }

    auto* emitter = context.World->GetComponent<Components::AudioEmitter>(context.Entity);
    if (!emitter)
    {
        InspectorUI::AddLine(context.Parent, "(Audio Emitter missing)");
        return;
    }

    ECS::World* world = context.World;
    const ECS::EntityHandle entity = context.Entity;
    Editor::EditorChangeNotifications* notifications = context.ChangeNotifications;
    Editor::UndoRedoService* undo = context.Undo;
    const std::vector<ECS::EntityHandle> additionalEntities = InspectorDrag::GetAdditionalEntities(context);
    const AudioEmitterEditTarget editTarget{
        .WorldRef = Editor::HistoryWorldRef(world),
        .GetWorld = context.GetWorld,
        .Entity = entity,
        .AdditionalEntities = additionalEntities,
        .Notifications = notifications,
        .Undo = undo,
    };

    AddAudioClipRow(context, *emitter, editTarget);

    // Channel / bus: routes playback to the selected mixer bus (Master, Music, SFX, UI, VO, Aux).
    {
        UIElement* row = InspectorUI::AddRow(context.Parent);
        InspectorUI::AddLabel(row, "Channel");
        UIElement* fieldContainer = InspectorUI::AddFieldContainer(row);
        auto channelDropdown = std::make_unique<Dropdown>();
        const std::vector<Dropdown::Option> channelOptions = {
            {"0", "Master"},
            {"1", "Music"},
            {"2", "SFX"},
            {"3", "UI"},
            {"4", "VO"},
            {"5", "Aux"},
        };
        int selectedBus = static_cast<int>(emitter->bus);
        if (selectedBus < 0 || selectedBus > kMaxBusIndex)
            selectedBus = kDefaultBusIndex;
        channelDropdown->SetOptions(channelOptions, selectedBus);
        channelDropdown->SetOnValueChanged(
            [editTarget](const std::string& value)
            {
                const std::optional<int64_t> parsedBus = ParseInt(value);
                if (!parsedBus || *parsedBus < 0 || *parsedBus > kMaxBusIndex)
                    return;
                const auto busIndex = static_cast<uint16_t>(*parsedBus);
                CommitAudioEmitterEdit(
                    editTarget, "Change Audio Emitter Bus",
                    [busIndex](Components::AudioEmitter& updated) { updated.bus = busIndex; });
            });
        channelDropdown->AddClass("inspector-dropdown");
        fieldContainer->AddChild(std::move(channelDropdown));
    }

    // Spatialized
    InspectorDrag::AddToggleRow(
        context.Parent, "Spatialized", emitter->spatialized,
        [editTarget](bool enabled)
        {
            CommitAudioEmitterEdit(
                editTarget, "Change Audio Emitter Spatialized",
                [enabled](Components::AudioEmitter& updated) { updated.spatialized = enabled; });
        },
        "Attenuate sound based on distance from the listener");

    // Loop
    InspectorDrag::AddToggleRow(
        context.Parent, "Loop", emitter->loop,
        [editTarget](bool enabled)
        {
            CommitAudioEmitterEdit(
                editTarget, "Change Audio Emitter Loop",
                [enabled](Components::AudioEmitter& updated) { updated.loop = enabled; });
        },
        "Loop playback when the audio clip ends");

    // Play on Start
    InspectorDrag::AddToggleRow(
        context.Parent, "Play on Start", emitter->playOnStart,
        [editTarget](bool enabled)
        {
            CommitAudioEmitterEdit(
                editTarget, "Change Audio Emitter Play on Start",
                [enabled](Components::AudioEmitter& updated) { updated.playOnStart = enabled; });
        },
        "Automatically begin playback when the scene starts");

    // Volume
    InspectorDrag::AddComponentFloatRowWithDrag<Components::AudioEmitter>(
        context.Parent, "Volume", emitter->volume, world, entity, notifications, undo,
        "Change Audio Emitter Volume",
        [](Components::AudioEmitter& updated, float volume) { updated.volume = volume; },
        emitter->volume,
        "Playback volume (0 = silent, 1 = full)", additionalEntities);

    InspectorDrag::AddComponentFloatRowWithDrag<Components::AudioEmitter>(
        context.Parent, "Pitch", emitter->pitch, world, entity, notifications, undo,
        "Change Audio Emitter Pitch",
        [](Components::AudioEmitter& updated, float pitch) { updated.pitch = pitch; },
        emitter->pitch,
        "Playback pitch multiplier (1 = normal, 2 = one octave up)", additionalEntities);

    // Distance falloff (spatialized emitters only).
    auto* attenuationField = InspectorUI::AddEnumRow(
        context.Parent, "Attenuation", kAttenuationModels,
        emitter->attenuation, "How volume falls off with distance from the listener");
    attenuationField->SetOnValueChanged(
        [editTarget](Components::AudioEmitterAttenuation attenuation)
        {
            CommitAudioEmitterEdit(
                editTarget, "Change Audio Emitter Attenuation",
                [attenuation](Components::AudioEmitter& updated) { updated.attenuation = attenuation; });
        });

    InspectorDrag::AddComponentFloatRowWithDrag<Components::AudioEmitter>(
        context.Parent, "Min Distance (m)", emitter->minDistance, world, entity, notifications, undo,
        "Change Audio Emitter Min Distance",
        [](Components::AudioEmitter& updated, float minDistance) { updated.minDistance = minDistance; },
        1.0f,
        "Distance from the listener, in world units, within which the sound plays at full volume. "
        "At least 0.01: the volume falls from there, so a smaller distance makes the sound much quieter from the first unit out",
        additionalEntities,
        kMinDistanceFloor);

    InspectorDrag::AddComponentFloatRowWithDrag<Components::AudioEmitter>(
        context.Parent, "Max Distance (m)", emitter->maxDistance, world, entity, notifications, undo,
        "Change Audio Emitter Max Distance",
        [](Components::AudioEmitter& updated, float maxDistance) { updated.maxDistance = maxDistance; },
        10000.0f,
        "Distance beyond which the volume stops falling; Linear reaches silence here",
        additionalEntities,
        0.0f);

    InspectorDrag::AddComponentFloatRowWithDrag<Components::AudioEmitter>(
        context.Parent, "Rolloff", emitter->rolloff, world, entity, notifications, undo,
        "Change Audio Emitter Rolloff",
        [](Components::AudioEmitter& updated, float rolloff) { updated.rolloff = rolloff; },
        1.0f,
        "How quickly the volume falls with distance (0 = no falloff, 1 = natural)",
        additionalEntities,
        0.0f);
}

} // namespace

void RegisterAudioEmitterInspector()
{
    InspectorRegistry::Get().RegisterComponentInspector<Components::AudioEmitter>(&BuildAudioEmitterInspector);

    Editor::EditorComponentTraits traits;
    traits.EnableToggleTooltip = "Switch this component on or off. Off stops its sound.";
    Editor::EditorComponentTraitsRegistry::Get().Register(
        ECS::GetComponentTypeId<Components::AudioEmitter>(), std::move(traits));
}

} // namespace GameEngine
