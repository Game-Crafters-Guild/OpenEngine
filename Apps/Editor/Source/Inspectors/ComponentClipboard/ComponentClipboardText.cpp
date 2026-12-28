#include "Inspectors/ComponentClipboard/ComponentClipboardText.h"

#include "Components/Spline/SplineComponent.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Entity.h"
#include "Inspectors/InspectorComponent/ComponentTitle.h"
#include "Logger/Logger.h"
#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr std::string_view kClipboardPrefix = "GE_COMPONENTS|";
constexpr int kHexBase = 16;
constexpr int kLayoutDigits = sizeof(ECS::ComponentLayoutFingerprint) * 2;

void AddRefusal(std::vector<std::string>& refusals, const std::vector<std::string>& names, std::string_view reason)
{
    if (!names.empty())
        refusals.push_back("Not pasted: " + Join(names, ", ") + ". " + std::string(reason));
}

// True for a component with a field that is an address in the process that made the copy.
bool HoldsAnAddress(ECS::ComponentTypeId typeId)
{
    return std::ranges::any_of(ECS::ComponentFieldRegistry::Get(typeId), [](const ECS::FieldInfo& field)
                               { return field.Type == ECS::FieldTypeId::Text; });
}
} // namespace

std::optional<CopiedComponent> CopyComponent(const ECS::World& world, ECS::EntityHandle entity,
                                             ECS::ComponentTypeId typeId)
{
    CopiedComponent copied{.Name = ComponentClipboardName(typeId),
                           .Layout = ECS::LayoutFingerprint(typeId),
                           .Origin = ClipboardOrigin::Of(world)};
    if (!world.CaptureComponentBytes(entity, typeId, copied.Bytes))
        return std::nullopt;
    if (typeId == ECS::GetComponentTypeId<Components::SplineComponent>())
        copied.Spline = CopiedSpline::Of(world, entity);
    return copied;
}

std::string ComponentClipboardName(ECS::ComponentTypeId typeId)
{
    std::string title = ComponentTitle(typeId);
    ECS::ComponentTypeId found{};
    if (TryFindComponentTypeByTitle(title, found) && found == typeId)
        return title;
    const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(typeId);
    return info ? info->Name : title;
}

bool TryFindCopiedComponentType(const std::string& name, ECS::ComponentTypeId& out)
{
    if (TryFindComponentTypeByTitle(name, out))
        return true;
    out = ECS::ComponentRegistry::GetComponentTypeId(name);
    return out != 0;
}

std::string EncodeComponentClipboard(std::span<const CopiedComponent> components)
{
    std::string text(kClipboardPrefix);
    for (const CopiedComponent& component : components)
    {
        text += component.Name + "|" + FormatHex(component.Layout, kLayoutDigits) + "|";
        AppendHexBytes(text, component.Bytes);
        text += '|';
        AppendHexBytes(text, component.Spline.Config);
        text += "|" + component.Origin.Session + "|" + component.Origin.World + "\n";
    }
    return text;
}

bool DecodeComponentClipboard(std::string_view text, std::vector<CopiedComponent>& outComponents)
{
    outComponents.clear();
    // Each line ends with a line break, so text that was cut short is refused.
    if (!text.starts_with(kClipboardPrefix) || !text.ends_with('\n'))
        return false;
    text.remove_prefix(kClipboardPrefix.size());
    text.remove_suffix(1);
    for (std::string_view line : Split(text, '\n'))
    {
        // A browser on Windows gives each line break back as "\r\n".
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        const std::vector<std::string_view> fields = Split(line, '|');
        if (fields.size() != 6 || fields[0].empty())
            return false;
        const std::optional<std::uint64_t> layout = ParseUnsigned(fields[1], kHexBase);
        CopiedComponent component;
        if (!layout || !ParseHexBytes(fields[2], component.Bytes) || !ParseHexBytes(fields[3], component.Spline.Config))
            return false;
        component.Name = fields[0];
        component.Layout = *layout;
        component.Origin = {std::string(fields[4]), std::string(fields[5])};
        outComponents.push_back(std::move(component));
    }
    return !outComponents.empty();
}

ComponentClipboardPaste ResolveComponentPaste(std::string_view text)
{
    ComponentClipboardPaste paste;
    std::vector<CopiedComponent> copied;
    if (!DecodeComponentClipboard(text, copied))
        return paste;

    ECS::StoredRestoreLog log;
    std::vector<std::string> unknownTypes;
    std::vector<std::string> changedLayouts;
    std::vector<std::string> damagedValues;
    std::vector<std::string> addresses;
    std::vector<std::string> damagedPoints;
    for (CopiedComponent& component : copied)
    {
        ECS::ComponentTypeId typeId{};
        if (!TryFindCopiedComponentType(component.Name, typeId))
        {
            unknownTypes.push_back(std::move(component.Name));
            continue;
        }
        if (HoldsAnAddress(typeId))
        {
            addresses.push_back(ComponentTitle(typeId));
            continue;
        }
        const std::optional<ECS::KnownComponentLayout> layout = ECS::FindKnownLayout(typeId, component.Layout);
        if (layout && component.Bytes.size() != layout->Size)
        {
            damagedValues.push_back(ComponentTitle(typeId));
            continue;
        }
        if ((typeId == ECS::GetComponentTypeId<Components::SplineComponent>()) != component.Spline.IsReadable())
        {
            damagedPoints.push_back(ComponentTitle(typeId));
            continue;
        }
        std::span<const std::uint8_t> bytes(component.Bytes);
        std::vector<std::uint8_t> remapped;
        if (!layout || !ECS::StoredBytesInCurrentLayout(typeId, layout->Revision, bytes, remapped, &log, {}))
        {
            changedLayouts.push_back(ComponentTitle(typeId));
            continue;
        }
        paste.Components.push_back({typeId, remapped.empty() ? std::move(component.Bytes) : std::move(remapped),
                                    std::move(component.Spline), std::move(component.Origin)});
        paste.Titles.push_back(ComponentTitle(typeId));
    }
    std::vector<std::string> refusals;
    AddRefusal(refusals, unknownTypes,
               "This editor has no component of that name. Load the module or build the script that has it, then "
               "paste again.");
    AddRefusal(refusals, changedLayouts,
               "The fields changed since the copy. Copy the component again, then paste.");
    AddRefusal(refusals, damagedValues,
               "The copied text holds a wrong number of bytes. Copy the component again, then paste.");
    AddRefusal(refusals, addresses,
               "The copied text names memory of the editor that made the copy. Set the values by hand.");
    AddRefusal(refusals, damagedPoints,
               "The copied text does not hold the points of the spline. Copy the component again, then paste.");
    paste.Refusal = Join(refusals, " ");
    if (!paste.Refusal.empty())
        Logger::Log::Warning("[Editor] {}", paste.Refusal);
    return paste;
}

} // namespace GameEngine::Editor
