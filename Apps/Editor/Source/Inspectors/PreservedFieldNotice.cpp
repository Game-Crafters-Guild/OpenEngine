#include "Inspectors/PreservedFieldNotice.h"

#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EditorContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/UIElement.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

const ECS::PreservedField* FindPreservedField(const ECS::World& world, ECS::EntityHandle entity,
                                              ECS::ComponentTypeId typeId, std::string_view fieldName)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return nullptr;
    const std::vector<ECS::PreservedField>* fields = store->FieldsFor(entity);
    if (!fields)
        return nullptr;
    for (const ECS::PreservedField& f : *fields)
    {
        if (f.TypeId == typeId && EqualsIgnoreCase(f.Field, fieldName))
            return &f;
    }
    return nullptr;
}

// Keyed on the handle rather than the PreservedField pointer: discarding rewrites the store's
// vector, so any pointer into it dies with the erase. The scene changes: the next save writes it
// without the authored text, so the scene is marked as changed.
void DiscardPreservedField(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                           const std::string& field, const EditorContext* editorContext,
                           const std::function<void()>& onDiscarded)
{
    if (!world.IsValid(entity))
        return;
    world.GetUnresolvedComponents().DiscardField(entity, typeId, field);
    if (editorContext && editorContext->OnSceneDirty)
        editorContext->OnSceneDirty();
    if (onDiscarded)
        onDiscarded();
}

// The notice itself: what the user authored, that it could not be read, and the one action that
// resolves the disagreement toward the live value.
//
// `nameTheField` distinguishes the two placements. Inline above the row it describes, the field is
// already named by that row and repeating it is noise. Hoisted to the top of a component's section,
// nothing else says which field is meant, so the text carries the name.
void EmitNotice(UIElement* parent, ECS::World& world, ECS::EntityHandle entity,
                ECS::ComponentTypeId typeId, const ECS::PreservedField& pf, bool nameTheField,
                const EditorContext* editorContext, const std::function<void()>& onDiscarded)
{
    // The authored text first: it is the thing the user wrote and cannot see anywhere else.
    auto notice = std::make_unique<EditorUI::InspectorNotice>(
        nameTheField ? "Authored value \"" + pf.RawText + "\" for " + pf.Field +
                           " could not be read by this build. That field shows what it fell back "
                           "to; saving writes the authored value back, not that fallback."
                     : "Authored value \"" + pf.RawText +
                           "\" could not be read by this build. The field below shows what it fell "
                           "back to; saving writes the authored value back, not that fallback.");

    ECS::World* worldPtr = &world;
    const std::string authoredField = pf.Field;
    notice->SetAction("Discard preserved value",
                      "Forget the authored value: the next save writes this field's current value. This cannot "
                      "be undone",
                      [worldPtr, entity, typeId, authoredField, editorContext, onDiscarded]()
                      {
                          DiscardPreservedField(*worldPtr, entity, typeId, authoredField, editorContext,
                                                onDiscarded);
                      });
    parent->AddChild(std::move(notice));
}

// The notice of a kept line whose field the component does not have yet: the line, that the save
// keeps it, and the action that removes it.
void EmitAwaitedFieldNotice(UIElement* parent, ECS::World& world, ECS::EntityHandle entity,
                            ECS::ComponentTypeId typeId, const ECS::PreservedField& pf,
                            const EditorContext* editorContext, const std::function<void()>& onDiscarded)
{
    auto notice = std::make_unique<EditorUI::InspectorNotice>(
        "The line \"" + pf.Field + " = " + pf.RawText + "\" is kept: this component has no field named " +
        pf.Field + Scene::NearestFieldSuffix(typeId, pf.Field) +
        ". A save writes the line back, and the value applies when your code adds the field.");

    ECS::World* worldPtr = &world;
    const std::string authoredField = pf.Field;
    notice->SetAction("Remove line",
                      "Remove this line: the next save writes the scene without it. This cannot be undone",
                      [worldPtr, entity, typeId, authoredField, editorContext, onDiscarded]()
                      {
                          DiscardPreservedField(*worldPtr, entity, typeId, authoredField, editorContext,
                                                onDiscarded);
                      });
    parent->AddChild(std::move(notice));
}

// Appends a notice for each preserved field of `typeId` on `entity`: the kept lines of a missing field
// always, the other preserved fields when `withReadFailures`.
void AddComponentNotices(UIElement* parent, ECS::World& world, ECS::EntityHandle entity,
                         ECS::ComponentTypeId typeId, bool withReadFailures,
                         const EditorContext* editorContext, const std::function<void()>& onDiscarded)
{
    if (!parent)
        return;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const std::vector<ECS::PreservedField>* fields = store ? store->FieldsFor(entity) : nullptr;
    if (!fields)
        return;

    // A copy: a click on a notice's action erases from the vector that a loop over it would walk.
    std::vector<ECS::PreservedField> ofThisComponent;
    std::copy_if(fields->begin(), fields->end(), std::back_inserter(ofThisComponent),
                 [typeId, withReadFailures](const ECS::PreservedField& f)
                 { return f.TypeId == typeId && (f.AwaitsField || withReadFailures); });

    for (const ECS::PreservedField& pf : ofThisComponent)
    {
        if (pf.AwaitsField)
            EmitAwaitedFieldNotice(parent, world, entity, typeId, pf, editorContext, onDiscarded);
        else
            EmitNotice(parent, world, entity, typeId, pf, /*nameTheField=*/true, editorContext, onDiscarded);
    }
}

} // namespace

void AddPreservedFieldNotice(UIElement* parent, ECS::World& world, ECS::EntityHandle entity,
                             ECS::ComponentTypeId typeId, std::string_view fieldName,
                             const EditorContext* editorContext, std::function<void()> onDiscarded)
{
    if (!parent)
        return;
    const ECS::PreservedField* pf = FindPreservedField(world, entity, typeId, fieldName);
    if (!pf)
        return;

    EmitNotice(parent, world, entity, typeId, *pf, /*nameTheField=*/false, editorContext, onDiscarded);
}

void AddPreservedComponentFieldsNotice(UIElement* parent, ECS::World& world,
                                       ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                                       const EditorContext* editorContext, std::function<void()> onDiscarded)
{
    AddComponentNotices(parent, world, entity, typeId, /*withReadFailures=*/true, editorContext, onDiscarded);
}

void AddAwaitedFieldNotices(UIElement* parent, ECS::World& world, ECS::EntityHandle entity,
                            ECS::ComponentTypeId typeId, const EditorContext* editorContext,
                            std::function<void()> onDiscarded)
{
    AddComponentNotices(parent, world, entity, typeId, /*withReadFailures=*/false, editorContext, onDiscarded);
}

} // namespace GameEngine::Editor
