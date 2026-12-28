#pragma once

#include "ECS/ECS.h" // EntityHandle + EntityHandleHash
#include "Types/StringUtils.h"

#include <cctype>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{

// One scene component captured verbatim at load time because its type was not registered yet
// (typically a user's native C++ component whose module is still compiling when the scene loads).
// Name + Props keep the AUTHORED spelling (trimmed) straight from the .scene file so a save
// echoes the input bytes. Only the id of a [resource] (`#id`) is the asset reference here, because the
// id means nothing outside its file. Consumers that resolve them (schema/registry lookups) match
// case-insensitively. An empty Props list means a bare "add defaults" line.
struct PreservedComponent
{
    std::string Name;                                       // e.g. "Jumpable"
    std::vector<std::pair<std::string, std::string>> Props; // {propNameAuthored, rawValue}
    // The entity that each entity id in Props named in the scope of the load that kept the component,
    // by id. An apply after the type registers resolves an entity field through it; a clone into another
    // world remaps it as it remaps an entity field. An id that found no object in its subscene has the subscene here.
    std::vector<std::pair<std::string, EntityHandle>> NamedEntities;

    // Puts each line of `newer` in the place of the line of its property, in any letter case, or after the last line.
    void TakeLines(PreservedComponent newer);

    bool operator==(const PreservedComponent&) const = default;
};

// One field of a KNOWN component whose authored text this binary cannot represent — typically an
// enumerator added to the .scene by a newer build than the one loading it. The component itself
// loaded and its other fields are live; only this one assignment could not be applied, so the field
// fell back to a default. Keeping the authored text here is what stops a save from writing that
// default over the user's data.
struct PreservedField
{
    std::string Component; // authored component name, e.g. "SplineFence"
    std::string Field;     // authored property key, e.g. "grade"
    std::string RawText;   // the authored value, verbatim; with AwaitsField, as in PreservedComponent::Props

    // What the FIELD ITSELF held immediately after the failed apply. The save-side substitution
    // stands only while the field still has those exact bytes: anything that writes this field
    // changes them, and from then on the live value is the truth. The field is found by its name at
    // each use, because a hot reload can move it.
    //
    // Field-scoped BY CONSTRUCTION, which is what makes it survive the things that defeat coarser
    // signals. Adding a component to the entity relocates the row without changing the preserved
    // component's bytes. A write to a SIBLING field of the same component lands in a different byte
    // range. No chunk-scoped or entity-scoped state is consulted at all, so there is no shared
    // counter an unrelated edit could bump.
    //
    // A write that sets the field to exactly its fallback bytes is invisible here. Do NOT "close" it
    // with a broader signal — a column version, a per-component dirty flag, anything entity- or
    // chunk-scoped — because every such signal is tripped by unrelated edits and retires live overrides,
    // which is the data loss this table exists to prevent. A step of the editor knows the fields that it
    // writes: it drops the line itself, and its undo gives it back (EndReplacedLines, DiscardField).
    ComponentTypeId TypeId = 0;
    std::uint32_t FieldSize = 0; // 0 => no reflected FieldInfo; the string tier below applies
    std::vector<std::uint8_t> FallbackBytes;

    // String tier, for a field of a component with a hand-written schema, which has no reflected FieldInfo:
    // what the field serializes to after the load of the block, made without a save, because a save can write
    // the same value in another way (an asset path, an entity id). FallbackBytes holds the whole component.
    //
    // A write to the field changes both. The bytes alone change with a sibling field, and the text alone can
    // change with a module that loads later. When a store beside the component holds the value (the points of a
    // spline), a write changes the text alone, and a save compares only the text.
    std::string FallbackText;

    // The component had no field of this name when the line was read, or a reload took the field away: a module may
    // add the field later. A save writes the line after the other lines of the component, and the kept-component
    // apply (Scene::ResolveKeptComponents) sets the field once the component has it.
    // When a reload took the field away, FallbackText is what a save wrote for its last value. A restore of the same
    // value leaves the line as it is (Scene::KeepStoredValues): RawText can be one that no load could read.
    bool AwaitsField = false;

    // For an AwaitsField line: the entity that its entity id named in the scope of the load, as
    // PreservedComponent::NamedEntities holds them. For a link that found no object in its subscene: the subscene. For
    // a link whose id named no object at all: that id, with no entity. A clone into another world remaps the entity.
    std::vector<std::pair<std::string, EntityHandle>> NamedEntities;

    // Only in a copy that is stored beside component bytes: at the capture, a write to the field had replaced the line.
    // The copy has the line because an undo of that write makes it stand again. When the field is gone at the restore,
    // the restore drops the line: the old text must not come back in the place of the written value.
    bool WasReplaced = false;

    bool operator==(const PreservedField&) const = default;
};

// Per-World side-table for scene data this binary could not turn into live components. Three kinds,
// deliberately separate because they resolve on different events:
//   - PreservedComponent: the whole TYPE was unknown; resolves when a module registers the type.
//   - PreservedField:     the type is known but one VALUE was unrepresentable; resolves when the
//                         value becomes representable, or is superseded by a real write. An entry
//                         with AwaitsField names a field the type does not have; it resolves when a
//                         module adds the field.
//   - Unresolved reference: an asset reference loaded, but its GUID named no asset and the
//                         component keeps only the GUID. The GUID is kept here with the path the scene
//                         authored, so a save writes the path back and the editor can name it; once
//                         the GUID resolves the save writes the asset's own path instead and the entry
//                         no longer matters.
// This lives OUTSIDE ECS archetype storage: components must be trivially copyable (they are memcpy'd
// between chunks), and this holds std::string/std::vector. The first two kinds are keyed by
// EntityHandle so an entry survives the load -> (later) module-load -> save timeline, after which the
// editor's re-apply pass instantiates the now-registered type and erases the entry. Main-thread
// access only.
class UnresolvedComponentStore
{
  public:
    // Keeps the lines of `component` on `entity`. In a component that the entity keeps under the same name already, in
    // any letter case, each line takes the place of the line of its property. The two stay apart when an id names an
    // entity in the lines of one, and another entity or none in the lines of the other.
    void Add(EntityHandle entity, PreservedComponent component);

    // Makes `components`, joined as Add joins them, all that `entity` keeps under the name `componentName`, in any
    // letter case. They take the place of the ones there, so a save writes the names in the same order. True when that
    // changed what the entity keeps.
    bool Replace(EntityHandle entity, std::string_view componentName, std::vector<PreservedComponent> components);

    // The component that `entity` keeps under the name `componentName`, in any letter case; null when there is none.
    const PreservedComponent* FindComponent(EntityHandle entity, std::string_view componentName) const;

    void AddField(EntityHandle entity, PreservedField field)
    {
        m_FieldsByEntity[entity].push_back(std::move(field));
    }

    // Empty() answers only for whole preserved COMPONENTS, because that is what its existing callers
    // (the save re-emit and the editor re-apply pass) iterate. Field overrides have their own probe.
    bool Empty() const { return m_ByEntity.empty(); }
    bool FieldsEmpty() const { return m_FieldsByEntity.empty(); }

    // Drops every entry of every kind. World::Clear uses this; clearing one table and forgetting
    // another would leak a previous scene's overrides onto the next one's entity handles.
    void Clear()
    {
        m_ByEntity.clear();
        m_FieldsByEntity.clear();
        m_ReferencePathsByGuid.clear();
    }

    // Record an asset reference whose GUID named no asset, with the path the scene text authored
    // for it (empty when it authored none). `guid` is the GUID's canonical text (this module has
    // no GUID type). A later path replaces the earlier one, and an empty path replaces nothing.
    // References that authored different paths for one GUID all save with the last path loaded; a load
    // that adds a scene to the world gives the paths of the open scenes back.
    void NoteUnresolvedReference(std::string guid, std::string authoredPath)
    {
        std::string& path = m_ReferencePathsByGuid[std::move(guid)];
        if (!authoredPath.empty())
            path = std::move(authoredPath);
    }

    // The authored path recorded for an unresolved `guid` (empty when the scene authored none), or
    // null when the GUID was not recorded as unresolved.
    const std::string* FindUnresolvedReference(const std::string& guid) const
    {
        auto it = m_ReferencePathsByGuid.find(guid);
        return it == m_ReferencePathsByGuid.end() ? nullptr : &it->second;
    }

    // Drop the field overrides belonging to one component of one entity. Removing the component
    // destroys the instance those overrides describe: a later re-add is a NEW component holding
    // defaults, and the previous load's authored text must not reappear on it.
    void EraseFieldsOfComponent(EntityHandle entity, ComponentTypeId typeId)
    {
        auto it = m_FieldsByEntity.find(entity);
        if (it == m_FieldsByEntity.end())
            return;
        std::vector<PreservedField>& fields = it->second;
        std::erase_if(fields, [typeId](const PreservedField& f) { return f.TypeId == typeId; });
        if (fields.empty())
            m_FieldsByEntity.erase(it);
    }

    // Drop one field's override outright: a later line for the field takes its place, or the user says so.
    //
    // The byte comparison cannot see a write that sets the field to exactly its fallback, so each editor
    // write of a whole component or of a named field calls this for the fields that it wrote. A user who ACCEPTS
    // the value the field fell back to does it in the inspector, which shows the authored text it could not
    // read and offers to discard it. Matching is case-insensitive on the authored key, which is the
    // spelling the inspector displays.
    bool DiscardField(EntityHandle entity, ComponentTypeId typeId, std::string_view authoredField)
    {
        auto it = m_FieldsByEntity.find(entity);
        if (it == m_FieldsByEntity.end())
            return false;
        const auto equalsFold = [](std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
                return false;
            const auto lower = [](char c)
            { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                if (lower(a[i]) != lower(b[i]))
                    return false;
            }
            return true;
        };
        const std::size_t before = it->second.size();
        std::erase_if(it->second,
                      [&](const PreservedField& f)
                      { return f.TypeId == typeId && equalsFold(f.Field, authoredField); });
        const bool erased = it->second.size() != before;
        if (it->second.empty())
            m_FieldsByEntity.erase(it);
        return erased;
    }

    // The kept line of `entity` that waits for the field `authoredField` of `typeId` (AwaitsField),
    // matched case-insensitively on the authored key; null when there is none.
    PreservedField* FindAwaitedField(EntityHandle entity, ComponentTypeId typeId, std::string_view authoredField);

    // Appends `from`'s preserved components and fields of `source`, which can be this store, to `to` in this store.
    void CopyEntity(const UnresolvedComponentStore& source, EntityHandle from, EntityHandle to)
    {
        AppendEntries(source.m_ByEntity, from, m_ByEntity, to);
        AppendEntries(source.m_FieldsByEntity, from, m_FieldsByEntity, to);
    }

    // Adds every unresolved reference path of `source` that this store does not hold.
    void CopyReferences(const UnresolvedComponentStore& source)
    {
        for (const auto& [guid, path] : source.m_ReferencePathsByGuid)
            m_ReferencePathsByGuid.try_emplace(guid, path);
    }

    // Drops the overrides of an entity whose destroy released its handle. Not for the destroy that
    // keeps the handle (editor undo parks it): the overrides must survive a delete and an undo.
    void EraseEntity(EntityHandle entity)
    {
        m_ByEntity.erase(entity);
        m_FieldsByEntity.erase(entity);
    }

    // Mutable access to one entity's field overrides, for a component that gives its lines new keys: the
    // kept text of a line moves to the new key.
    std::vector<PreservedField>* FieldsForMutable(EntityHandle entity)
    {
        auto it = m_FieldsByEntity.find(entity);
        return it == m_FieldsByEntity.end() ? nullptr : &it->second;
    }

    // Drops the preserved components of `entity` with the name `componentName`, in any letter case. False when it has
    // none.
    bool DiscardComponent(EntityHandle entity, std::string_view componentName)
    {
        const auto it = m_ByEntity.find(entity);
        if (it == m_ByEntity.end())
            return false;
        const std::size_t dropped = std::erase_if(it->second, [componentName](const PreservedComponent& component)
                                                  { return EqualsIgnoreCase(component.Name, componentName); });
        if (it->second.empty())
            m_ByEntity.erase(it);
        return dropped != 0;
    }

    // Overwrite a preserved property's raw value in place (editor edit of an unloaded component). The names match in
    // any letter case. An entity can keep two components of one name: the edit changes the last line of the property,
    // which is the one that a save writes. False when there is no such line: a setter adds none.
    bool SetPropText(EntityHandle entity, std::string_view componentName, std::string_view propName, std::string text);

    using Table = std::unordered_map<EntityHandle, std::vector<PreservedComponent>, EntityHandleHash>;
    using FieldTable = std::unordered_map<EntityHandle, std::vector<PreservedField>, EntityHandleHash>;
    using ReferencePathTable = std::unordered_map<std::string, std::string>;

    Table& Map() { return m_ByEntity; }
    const Table& Map() const { return m_ByEntity; }

    // Null when this entity has no field overrides — the common case, so callers can bail before
    // touching any string.
    const std::vector<PreservedField>* FieldsFor(EntityHandle entity) const
    {
        auto it = m_FieldsByEntity.find(entity);
        return it == m_FieldsByEntity.end() ? nullptr : &it->second;
    }

    FieldTable& FieldMap() { return m_FieldsByEntity; }
    const FieldTable& FieldMap() const { return m_FieldsByEntity; }

    // Each unresolved GUID (canonical text) with the path the scene text authored for it (NoteUnresolvedReference).
    const ReferencePathTable& ReferencePaths() const { return m_ReferencePathsByGuid; }

  private:
    template <typename EntryTable>
    static void AppendEntries(const EntryTable& source, EntityHandle from, EntryTable& target, EntityHandle to)
    {
        const auto it = source.find(from);
        if (it == source.end())
            return;
        auto entries = it->second; // a copy: `target` can be `source`, and its new entry makes `it` invalid
        auto& all = target[to];
        all.insert(all.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
    }

    Table m_ByEntity;
    FieldTable m_FieldsByEntity;
    ReferencePathTable m_ReferencePathsByGuid;
};

// Whether `text`, a kept line or its value, has the id `id` of a NamedEntities entry in quotes: as the value, in a list,
// or as the subscene of the object that it names ("village" in "village.gate").
[[nodiscard]] bool HasNamedId(std::string_view text, std::string_view id);

// The bytes of the field that `field` names, as they stand on `entity` right now, into `out`. False
// when `field` has no byte range, TypeId has no field of that name and size now, or the entity lacks
// the component or its bytes are shorter than the range. Reads through World::CaptureComponentBytes,
// which is const and never stamps: asking what a field holds must not look like writing it.
[[nodiscard]] bool CapturePreservedFieldBytes(const World& world, EntityHandle entity,
                                              const PreservedField& field, std::vector<std::uint8_t>& out);

// Whether a real write has superseded `field`'s preserved text: its live bytes no longer equal
// FallbackBytes, or can no longer be read. A string-tier field (FieldSize 0) needs its schema for the
// answer, so this reports false for it and the scene writer decides. A type without a field table has its
// module unloaded, and nothing writes the field then: false.
[[nodiscard]] bool IsPreservedFieldSuperseded(const World& world, EntityHandle entity,
                                              const PreservedField& field);

} // namespace GameEngine::ECS
