#include "Inspectors/PreservedFieldNotice.h"

#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EditorContext.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/UIElement.h"
#include "UndoRedo/EntityComponentsEdit.h"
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

// Drops the kept line of `field` as the step `label` of the history. `field` and `onDiscarded` are copies: the step can
// destroy the button that has them.
void DiscardPreservedField(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId, std::string field,
                           const std::string& label, const EditorContext* editorContext,
                           std::function<void()> onDiscarded)
{
    const auto discard = [&]
    {
        if (!world.GetUnresolvedComponents().DiscardField(entity, typeId, field))
            return false;
        // A reader of the component can also read its kept fields: the component counts as written.
        world.StampComponentWriteBatch(&entity, 1, typeId);
        return true;
    };
    (void)CommitAnnouncedComponentsEdit(world, entity, editorContext ? editorContext->UndoRedo : nullptr,
                                        editorContext ? editorContext->ChangeNotifications : nullptr, label,
                                        {&typeId, 1}, discard);
    if (onDiscarded)
        onDiscarded();
}

// The text of the notice of a kept link, or of a value that this build cannot read. A named field stands first.
std::string NoticeText(const ECS::World& world, const ECS::PreservedField& pf, bool nameTheField)
{
    if (const std::string link = Scene::DescribeKeptLink(world, pf); !link.empty())
        return nameTheField ? pf.Field + ": " + link : link;
    return nameTheField ? "Authored value \"" + pf.RawText + "\" for " + pf.Field +
                              " could not be read by this build. That field shows what it fell back "
                              "to; saving writes the authored value back, not that fallback."
                        : "Authored value \"" + pf.RawText +
                              "\" could not be read by this build. The field below shows what it fell "
                              "back to; saving writes the authored value back, not that fallback.";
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
    auto notice = std::make_unique<EditorUI::InspectorNotice>(NoticeText(world, pf, nameTheField));

    ECS::World* worldPtr = &world;
    const std::string authoredField = pf.Field;
    notice->SetAction("Discard preserved value",
                      "Forget the authored value: the next save writes this field's current value.",
                      [worldPtr, entity, typeId, authoredField, editorContext, onDiscarded]()
                      {
                          DiscardPreservedField(*worldPtr, entity, typeId, authoredField, "Discard Preserved Value",
                                                editorContext, onDiscarded);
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
    notice->SetAction("Remove line", "Remove this line: the next save writes the scene without it.",
                      [worldPtr, entity, typeId, authoredField, editorContext, onDiscarded]()
                      {
                          DiscardPreservedField(*worldPtr, entity, typeId, authoredField, "Remove Line", editorContext,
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
