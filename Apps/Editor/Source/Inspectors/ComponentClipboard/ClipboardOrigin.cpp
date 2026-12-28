#include "Inspectors/ComponentClipboard/ClipboardOrigin.h"

#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Entity.h"
#include "Inspectors/InspectorComponent/ComponentTitle.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace GameEngine::Editor
{
namespace
{
// Whether `run` is a field that holds one link, and no list.
bool IsFieldWithOneLink(ECS::ComponentTypeId typeId, const ECS::EntityFieldRun& run)
{
    return std::ranges::any_of(ECS::ComponentFieldRegistry::Get(typeId), [&run](const ECS::FieldInfo& field)
                               { return field.Offset == run.Offset && field.Size == sizeof(ECS::EntityHandle); });
}
} // namespace

ClipboardOrigin ClipboardOrigin::Of(const ECS::World& world)
{
    static const std::string session = GUID::Generate().ToString();
    const ECS::EntityHandleRun run = world.GetEntityHandleRun();
    return {session, std::to_string(run.WorldId) + "." + std::to_string(run.Epoch)};
}

std::vector<std::string> LeaveOutWhatIsNotHere(const ECS::World& world, ECS::EntityHandle entity,
                                               ECS::ComponentTypeId typeId, const ClipboardOrigin& origin,
                                               std::span<std::uint8_t> values)
{
    const ClipboardOrigin here = ClipboardOrigin::Of(world);
    const bool isOfThisWorld = origin.Session == here.Session && origin.World == here.World;
    std::vector<std::string> leftOut;
    std::vector<std::uint8_t> present;
    (void)world.CaptureComponentBytes(entity, typeId, present);
    std::vector<ECS::EntityFieldRun> links;
    ECS::ComponentFieldRegistry::AppendEntityFields(typeId, links);
    for (const ECS::EntityFieldRun& run : links)
    {
        const bool keepsPresent = !present.empty() && IsFieldWithOneLink(typeId, run);
        for (std::uint32_t index = 0; index < run.Count; ++index)
        {
            const std::size_t offset = run.Offset + index * sizeof(ECS::EntityHandle);
            ECS::EntityHandle linked;
            std::memcpy(&linked, values.data() + offset, sizeof(linked));
            if (!linked.IsValid() || (isOfThisWorld && world.IsValid(linked)))
                continue;
            linked = {};
            if (keepsPresent)
                std::memcpy(&linked, present.data() + offset, sizeof(linked));
            std::memcpy(values.data() + offset, &linked, sizeof(linked));
            const std::string name = ComponentTitle(typeId) + "." + std::string(run.Field);
            if (std::ranges::find(leftOut, name) == leftOut.end())
                leftOut.push_back(name);
        }
    }
    if (typeId == ECS::GetComponentTypeId<Components::MeshRenderer>())
    {
        Components::MeshRenderer renderer;
        std::memcpy(&renderer, values.data(), sizeof(renderer));
        // All scenes of an editor share the mesh of a model. A mesh without one ends with the object that made it.
        const bool hasModel = !renderer.modelAssetGuid.IsNull();
        if (renderer.meshGpuHandleId != 0 && (hasModel ? origin.Session != here.Session : !isOfThisWorld))
        {
            if (!hasModel)
                leftOut.push_back(ComponentTitle(typeId) + ".Mesh");
            renderer.meshGpuHandleId = 0;
            std::memcpy(values.data(), &renderer, sizeof(renderer));
        }
    }
    return leftOut;
}

} // namespace GameEngine::Editor
