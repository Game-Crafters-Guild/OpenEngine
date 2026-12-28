import { z } from "zod";
import type { ToolDef } from "../registry.js";
import { entityHandle, flexibleObject, quatSchema, vec3Schema } from "../schema.js";
import { proxyTool } from "./proxy.js";

export const tools: ToolDef[] = [
  proxyTool({
    name: "create_entity",
    category: "scene",
    description: "Create a new entity in the scene. A Transform is always added (identity by default). The `components` map accepts the same components as set_component: reflected ones (Camera, Light, PostProcessVolume, SkyEnvironment, VolumetricFogEffect, ...), the hand-handled ones (particles, physics) and the schema-driven Terrain and SplineComponent. Enums take the enumerator name or its integer value; see set_component for the full value vocabulary. One undo step: a following `undo` removes the entity.",
    schema: {
      name: z.string().optional().describe("Entity name"),
      position: vec3Schema.optional().describe("Position (default {x:0,y:0,z:0})"),
      rotation: quatSchema.optional().describe("Rotation quaternion (default {x:0,y:0,z:0,w:1})"),
      scale: vec3Schema.optional().describe("Scale (default {x:1,y:1,z:1})"),
      components: flexibleObject.optional().describe("Additional components, e.g. {\"Terrain\": {\"SizeX\": 1024}}"),
    },
    params: ({ name, position, rotation, scale, components }) =>
      ({ name, position, rotation, scale, components: components ?? {} }),
  }),

  proxyTool({
    name: "set_component",
    category: "scene",
    description: "Set or update a component on an entity, adding it if absent. Reflected components (Name, Camera, Light, MeshRenderer, TerrainGrass, PostProcessVolume, SkyEnvironment, VolumetricFogEffect, ...) are set by field name, matched case-insensitively; an EntityHandle field such as SkyEnvironment.SunLight takes the text of a live entity as get_scene_hierarchy names it (\"5123:1\"), and null (what a read shows for an unset link) clears it. A few components are handled by name with exact-case keys: Transform (position {x, y, z}, rotation {w, x, y, z}, scale {x, y, z}; a component not given keeps its value) and the physics components (PhysicsBody: enabled, mass, linearDamping, angularDamping, gravityScale, centerOfMassOffset, motionType as \"Static\"/\"Kinematic\"/\"Dynamic\" or 0/1/2 — any other motionType is an error; PhysicsCollider: enabled, isTrigger; Box/Sphere/CapsuleColliderShape: their camelCase field names). Terrain and SplineComponent (also named Spline) are set through their scene schemas, with the scene file's key names matched case-insensitively. A spline takes enabled, defaultRadius, type (0 CatmullRom, 1 CubicBezier, 2 Linear), closed, pointCount, and per knot N: pointN.position, pointN.tangentIn, pointN.tangentOut, pointN.rotation and pointN.scale as [x, y, z] or {x, y, z}, and pointN.radius and pointN.roll as numbers, e.g. {\"point1.tangentIn\": [0, 0, 2]}. A key not named keeps its value, and a refused key leaves the component and the spline's knots as they were; on an entity with no spline yet, a refused write adds no component but can leave an unused spline in the spline service. Enums take the enumerator NAME, matched case-insensitively ({\"RenderMode\": \"Blend\"} or \"blend\"), or its integer value as a number or a numeric string; a value the enum does not declare is an error that lists the declared names and values. AssetRef fields (textures, materials, models) take a GUID string, {\"guid\": \"...\"}, or an asset path to resolve; \"\" CLEARS the reference (the form a read emits for an unset one), while JSON null means \"no value supplied\" and leaves it alone. A field of several primitive elements (a C++ array) takes an array of exactly that many elements, each in the element's own form, as get_entity_components shows it; an array of reflected structures (such as SplineFence.Parts) takes an array of 0 to its capacity of JSON objects keyed by sub-field name (matched case-insensitively), where sub-fields not named in an object keep their stored values (hidden and read-only sub-fields included), trailing slots reset their writable sub-fields to the element struct's defaults, and [] clears every slot's writable sub-fields; one vector, quaternion or color takes [x, y, z, ...], and a short array of at least one number keeps the components it does not give. An integer field takes a whole number that its kind holds (0 to 255 for a UInt8), and a float a number within float's range. Any other count, form or number is an error that names the field, its kind, its element count and the value, and the field keeps its value. get_entity_components output is therefore writable back as-is, including for a default component, with two exceptions: an enum value read as a number because its enum does not declare it, and a float that is not finite, which reads as null and is refused as a number. Fields with authored ranges are clamped to them after that check, so a value inside the kind's range but outside the authored range is accepted and bounded rather than refused. Pass field values as object, e.g. {\"ExposureControl\": 3}. Omit values or pass {} to add a component with defaults. Any key naming no writable field is reported as an error rather than silently ignored. One undo step: a following `undo` puts back the values from before, and removes the component if the call added it.",
    schema: {
      entityId: entityHandle().describe("The entity, as get_scene_hierarchy names it (\"5123:1\")"),
      component: z.string().describe("Component name, as get_entity_components gives it: \"Camera\", or the full name \"Combat::Health\" when several components of the project have the short name, which is then refused"),
      values: flexibleObject.optional().describe("Component field values to set (object or JSON string)"),
    },
    params: ({ entityId, component, values }) => ({ entityId, component, values: values ?? {} }),
  }),

  proxyTool({
    name: "delete_entity",
    category: "scene",
    description: "Delete an entity (and its subtree) from the scene, routed through the editor undo system — exactly like the Hierarchy/Scene-View delete key. The delete lands on the undo stack, so a following `undo` restores it and `redo` deletes it again. Returns deletedCount and canUndo.",
    schema: {
      entityId: entityHandle().describe("The entity, as get_scene_hierarchy names it (\"5123:1\"); the full parent+descendant subtree is deleted, like the delete key"),
    },
  }),

  proxyTool({
    name: "select_entity",
    category: "scene",
    description: "Select an entity in the editor (updates Inspector and Scene View gizmos)",
    schema: { entityId: entityHandle().describe("The entity, as get_scene_hierarchy names it (\"5123:1\")") },
  }),

  proxyTool({
    name: "get_entity_components",
    category: "scene",
    description: "Get all component data for a specific entity. Reflected components read back by field name in canonical PascalCase — the same shape set_component accepts, so output feeds straight back in. Enums read as their enumerator name, arrays of reflected structures read as JSON arrays of objects with their visible sub-fields, a set AssetRef as a 32-char hex GUID and an unset one as \"\" (all forms set_component parses back). A field whose type has no JSON form, and any component with no reflected field table at all (physics, and anything the component scanner skipped), reads as {size, data} with data an opaque hex dump of its bytes.",
    schema: { entityId: entityHandle().describe("The entity, as get_scene_hierarchy names it (\"5123:1\")") },
  }),

  proxyTool({
    name: "query_ecs",
    category: "scene",
    description: "Find entities that have a specific component",
    schema: {
      hasComponent: z.string().describe("Component name (e.g. Position, Light, Camera)"),
      limit: z.coerce.number().optional().describe("Max results (default 50)"),
    },
    params: ({ hasComponent, limit }) => ({ hasComponent, limit: limit ?? 50 }),
  }),

  proxyTool({
    name: "save_scene",
    category: "scene",
    description: "Save the active scene document. With `path`, saves-as to that path (project-relative resolves under the asset root, .scene enforced) and adopts it. Without `path`, saves to the current scene path (errors if the scene is untitled). Routes through the same save as Ctrl+S (hierarchy-UI capture + MarkClean). REFUSES while play mode is active (get_editor_state `playMode` is anything but `editing`), with or without `path`: play simulates the authored world in place, so a save would write runtime state over the scene file and stopping play would then discard it. `force` does NOT override this - exit play mode first (set_play_mode action=exit, twice if it lands in change_review). REFUSES a scene that loaded with line(s) that did not apply and that a save would lose (get_editor_state `sceneDegraded.droppedCount` above zero — NOT merely `sceneDegraded` non-null, which stays set for the whole session to match the title) when the target is that scene's own file. A line that a save writes back does not refuse it. The error names how many lines a save would not keep. Read `sceneDegraded.skips` and decide — then either save to a DIFFERENT path (always allowed, leaves the original intact) or pass force=true to accept the loss. REFUSES also when another scene was renamed to the path of the open scene, because the save would replace it: the error names that scene. Save to a different path to keep both, or pass force=true to replace it. REFUSES also when another program, such as version control, changed the scene file after the editor opened or saved it: a save would drop the objects of the other version. Save to a different path to keep both, or pass force=true to replace it. REFUSES also when the scene file is gone, because another program deleted or moved it: pass force=true to write it again, or save to a different path. REFUSES also when another program, such as version control, changed a terrain data file (.tzone, .gepage) that the save would write over with unsaved strokes: the error names the terrain and the file. A different path keeps both, except for a file of a subscene, or pass force=true to replace the change. REFUSES also, with or without `force`, when a load that stopped left only a part of a scene in the world and the target is the file of that scene: the save would lose the rest. The error names the line that stopped the load. Repair it and open the scene again, or save to a different path.",
    schema: {
      path: z.string().optional().describe("Save-as target path (absolute or project-relative). Omit to save to the current scene path."),
      force: z.boolean().optional().describe("Overwrite the source of a scene with line(s) that did not apply, accepting that the save does not keep them, or replace another scene that was renamed to the path of the open scene, or a scene file or terrain data that changed on disk after the editor read it. Needed for the document's own file, and for a changed terrain file of a subscene."),
    },
  }),

  proxyTool({
    name: "undo",
    category: "scene",
    description: "Invoke the editor's real undo stack (identical to Ctrl+Z and the toolbar Undo). Runs on the editor main thread. Returns what was undone and the new stack tops. REFUSES when a document, such as a script, changed since the step because it took a text from outside the editor (a pull, another program): `undone` is false, `reason` says why, `changedDocuments` names the documents, and nothing moves. Pass force=true to take that change away; a redo brings it back.",
    schema: {
      force: z.boolean().optional().describe("Undo also when a document changed since the step. The change goes, and a redo brings it back."),
    },
  }),

  proxyTool({
    name: "redo",
    category: "scene",
    description: "Invoke the editor's real redo stack (identical to Ctrl+Y and the toolbar Redo). Runs on the editor main thread. Returns what was redone and the new stack tops. REFUSES as `undo` does, with `redone` false.",
    schema: {
      force: z.boolean().optional().describe("Redo also when a document changed since the step. The change goes, and an undo brings it back."),
    },
  }),

  proxyTool({
    name: "get_undo_stack",
    category: "scene",
    description: "Dump the editor undo/redo stacks. Each undo and redo entry has its step id, its command type (e.g. DeleteEntitiesCommand, WorldSnapshotCommand, Compound), the title the Undo History panel shows as its label, and (undo side) a timestamp. `nodes` lists every step of every branch with its id, its number (the step number the panel shows), its parent id and its title. `nextUndo` and `nextRedo` are the titles of the steps Undo and Redo take next, the same text the Edit menu shows. `cursor` = number of applied commands (boundary between undo and redo). Use to see which command a delete/undo produced.",
    schema: {},
  }),
];
