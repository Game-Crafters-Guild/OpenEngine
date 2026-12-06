# Contributing

This file is the short form of the rules every change to this repository follows, for people and for agents alike. `AGENTS.md` is the agents' entry point (how to build, test and land a change, and a map of the rest); the full working guidance for agents is `CLAUDE.md` at the repository root, with area conventions under `.claude/rules/`; the coding conventions are `CodingStyle.md`; the build is `BUILD.md`. The review rules are under *Pull requests* below; walk them before opening or reviewing a pull request. When this file and `CLAUDE.md` disagree, `CLAUDE.md` wins.

## Two repositories

- **This repository holds the engine**: source, tests, shipped assets, packages, build system, and design canonicals under `docs/`. Nothing else belongs here.
- **The workbench**, the team's private workflow repository, holds the workflow content: the review ledger, the test map, the evidence checklists, follow-up briefs, agent scripts, measurements, triage tables, and the design archive. Nothing in the engine build reads it, and a contributor does not need it: this file and `BUILD.md` hold every rule a contribution follows. Review verdicts, evidence, screenshots, run logs and reports go into the pull request, never into this tree.

## What does not get committed here

Screenshots and comparison images, generated `.assetdb` files, build and test logs, hash lists, benchmark JSON, dated validation records, per-review notes, agent scratch directories, standalone test projects nothing runs, roadmap or TODO files. If a pull request needs evidence, the numbers and the images go in its body.

## Documentation

- `docs/` is for users of the engine: how to use a feature, an authored format they write, or a concept they need to understand. Development documentation — designs, decisions, investigations, measurements, plans, post-mortems, review records — stays out of this repository; the maintainers keep it with the team's records. A code comment states the invariant, unit, convention or trap itself; it may name a design record for the long story, it never depends on it.
- Documentation pages are Markdown with directives (`.mdx`) in `docs/<area>/`: one canonical file per topic, undated filename, a changelog section. The rules, the directives and the C++ | C# tabs are in `.claude/rules/documentation.md`. The root files (`README.md`, `BUILD.md`, `CodingStyle.md`, `CLAUDE.md`, this file) stay plain Markdown by convention.
- A change to documented behaviour edits the canonical. A dated sibling file for "the same topic, another iteration" is a defect.
- No engine names (Unity, Unreal) in user-facing strings, tooltips, enum display names or comments; import features keep their names. User-facing text uses American spelling.
- Comments are short (one to three lines), in Simplified Technical English, and describe the code as it is now: never a change, a former value, a removed path or a reviewer note.

## Tests

- A test lives with the module it tests, registered under `BUILD_TESTING`, visible to `ctest -N -C <config>`, staged to run from the build output.
- Gate a change with its focused suites: the suites whose tests read or call the touched code (`BUILD.md`, *Tests*, says how to find them; a suite that only compiles a touched header is built, not run), each run whole in one process, with declared = ran + disabled reported and every skip named and justified. A filter that matches nothing is not a pass; an all-skips suite is not green. `AGENTS.md` (Test) has the full rule: steps, folds and the daily run of the full set.
- A behavioural claim needs a red control: revert the production change, keep the test, show it fails.
- Merge `origin/main` into the branch and build the merged tree before calling a change ready, unless main's delta cannot reach the branch (the `merge-main` skill's test). A clean textual merge does not mean the result compiles.
- Build every target that compiles a touched file (the focused suites' targets, and `Editor` or `Player` for an application source that no test target compiles, live check or not); never the whole tree. The gtest XML of each gate run goes into the change's evidence.

## Know what exists

The engine already has most of the vocabulary a change needs. Every subsystem is a module under `Engine/Modules/`; list that directory first (it is the full set; the layers below name only some of it), then `Engine/Include/` for engine-level services and `Apps/Editor/Include/` for the editor's shared pieces. Before writing math, noise, hashing, a container, a string or time utility, a drawing helper or a UI control, look in the module that owns the concept; the ones hit most often are `Engine/Modules/Mathematics`, `Engine/Modules/Types`, `Engine/Modules/Foundation`, `Engine/Modules/Platform`, `Engine/Modules/UI/Include/UI/Controls`, the gizmo API in `Apps/Editor/Include/SceneView/SceneViewGizmos.h`, and the inspector building blocks under `Apps/Editor/Include/UI/`. A second implementation of any of them is a defect. If the shared piece is missing or lacking, add it there first, in a commit of its own, then use it; it takes a pull request of its own when it changes what the other users of the piece get or when it is larger than the change that uses it.

Modules are layered: Foundation (`Logger`, `GenerationalVector`, `Types`), core services (`AssetCore`, `JobSystem`, `Memory`, `Platform`, `FileWatcher`, `Mathematics`), content (`AssetDatabase`, `AssetRuntime`, `Audio`, `Input`, `Text`), world (`ECS`, `Physics`, `PhysicsECS`, `Rendering`, `UI`, `Scheduler`), integration (`Scripting`, `Graph`, the VCS modules).

Code lives where its concept lives, as a named, reusable piece with one job: drawing in the gizmo API, noise in `Engine/Modules/Noise`, pickers in the UI controls, presentation in the inspector. A feature delivered as one large file of private helpers and local lambdas is reshaped before it merges.

## Pull requests

Before opening a pull request, run the `change-scrutiny` skill (`.claude/skills/change-scrutiny/SKILL.md`; a contributor without an agent walks its list by hand) over the diff and put its "Reuse and surface" table in the body: every added symbol, the engine piece it reuses or why none fit, whether it is public and who outside the module needs it. A change that adds nothing public and reuses what exists says so in one line. The same pass reads the diff against the whole of `CodingStyle.md` (names, headers, lambdas, enums, control flow, concurrency, comments) and fixes what it finds before the pull request opens.

- Direction and behaviour come before correctness. Say whether the change is the right thing for the engine at all: the subsystem that owns the concept, the shape the design agreed, and what a user sees at the end. A change that follows its instructions to a bad end result is wrong, and the review says so; decline or defer is the owner's call.
- Every user-facing change is judged as a user meets it: the workflow, the number of steps, what the defaults do, what an error tells them, how the editor looks and feels. Editor UX that fights the user fails review even when the code is clean. Anything visible passes the visual critic (recorded-pose screenshots, before and after, the authoring workflow used); its rejection is binding.
- The reviewer states the end-state judgement separately from the findings: "right change, right shape", or "works, wrong direction", with the reason.
- A pull request from one of the team's own review lanes carries its reviewer verdict in a comment before it is marked ready, and a maintainer then does a pass. A contributor's pull request gets its review from a maintainer.
- Visual work ships with its evidence set captured at the final head, or at an earlier commit that no later change can reach: captures before and after, each with the build SHA and the full pose (camera position and orientation, field of view and viewport size). The review and the visual critics run on that evidence set, and their findings fold in one round. A nit that needs new logic and has no effect that a user sees does not fold: it goes to the group issue of its subsystem (`AGENTS.md`, Land).
- One purpose per pull request and per commit, and the purpose complete. A purpose is one outcome that one sentence states and that a reviewer can check: a step of a feature, the fix of one defect, one refactor, or a defect batch (`AGENTS.md`, Land). Size follows the purpose: never split a purpose to keep a pull request small, never ship the thinnest commit that compiles, and never bundle a fix with a refactor that the fix does not need. `AGENTS.md` (Land) has the full rule: the boundaries where a pull request is split, and how small defects of one subsystem land together. Nothing unrelated rides along. The one exception is a contact fix: a small pre-existing defect in a file that the change's own commits edit is fixed in that change's pull request and listed in the body under "Fixed on contact" (`AGENTS.md`, Land).
- Opening a pull request certifies the contribution under the Developer Certificate of Origin 1.1 (the checkbox in the pull request template): the author has the right to submit it, keeps the copyright in it and licenses it under the repository's MIT licence. No per-commit sign-off line is needed; pull requests from outside the maintainers are squash-merged, so the merged commit carries the pull request and credits its author. A first contribution adds one line to `AUTHORS.md`; contributors keep the copyright in their contributions.
- The body explains the user's problem first, then the change, then the verification, then what is not verified. Retitle when the branch no longer does what the title says.
- Plain commits after review; never force-push a shared branch. No attribution lines or tool signatures in commits or bodies. Impersonal phrasing.
- No feature code in hubs (`EditorApplication`, `SettingsPanel`, `InspectorPanel`, `RenderServices`, `UIManager`, `core.css`). Extensible surfaces take registrations: settings through `EditorSettingsRegistry`, inspectors, post effects, dockables and search items through their registries.
- Few settings, high-quality defaults. A dial whose non-default values are all worse is deleted, not shipped.
- Anything a user sees or operates is understood without explanation. The UI/UX pass in the `change-scrutiny` skill is the checklist, and the pull request body carries its line.
- Reuse the engine's types: `GUID` or `StringId` for identity, the maths types, `Handle`, the job system, the event module. Every added function has a production caller in the same change; no compatibility shims, no dead code.
- No legacy by default: there are no users or released projects to preserve. For every API, saved format, and removal, update current callers and committed assets and delete the obsolete path. No backward compatibility, saved-data migrations, deprecated aliases, fallback readers, or legacy-only warnings and checks unless explicitly requested for a concrete consumer. Keep ordinary validation of supported data.
- Performance claims are measured in Release on a quiet machine against a rule stated before measuring.
- Editor UI is declared, not assembled: a control or a static layout is a `.uxml` file with the control's own `.css`; the typed C++ builder `UI::Element<T>` is for trees built at run time from data (list rows, per-field inspector widgets), and a tree that is the same every time belongs in `.uxml`; one selector per rule, no styling from C++, icons by class; inspectors compose `InspectorSection` and the shared field controls. No text below 12 px.
- Named functions over lambdas: a lambda is a short adapter handed to an API; anything longer, reused, or defined-then-called-once becomes a named function in the owning file.

## Platform and build

- Never resolve a runtime path back into the repository; stage the file and load it from the executable directory.
- Third-party changes are overlay ports under `cmake/ports/` (`cmake/macos-ports/` for a change macOS alone needs) with a bumped port-version and no prose inside the hashed port directory (see `cmake/ports/README.md`).
- Web-only or compat paths are compiled out of the builds that do not need them; state the effect on the other platform.
- No platform-specific exceptions for hardware nobody on the team tests. Fix the cause.

## Commit messages

Every commit has a concise, imperative subject and a body separated by a blank line that says what changed and why. No subject-only commits. The body describes the final committed state, not the editing process; avoid "shortened", "changed from" or "now" unless the commit modifies behaviour that existed in its parent.
