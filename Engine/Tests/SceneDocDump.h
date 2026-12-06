#pragma once

#include "Scene/SceneDoc.h"

#include <format>
#include <map>
#include <string>

namespace GameEngine::Scene::Testing
{
// A text in brackets, with '\' and ']' escaped, so that no value can end its brackets early.
inline std::string Bracketed(std::string_view text)
{
    std::string out = "[";
    for (const char character : text)
    {
        if (character == '\\' || character == ']')
            out += '\\';
        out += character;
    }
    out += ']';
    return out;
}

// Every field that ParseDocument fills, as text in a fixed order (map entries by key), so two parses
// of one text compare as two strings. Each field prints, empty or not.
inline std::string DumpSceneDoc(const SceneDoc& doc)
{
    std::string out;
    const auto prop = [&out](const std::string& key, const SceneDoc::PropValue& p)
    { out += std::format("    {} = {} line {} key {}\n", key, Bracketed(p.value), p.line, Bracketed(p.originalKey)); };
    const auto components = [&out, &prop](const SceneDoc::ComponentProperties& list)
    {
        for (const SceneDoc::ComponentProps& c : list)
        {
            out += std::format("  component {} {}\n", Bracketed(c.name), Bracketed(c.originalName));
            for (const auto& [key, value] : c.props)
                prop(Bracketed(key), value);
        }
    };
    const auto unread = [&out](const SceneDoc::UnreadLines& lines)
    {
        for (const auto& [line, text] : lines)
            out += std::format("  unread {} {}\n", line, Bracketed(text));
    };
    const auto optional = [](const std::optional<std::string>& s) { return s ? Bracketed(*s) : std::string("-"); };

    out += std::format("doc prefab {} name {} version {} tick {}\n", doc.isPrefab, Bracketed(doc.name), doc.version,
                       doc.simulationTick ? std::to_string(*doc.simulationTick) : std::string("-"));
    for (const SceneDoc::Include& include : doc.includes)
        out += std::format("include {} line {}\n", Bracketed(include.path.generic_string()), include.line);
    for (const auto& [id, r] : std::map<std::string, SceneDoc::Resource>(doc.resources.begin(), doc.resources.end()))
        out += std::format("resource {} {} path {} guid {} line {}\n", Bracketed(id), Bracketed(r.id), Bracketed(r.path),
                           Bracketed(r.guid), r.headerLine);
    for (const auto& [id, e] : std::map<std::string, SceneDoc::Embed>(doc.embeds.begin(), doc.embeds.end()))
    {
        out += std::format("embed {} {} type {} guid {} line {}\n", Bracketed(id), Bracketed(e.id), Bracketed(e.type),
                           Bracketed(e.guid), e.headerLine);
        for (const auto& [key, value] :
             std::map<std::string, SceneDoc::PropValue>(e.properties.begin(), e.properties.end()))
            prop(Bracketed(key), value);
    }
    for (const SceneDoc::Entity& e : doc.entities)
    {
        out += std::format("entity {} parent {} line {}\n", Bracketed(e.id), optional(e.parent), e.headerLine);
        components(e.components);
        unread(e.unreadLines);
    }
    for (const SceneDoc::PrefabInstanceSection& p : doc.prefabInstances)
    {
        out += std::format("prefab {} parent {} source {} line {}\n", Bracketed(p.id), optional(p.parent),
                           Bracketed(p.sourceResourceId), p.headerLine);
        for (const auto& fields : p.changedFields)
        {
            out += std::format(" at {}\n", Bracketed(fields.address));
            components(fields.components);
        }
        for (const auto& c : p.addedComponents)
            out += std::format("  added {} {} {} line {}\n", Bracketed(c.address), Bracketed(c.name),
                               Bracketed(c.authoredName), c.line);
        for (const auto& c : p.removedComponents)
            out += std::format("  removed {} {} {} line {}\n", Bracketed(c.address), Bracketed(c.name),
                               Bracketed(c.authoredName), c.line);
        for (const auto& r : p.removedEntities)
            out += std::format("  removed entity {} line {}\n", Bracketed(r.address), r.line);
        unread(p.unreadLines);
    }
    for (const SceneDoc::Subscene& s : doc.subscenes)
        out += std::format("subscene {} source {} offset {} {} {} {} enabled {} line {}\n", Bracketed(s.id),
                           Bracketed(s.sourceResourceId), s.hasOffset, s.offset.x, s.offset.y, s.offset.z, s.enabled,
                           s.headerLine);
    out += std::format("hierarchy_ui {}\n", doc.hasHierarchyUi);
    for (const std::string& tag : doc.hierarchyUi.expandedSceneEntityTags)
        out += std::format("expanded {}\n", Bracketed(tag));
    for (const std::string& tag : doc.hierarchyUi.selectionSceneEntityTagsOrdered)
        out += std::format("selected {}\n", Bracketed(tag));
    const SceneEditorCamera& c = doc.editorCamera;
    out += std::format("editor_camera {} {} {} {} {} {} {} {}\n", doc.hasEditorCamera, c.Position.X, c.Position.Y,
                       c.Position.Z, c.YawDeg,
                       c.PitchDeg, c.Distance, c.Is2D);
    return out;
}

// ParseDocument's result, or its refusal with the error and its line.
inline std::string ParseAndDump(const std::filesystem::path& file, const std::string& text)
{
    SceneDoc doc;
    std::string error;
    int errorLine = 0;
    if (!ParseDocument(file, text, doc, &error, &errorLine))
        return std::format("refused line {}: {}\n", errorLine, error);
    return DumpSceneDoc(doc);
}
} // namespace GameEngine::Scene::Testing
