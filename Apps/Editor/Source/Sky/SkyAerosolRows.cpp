#include "Sky/SkyEnvironment/SkyEnvironmentInspector.h"

#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Rendering/Sky/SkyAerosol.h"
#include "Sky/SkyEnvironment/SkyEnvironmentEdit.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Slider.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
namespace SkyAerosolRowsDetail
{

constexpr const char* kPresetTooltip =
    "How much haze the air holds. Changes the sky, the sun's color and brightness, and the skylight. "
    "Haze over distant ground and objects comes from the Height Fog Effect.";
constexpr const char* kOpticalDepthTooltip =
    "Haze in the air: 0.005 is clean mountain air, 1.0 is dense haze. "
    "A value off a preset sets Preset to Custom.";
constexpr const char* kCustomText = "Custom";
constexpr const char* kMixedText = "Mixed";
constexpr float kPresetMatchEpsilon = 1e-6f;

std::vector<Dropdown::Option> BuildPresetOptions()
{
    std::vector<Dropdown::Option> options;
    options.reserve(Rendering::kSkyAerosolNamedPresetCount);
    for (uint8_t i = 0; i < Rendering::kSkyAerosolNamedPresetCount; ++i)
    {
        const auto preset = static_cast<Rendering::SkyAerosolPreset>(i);
        const std::string label(Rendering::SkyAerosolPresetLabel(preset));
        const std::string description(Rendering::SkyAerosolPresetDescription(preset));
        options.push_back({label, label, {}, {}, {}, description});
    }
    return options;
}

int PresetDropdownIndex(const Components::SkyEnvironment* sky)
{
    if (!sky)
        return -1;
    const uint8_t index = static_cast<uint8_t>(sky->AerosolPreset);
    return index < Rendering::kSkyAerosolNamedPresetCount ? static_cast<int>(index) : -1;
}

float ActiveOpticalDepth(const Components::SkyEnvironment* sky)
{
    if (!sky)
        return Rendering::SkyAerosol::kCrispDayOpticalDepth;
    if (sky->AerosolPreset == Rendering::SkyAerosolPreset::Custom)
        return Rendering::SanitisedAerosolOpticalDepth(sky->AerosolOpticalDepth);
    return Rendering::SkyAerosolOpticalDepthForPreset(sky->AerosolPreset);
}

void ApplyOpticalDepthForStartPreset(Components::SkyEnvironment& updated,
                                     Rendering::SkyAerosolPreset startPreset,
                                     float rawValue)
{
    const float clamped = Rendering::SanitisedAerosolOpticalDepth(rawValue);
    if (startPreset != Rendering::SkyAerosolPreset::Custom)
    {
        const float presetAod = Rendering::SkyAerosolOpticalDepthForPreset(startPreset);
        const float displayedPresetAod = std::round(presetAod * 1000.0f) / 1000.0f;
        if (std::fabs(clamped - presetAod) < kPresetMatchEpsilon ||
            std::fabs(clamped - displayedPresetAod) < kPresetMatchEpsilon)
        {
            updated.AerosolPreset = startPreset;
            updated.AerosolOpticalDepth = presetAod;
            return;
        }
    }
    updated.AerosolOpticalDepth = clamped;
    updated.AerosolPreset = Rendering::SkyAerosolPreset::Custom;
}

struct EntityStartPreset
{
    ECS::EntityHandle Entity{};
    Rendering::SkyAerosolPreset Preset = Rendering::SkyAerosolPreset::CrispDay;
};

// Keeps the Preset dropdown and sibling Optical depth controls synchronized across preset picks,
// slider drags, typed input, multi-selection, undo/redo, and external component edits. Owned by
// the Preset dropdown callback so its notification subscription releases when the row tears down.
struct SkyAerosolRowSync
{
    ECS::World* World = nullptr;
    ECS::EntityHandle Entity{};
    std::vector<ECS::EntityHandle> Extras;
    Editor::EditorChangeNotifications* Notifications = nullptr;
    Editor::UndoRedoService* Undo = nullptr;
    Dropdown* Preset = nullptr;
    Slider* AodSlider = nullptr;
    FloatField* AodField = nullptr;
    bool EditingField = false;
    bool EditActive = false;
    std::vector<EntityStartPreset> StartPresets;
    std::vector<Rendering::SkyAerosolPreset> ActiveApplyPresets;
    size_t ApplyPresetCursor = 0;
    Editor::EditorChangeNotifications::SubscriptionToken Subscription{};

    ~SkyAerosolRowSync()
    {
        if (Notifications && Subscription)
            Notifications->Unsubscribe(Subscription);
    }

    bool TracksEntity(ECS::EntityHandle candidate) const
    {
        if (candidate == Entity)
            return true;
        return std::find(Extras.begin(), Extras.end(), candidate) != Extras.end();
    }

    void CaptureStartPresets()
    {
        StartPresets.clear();
        EditActive = true;
        if (!World)
            return;
        if (const auto* primary = World->GetComponent<Components::SkyEnvironment>(Entity))
            StartPresets.push_back({Entity, primary->AerosolPreset});
        for (const ECS::EntityHandle extra : Extras)
        {
            if (const auto* peer = World->GetComponent<Components::SkyEnvironment>(extra))
                StartPresets.push_back({extra, peer->AerosolPreset});
        }
    }

    Rendering::SkyAerosolPreset LookupStartPreset(ECS::EntityHandle candidate,
                                                  Rendering::SkyAerosolPreset fallback) const
    {
        for (const EntityStartPreset& entry : StartPresets)
        {
            if (entry.Entity == candidate)
                return entry.Preset;
        }
        return fallback;
    }

    void PrepareApplyPass()
    {
        ActiveApplyPresets.clear();
        ApplyPresetCursor = 0;
        if (!World)
            return;
        if (const auto* primary = World->GetComponent<Components::SkyEnvironment>(Entity))
            ActiveApplyPresets.push_back(LookupStartPreset(Entity, primary->AerosolPreset));
        for (const ECS::EntityHandle extra : Extras)
        {
            if (const auto* peer = World->GetComponent<Components::SkyEnvironment>(extra))
                ActiveApplyPresets.push_back(LookupStartPreset(extra, peer->AerosolPreset));
        }
    }

    void ApplyOpticalDepth(Components::SkyEnvironment& updated, float rawValue)
    {
        const Rendering::SkyAerosolPreset startPreset =
            ApplyPresetCursor < ActiveApplyPresets.size()
                ? ActiveApplyPresets[ApplyPresetCursor++]
                : updated.AerosolPreset;
        ApplyOpticalDepthForStartPreset(updated, startPreset, rawValue);
    }

    void ResetEditState()
    {
        EditActive = false;
        StartPresets.clear();
        ActiveApplyPresets.clear();
        ApplyPresetCursor = 0;
    }

    static void RunEdit(std::weak_ptr<SkyAerosolRowSync> weakSync,
                        std::function<void(float)> handler,
                        float value, bool typing, bool isCommit)
    {
        if (auto locked = weakSync.lock())
        {
            locked->EditingField = typing;
            if (!locked->EditActive)
                locked->CaptureStartPresets();
            locked->PrepareApplyPass();
        }
        handler(value);
        if (auto locked = weakSync.lock())
        {
            if (isCommit)
                locked->ResetEditState();
            locked->Refresh();
        }
    }

    static void RunCancel(std::weak_ptr<SkyAerosolRowSync> weakSync,
                          std::function<void()> cancel)
    {
        if (auto locked = weakSync.lock())
        {
            locked->EditingField = false;
            locked->ResetEditState();
        }
        cancel();
        if (auto locked = weakSync.lock())
            locked->Refresh();
    }

    static void RunPresetPick(std::weak_ptr<SkyAerosolRowSync> weakSync)
    {
        ECS::World* world = nullptr;
        ECS::EntityHandle entity{};
        std::vector<ECS::EntityHandle> extras;
        Editor::EditorChangeNotifications* notifications = nullptr;
        Editor::UndoRedoService* undo = nullptr;
        auto chosen = Rendering::SkyAerosolPreset::CrispDay;
        {
            auto locked = weakSync.lock();
            if (!locked || !locked->World || !locked->Preset)
                return;
            const int index = locked->Preset->GetSelectedIndex();
            if (index < 0 || index >= static_cast<int>(Rendering::kSkyAerosolNamedPresetCount))
                return;
            locked->EditingField = false;
            locked->ResetEditState();
            chosen = static_cast<Rendering::SkyAerosolPreset>(index);
            world = locked->World;
            entity = locked->Entity;
            extras = locked->Extras;
            notifications = locked->Notifications;
            undo = locked->Undo;
        }
        const float opticalDepth = Rendering::SkyAerosolOpticalDepthForPreset(chosen);
        Editor::CommitSkyEnvironmentEdit(
            world, entity, extras, notifications, undo, "Change Sky Atmosphere Preset",
            [chosen, opticalDepth](Components::SkyEnvironment& updated) {
                updated.AerosolPreset = chosen;
                updated.AerosolOpticalDepth = opticalDepth;
            });
        if (auto locked = weakSync.lock())
            locked->Refresh();
    }

    void OnComponentChanged(const Editor::EditorChangeNotifications::ComponentChangedEvent& event)
    {
        if (event.world == World && TracksEntity(event.entity) &&
            event.componentType == ECS::GetComponentTypeId<Components::SkyEnvironment>())
            Refresh();
    }

    void Refresh()
    {
        if (!World || !Preset)
            return;

        const auto* primary = World->GetComponent<Components::SkyEnvironment>(Entity);
        const float primaryAod = ActiveOpticalDepth(primary);
        bool presetMixed = false;
        bool aodMixed = false;

        if (primary)
        {
            for (const ECS::EntityHandle extra : Extras)
            {
                const auto* other = World->GetComponent<Components::SkyEnvironment>(extra);
                if (!other)
                    continue;
                if (other->AerosolPreset != primary->AerosolPreset)
                    presetMixed = true;
                if (std::fabs(ActiveOpticalDepth(other) - primaryAod) >= kPresetMatchEpsilon)
                    aodMixed = true;
            }
        }

        // An open list belongs to the user: never move selection while the popup is open.
        if (!Preset->IsMenuOpen())
        {
            if (presetMixed)
            {
                Preset->SetSelectedIndexWithoutNotify(-1);
                Preset->SetNoSelectionText(kMixedText);
            }
            else
            {
                const int targetIndex = PresetDropdownIndex(primary);
                Preset->SetSelectedIndexWithoutNotify(targetIndex);
                if (targetIndex < 0)
                    Preset->SetNoSelectionText(kCustomText);
            }
        }

        if (AodSlider)
            AodSlider->SetValueWithoutNotify(primaryAod);

        // Never overwrite the number box while the user is typing into it (e.g. typing "0" on the
        // way to "0.35" must not rewrite the text to the lower bound "0.005").
        if (AodField && !EditingField)
        {
            if (aodMixed)
                AodField->SetMixed();
            else
                AodField->SetValueWithoutNotify(primaryAod);
        }
    }
};

} // namespace SkyAerosolRowsDetail

void AddSkyAerosolRows(UIElement* parent, const InspectorContext& ctx)
{
    namespace Detail = SkyAerosolRowsDetail;

    if (!parent || !ctx.World || !ctx.Entity.IsValid())
        return;

    const auto* sky = ctx.World->GetComponent<Components::SkyEnvironment>(ctx.Entity);
    if (!sky)
        return;

    const int initialIndex = Detail::PresetDropdownIndex(sky);
    Dropdown* preset = InspectorUI::AddDropdownRow(
        parent, "Preset", Detail::BuildPresetOptions(), initialIndex, Detail::kPresetTooltip);
    if (!preset)
        return;
    preset->SetNoSelectionText(Detail::kCustomText);
    preset->SetSelectedIndexWithoutNotify(initialIndex);

    const float minAod = Rendering::SkyAerosol::kMinOpticalDepth;
    const float maxAod = Rendering::SkyAerosol::kMaxOpticalDepth;
    const float initialAod = Detail::ActiveOpticalDepth(sky);
    auto sliderRow = InspectorDrag::AddSliderWithFloatValueRow(
        parent, "Optical depth", initialAod, minAod, maxAod, Detail::kOpticalDepthTooltip);
    Slider* slider = sliderRow.Slider;
    FloatField* valueField = sliderRow.ValueField;
    if (!slider || !valueField)
        return;

    // Display three decimal places and clamp typed or scrubbed input to the valid optical depth range.
    valueField->SetFixedDecimalPlaces(3);
    valueField->SetValueRange(minAod, maxAod);

    auto sync = std::make_shared<Detail::SkyAerosolRowSync>();
    sync->World = ctx.World;
    sync->Entity = ctx.Entity;
    sync->Extras = InspectorDrag::GetAdditionalEntities(ctx);
    sync->Notifications = ctx.ChangeNotifications;
    sync->Undo = ctx.Undo;
    sync->Preset = preset;
    sync->AodSlider = slider;
    sync->AodField = valueField;
    sync->Refresh();

    const std::weak_ptr<Detail::SkyAerosolRowSync> weakSync = sync;
    if (sync->Notifications)
    {
        sync->Subscription = sync->Notifications->SubscribeComponentChanged(
            [weakSync](const Editor::EditorChangeNotifications::ComponentChangedEvent& event) {
                if (auto locked = weakSync.lock())
                    locked->OnComponentChanged(event);
            });
    }

    // The Preset row is built first (and destroyed first when parent tears down), so owning `sync`
    // here unsubscribes Notifications before the sibling Optical depth controls are destroyed.
    preset->SetOnValueChanged([sync](const std::string&) { Detail::SkyAerosolRowSync::RunPresetPick(sync); });

    auto handlers = InspectorDrag::MakeComponentInteractiveHandlers<Components::SkyEnvironment, float>(
        ctx.World, ctx.Entity, ctx.ChangeNotifications, ctx.Undo, "Change Sky Aerosol Optical Depth",
        [weakSync](Components::SkyEnvironment& updated, float rawValue) {
            if (auto locked = weakSync.lock())
                locked->ApplyOpticalDepth(updated, rawValue);
            else
                Detail::ApplyOpticalDepthForStartPreset(updated, updated.AerosolPreset, rawValue);
        },
        sync->Extras);

    valueField->SetOnValueChanging([weakSync, preview = handlers.Preview](const float& v) {
        Detail::SkyAerosolRowSync::RunEdit(weakSync, preview, v, /*typing=*/true, /*isCommit=*/false);
    });
    valueField->SetOnValueChanged([weakSync, commit = handlers.Commit](const float& v) {
        Detail::SkyAerosolRowSync::RunEdit(weakSync, commit, v, /*typing=*/false, /*isCommit=*/true);
    });
    slider->SetOnValueChanging([weakSync, preview = handlers.Preview](const float& v) {
        Detail::SkyAerosolRowSync::RunEdit(weakSync, preview, v, /*typing=*/false, /*isCommit=*/false);
    });
    slider->SetOnValueChanged([weakSync, commit = handlers.Commit](const float& v) {
        Detail::SkyAerosolRowSync::RunEdit(weakSync, commit, v, /*typing=*/false, /*isCommit=*/true);
    });
    if (handlers.Cancel)
    {
        InspectorDrag::SetSliderRowCancel(
            slider, valueField, [weakSync, cancel = std::move(handlers.Cancel)]() {
                Detail::SkyAerosolRowSync::RunCancel(weakSync, cancel);
            });
    }
    InspectorDrag::SetupLabelDragSlider(
        sliderRow.Label, slider, nullptr, nullptr, Rendering::SkyAerosol::kCrispDayOpticalDepth);
}

} // namespace GameEngine
