---
paths:
  - "Apps/Editor/**"
  - "Engine/Modules/UI/**"
  - "Engine/Modules/EditorSDK/**"
  - "**/*.css"
  - "**/*.uxml"
---

# Editor and UI

## Declared, not assembled

- A control or a static layout is a `.uxml` in the owning folder; this is the default and the expected form. The typed C++ builder `UI::Element<T>` is for trees built at run time from data, where a `.uxml` file per item is wrong: the rows of a list, the per-field widgets of an inspector, a tree built from a scene. The reviewer's test: if the tree is the same every time, it belongs in a `.uxml` file. Style is in the control's own `.css` in the control's own folder, loaded by the control; behaviour goes on the control or a manipulator. An inspector composes `InspectorSection` and the shared field controls (`Apps/Editor/Include/UI/`) and owns presentation only. An element tree assembled in C++ with `AddChild` calls, hard-coded geometry, ad hoc rows or its own copies of shared widgets is a defect even when it renders correctly. A composite widget is its own `UIElement` class instantiated from the layout file.
- No styling from C++, no colours in code; colours come from CSS variables; icons are assigned by class, not by a C++ map. The shared style is the default: when every call site adds the same classes, fold them into the stylesheet or add one modifier class; style a category with one shared class, never one class per item; fix the art asset instead of per-item pixel compensation.
- One selector per CSS rule. No selector groups, no ancestor chains, no `button.x` / `.button.x` / `.x` variants, no `:checked` repeated as `.checked`. Several elements that share a style share one class, set at the C++ creation site. This is the single most repeated review comment in the repository's history. The cascade is specificity first, then a host sheet over a control sheet, then last wins; sweep for cascade regressions.
- A control sheet of the UI module (a file under `Engine/Modules/UI/Assets/UI`; the UIStyle parser gives it the Control origin from `UI::kControlAssetPaths`, matched without case; the editor creates every UIStyle asset through that parser) loses every equal-specificity tie to a host sheet. The theme does not copy a control sheet's rules: a copy is a host rule and wins every tie against the control. A control sheet reads only the tokens the UI module ships (`defaults.css`), so it works in a game without the editor's `tokens.css`. A control's base rule is one class (`.dropdown-item`). A control's variant or state rule is the base class plus the variant class or the pseudo-class (`.dropdown-item.dropdown-item-picture`, `.button:hover`), so it outranks every base rule, host or control. A host sheet restyles a control with its own class at equal specificity and never adds the element type (`button.x`) to win.
- No font size below 12 px in the editor unless the owner asks for it.
- Drags emit value-changing; commit on value-changed. A field that must not propagate stops propagation itself. Popup lifecycle lives in a base class with one hook. For interaction semantics, match Chrome and the CSS specification.
- Generic stays generic: a base class carries only what every subtype uses; engine UI core never special-cases a control type; a view does not know whether it is "primary" or in play mode.

- A control is a class on the UI control base with its layout in XML and its styling in CSS, placed in the module that owns its use under that module's UI folder (`Controls`, `Inspectors`, `Panels` as the module needs) and registered through the registries. No imperative layout inside a panel, no control assembled from raw elements in place, no control filed under a hub. A control two modules share lives in the UI module's controls.
- One editor design system: a badge, a pill, a notice row (text plus its fix as a button), a context-menu entry (label plus icon) and a pictured option are shared controls under `Engine/Modules/UI/Include/UI/Controls` or `Apps/Editor/Include/UI/Controls`, and a feature never styles its own. The same state reads the same in every panel: one pill color and one word for Added, for Removed, for an override. A shared control that lacks something gains it first, in a commit of its own (`CLAUDE.md`, Know what exists before you write).

## Understood without explanation

Every surface a user sees or operates (a panel, an inspector section, a setting, a dialog, a menu, a notice, a control, user-facing text) is understood without explanation. A control that works but must be explained is a defect. The checklist is the UI/UX pass in the `change-scrutiny` skill (`.claude/skills/change-scrutiny/SKILL.md`); a change runs it before its pull request opens, and the body carries its line.

## Registration, hubs and ownership

- New settings categories and fields go through `Editor::EditorSettingsRegistry` (EditorSDK; usable from engine systems and packages) and the `SettingsPanel` renders them from descriptors. Never a hand-built page in `SettingsPanel.cpp`; migrate legacy pages on contact. Persist through `SettingsStore`, never raw JSON.
- Inspectors, post effects, search items and dockables register with their registries, never a hard-coded list. Never teach `InspectorPanel` about a manager: write a custom inspector. Never pass a panel into a controller; a command builds its own state in its constructor; integrations subscribe to events rather than living in the emitter.
- A file lives in the folder of its owner (`SceneView/Gizmos`, the VCS module, a control's own folder); a feature with more than one file gets a folder named for it (`Panels/ProjectPicker/` holds the picker's modal, its cards and its helpers; its layouts and sheets sit under `UI/controls/ProjectPicker/`), and a new file joins that folder or starts one; a flat folder of unrelated features (`Panels/` with sixty files) is a cleanup class, never a home for one more; the `Editor/` root folder takes nothing new. Platform utilities are free functions in the Platform module. Effects only some users need are a package, not core rendering.
- Drawing goes through the gizmo API (`Apps/Editor/Include/SceneView/SceneViewGizmos.h`: `DrawLine`, `DrawWireBox`, `DrawWireSphere`, `DrawWireCircle`, line batches); pickers are UI controls; every shared control lives under `Engine/Modules/UI/Include/UI/Controls`.
- Adding a `RegisterHandler` to the debug server without exposing it as a tool or listing a reason in `mcp/ipc-method-coverage.json` fails `EditorIpcMethodDrift`.

## The two asset mounts

The running editor resolves the same logical path against two mounts:

- **`editor`**: `<Editor.exe dir>/Assets/`, staged from `Apps/Editor/Assets/` by the build. Editor chrome: icons, themes, default render graphs, default UI XML, default scenes. The staged copy is what the editor reads and hot-reload watches: to live-edit editor assets, edit `build/<preset>/bin/<config>/Apps/Editor/Assets/...`, and mind the configuration (editing under `Debug/` while the editor runs `DebugFast/` does nothing).
- **`project`**: the open project directory (`--project <path>`, or the last project from preferences). User content. Never the repository root; use `Apps/Editor/Player/` or a dedicated test project such as `Tests/EditorHarness/rg2-gate1-content/`.

With no `--project` the project root falls back to the executable directory and the mounts overlap; tests that depend on which mount wins set up distinct directories. Unprefixed paths resolve project-first, then editor; CSS pins a mount with `url("editor:Icons/foo.png")` or `url("@editor/Icons/foo.png")`. `node mcp/ge.mjs get_build_settings` prints the workspace root and resolved asset root.

## Previews and commits

A field previews while the user types or drags. A preview is a function of the value the edit started from and the current input, never of the previous preview: typing 70 over 75 passes through 7. A setter that also adjusts another field (a clamp that depends on the edited value) applies that adjustment once, at commit; a row that applies it on every keystroke destroys the dependent field's stored value. A committed field shows what the component stores, with its caption.

## Live editor checks

An editor for verification runs from an isolated copy of the staged tree against a copy of the project, on a port verified free (never 9999, the owner's, nor 9998, the renderer stream), with `GE_FORCE_HDR_OUTPUT=Off`, and is stopped by its recorded process id, never by name. The Game View tab gates managed UI reads: with the Scene View active, HUD reads are dead while the HUD renders. Screenshots report their own method; assert `method == "rendergraph"`. `get_ui_tree` is depth-limited; deep popups need a screenshot crop.

The scene view's default hover mode needs Control held: send it through the debug server's `send_key`. A capture whose UI tree readback shows a hovered element the script did not place is rejected: a stray hover changes the colours being judged.
