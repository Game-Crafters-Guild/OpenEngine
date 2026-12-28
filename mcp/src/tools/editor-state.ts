import { z } from "zod";
import { editorCall } from "../editor-call.js";
import { defineTool, type ToolDef } from "../registry.js";
import { definedOnly, proxyTool } from "./proxy.js";

type LogQuery = {
  since?: number;
  minLevel?: string;
  pattern?: string;
  count?: number;
  offset?: number;
};

// The level the editor's narrower call names when the cap cut lines: one step up,
// while there is a level below error to leave.
const kNarrowerLevel: Record<string, string> = {
  trace: "warning", debug: "warning", info: "warning", warning: "error", warn: "error",
};

/**
 * The get_log call to make after this reply. Normally the same level and pattern
 * from nextSince. When the cap left matching lines out, the narrower call the reply
 * names instead, over the same window: a higher level, or at error and above the
 * next page back past the lines returned.
 */
function nextLogQuery(query: LogQuery, reply: any): Record<string, unknown> | undefined {
  if (typeof reply?.nextSince !== "number") return undefined;
  if (!reply.omitted?.overCap) {
    return definedOnly({ since: reply.nextSince, minLevel: query.minLevel, pattern: query.pattern });
  }
  const higher = kNarrowerLevel[(query.minLevel ?? "warning").toLowerCase()];
  if (higher) return definedOnly({ ...query, minLevel: higher });
  const returned = Array.isArray(reply.lines) ? reply.lines.length : 0;
  return definedOnly({ ...query, offset: (query.offset ?? 0) + returned });
}

export const tools: ToolDef[] = [
  proxyTool({
    name: "get_build_status",
    category: "editor",
    description: "Get the game build summary: the generation, running or stopped, succeeded, the progress and stage message, errors N with the first ten unique error lines, warnings N (the lines only with includeWarnings=true), and the output directory. The summary is the record of the build: do not read get_log for it. Poll after trigger_build and require the same generation with running=false and succeeded=true before publishing its output.",
    schema: {
      includeWarnings: z.boolean().optional().describe("List the first unique warning lines as well as their count (default false: the count only)"),
    },
  }),
  proxyTool({
    name: "get_editor_state",
    category: "editor",
    description: "Get current editor state: `pid` (this editor's process id), `buildCommit` (the short commit id at HEAD when this editor binary was built; it ends in `-dirty` when tracked files had uncommitted changes at that build, so the binary can differ from that commit; null when the build could not read it), play mode, scene, selected entity, entity count, the texture cooks running and the materials waiting on a texture (`textureCooksRunning`, `pendingMaterialTextures`), the scene load status (`sceneLoad`), plus `session` provenance — the worktree this editor was built from, the branch that tree was on AT LAUNCH, the build config, and any --session-label its launcher gave it. Use `session` to answer 'whose editor is this, and may I touch it?' in one call instead of walking the process table. `session.branchAtLaunch` is what this binary was BUILT from, not what the tree is checked out to now — `session.worktreePath` is the identity that cannot drift. CHECK `sceneLoadError` BEFORE TRUSTING `scenePath` OR `entityCount`: it is null on a healthy editor and an object when the last scene open failed. With `worldCleared` true the entities in the world are a PARTIAL LOAD of `sceneLoadError.path` — not a loaded scene, and not the scene that was open before — and `scenePath` is empty precisely because there is no loaded document left to name. SEPARATELY, `sceneDegraded` is non-null when the scene DID load but has line(s) that did not apply (a value that could not be read, a reference that did not resolve, a field the component does not have, or a line that is not an assignment). Unlike `sceneLoadError`, `scenePath` and `entityCount` ARE trustworthy then — the world really is that scene, minus `sceneDegraded.skips`. It stays non-null for as long as the LOAD-TIME record stands — the same condition the window title's (PARTIAL LOAD) decoration keys on, so the two surfaces cannot disagree — and carries BOTH counts, which answer different questions. `loadTimeCount` is what that load could not apply. `outstandingCount` is what a SAVE still has to answer for, and it drops as overrides retire: the user discarding a preserved value in the Inspector, the component being removed, the entity being destroyed. `droppedCount` is the subset a save would LOSE (a save writes the `preserved` rows back, and it does not change a row whose `file` is a prefab). `skips` lists ONLY the outstanding rows, so a discarded override is never reported as text a save will write back; each carries entity/component/field/message/file/line/preserved. `skips` is ONE PAGE of at most 200 rows starting at `skipsOffset` (echoed in the reply); while `skipsOffset` plus the rows returned is below `outstandingCount`, call again with the next offset to read the rest. save_scene refuses to overwrite such a scene's own file without force=true only while `droppedCount` is above zero. Unknown fields are null, never guessed. `keptStartupBackup` is non-null when the open of the project's startup scene found an autosave backup with changes that were not saved: the start asks nobody, opens the saved scene and keeps the backup; the object names `scenePath`, `backupFolder`, `backupTime` (ISO 8601 UTC), `olderThanLastChanges` (true when the backup does not have the last changes of that session), `newerSceneTime` (the time of the scene file when it is newer than the backup, else null) and `restoresAsNewScene` (true when the scene file or one of its terrain files is not the one that the changes began from: 'restore' then writes the backup as a new scene beside this scene and opens the new one, so read `scenePath` before you edit or save). No autosave, save or quit writes over a kept backup: it waits for an answer. Call open_scene on that scene with restorePolicy 'restore' to open the autosaved changes, as unsaved changes of the scene or as the new scene, or 'discard' to delete them; with more than one kept backup, the field names the newest, and each answer takes one. FINALLY, `pendingMaterialTextureBinds` is content readiness the pixels cannot report: 0 on a settled frame, non-zero while that many material texture slots are still waiting on a decode and are rendering bindless defaults (white albedo, flat normal) in place of their authored textures. A frame captured while it is non-zero looks exactly like a material that never binds, and a texture's FIRST material bind also tags its cook usage — so on a cold derived cache the window lasts as long as the block-compression encode, seconds to minutes rather than frames. POLL IT TO ZERO BEFORE MEASURING OR A/BING ANYTHING VISUAL. `pendingUiBackgroundImages` is the same question for UI chrome, which the material counter cannot answer: non-zero means that many background images (icons, panel art) have a load or upload in flight and are drawing nothing where they will draw once it lands. POLL IT TO ZERO TOO before capturing editor UI. An image that fails outright does not sit in this count — it logs 'completed with no texture; it stays blank' and stops. `sceneLoad` is the engine's scene load tracker at the last frame. A SETTLE CHECK READS `sceneLoad.readyToShow`, NOT A COUNT: it is true when no Frame ticket (work the first frame of the scene needs) is open and no category waits on a gate (a pending material texture bind is one). It covers one frame boundary, so count your own frames after it turns true. `stalled` is true when no category moved forward for 10 s while not ready. `categories` has one row per category id (for example `shader.base-compile`, `gpu.pipeline`, `shader.variant`, `scene.resolve`, `render.texture-upload`): `queued` and `running` are the open Frame tickets that are not started and started; `background` is the open Background work, such as the project shader warm-up, which never holds `readyToShow`, so a timing run also waits until every `background` is 0; `done` and `failed` count the tickets of this session that completed and that ended without completing; `oldestPending` names the oldest open Frame ticket and `oldestPendingSeconds` gives its age, both null when no Frame ticket is open. `waitingGates` counts the gates that hold the category, `gatePending` their pending items, and `reason` names the first waiting gate's reason, null when no gate waits.",
    schema: {
      skipsOffset: z.coerce.number().int().nonnegative().optional().describe("First row of `sceneDegraded.skips` to list (default 0); the reply lists at most 200 rows from it"),
    },
  }),

  defineTool({
    name: "get_log",
    category: "editor",
    description: "Get engine log lines, filtered. Call it to find a specific line you are looking for: pass a level and a pattern. Every reply ends with next: the next call, with since=<nextSince> and the same level and pattern. Make that call, and its reply holds only the lines logged after this one. The ge CLI prints the next: line on stderr, so a filter of its stdout sees only the answer. Do not call it after build_engine, run_tests or a capture tool: their summaries already hold the errors and are the record. Do not poll it for progress: on the MCP server's connection a repeated call with nothing new answers 'unchanged'. Defaults: warning level and above, at most 30 lines and about 1.5 KB of line text, newest last. An unknown level is refused. The reply says how many lines the filters or the cap left out and names the narrower call, and next is then that narrower call.",
    schema: {
      since: z.coerce.number().optional().describe("Return only lines after this sequence number: the nextSince of the previous answer. A cursor from an earlier editor session answers from the start of the log and says restarted"),
      minLevel: z.string().optional().describe("Minimum level: trace/debug/info/warning/error/critical (default warning). Ask for info or lower only when a warning-level answer does not hold the line"),
      pattern: z.string().optional().describe("Regular expression (ECMAScript syntax, case-insensitive, at most 256 characters); only lines that match it are returned. Plain words are a pattern: 'shader|pipeline'"),
      count: z.coerce.number().optional().describe("Max lines, taken from the newest end (default 30). Raise it only when the answer says lines were left out and a narrower level or pattern cannot find the line"),
      offset: z.coerce.number().optional().describe("Skip this many of the newest matching lines before returning (page further back into history; default 0)"),
    },
    ipcMethod: "get_log",
    run: async (args) => {
      const params = definedOnly(args);
      const reply = await editorCall("get_log", params);
      return { data: reply, next: nextLogQuery(params as LogQuery, reply) };
    },
  }),

  proxyTool({
    name: "get_scene_hierarchy",
    category: "editor",
    description: "Get the entity hierarchy tree of the current scene. Each node carries id (the entity's text \"index:version\", for example \"5123:1\", which every tool takes as entityId), name, children, enabled (the entity's own switch) and enabledInHierarchy (false when the entity or any ancestor is off, one update after the switch).",
    schema: {},
  }),

  proxyTool({
    name: "trigger_build",
    category: "editor",
    description: "Trigger a game build from the Editor's Build panel for a single platform (e.g. \"Mac\", \"Windows\"). The build runs asynchronously as an editor job; call get_build_status for its progress and, once it stops, its summary (succeeded, errors N with the first unique error lines, warnings N, the output directory). A build the panel refuses (one already running, an empty scene list, the project's asset scan still running) does not start, and the answer is the refusal with the panel's reason.",
    schema: {
      platform: z.string().describe("Target platform to build: Mac, Windows, Linux, Steam, Nintendo, Sony"),
    },
  }),

  proxyTool({
    name: "get_build_settings",
    category: "editor",
    description: "Get the Editor's current build settings: workspace/asset roots, SDK path + lib presence, and per-platform scenes, stored output directory and build configuration. Use to confirm the SDK is staged and the project is ready before trigger_build. With no project open, projectOpen is false, settingsPath and activeRenderPipeline are absent and each platform shows its defaults; the roots and SDK fields are still given.",
    schema: {},
  }),

  proxyTool({
    name: "execute_command",
    category: "editor",
    description: "Execute a named editor command (create_cube, create_terrain, etc.) or by numeric command ID. Play mode is not reachable here — use set_play_mode, which reports the resulting state and refuses an illegal transition.",
    schema: {
      name: z.string().optional().describe("Command name: create_empty, create_cube, create_sphere, create_capsule, create_plane, create_camera, create_light_dir, create_light_point, create_light_spot, create_light_ambient, assets_view_grid, assets_view_list"),
      commandId: z.coerce.number().optional().describe("Numeric command ID (alternative to name)"),
    },
    // commandId wins when both are given — the numeric id is unambiguous.
    params: ({ name, commandId }) => {
      const params: Record<string, unknown> = {};
      if (commandId !== undefined) params.commandId = commandId;
      else if (name !== undefined) params.name = name;
      return params;
    },
  }),

  proxyTool({
    name: "set_play_mode",
    category: "editor",
    description:
      "Enter, exit, pause or resume the editor's play mode, through the same actions the toolbar Play/Pause/Stop buttons drive — and pass the optional activateGameView flag if your session touches game UI, because without it no UI document mounts and every managed lookup reads dead. " +
      "Each action is legal from exactly one state and is refused with an error otherwise (entering while already playing, exiting while already editing), " +
      "and the response always reports the resulting 'playMode' so a caller never has to trust its own intent — the same vocabulary get_editor_state uses. " +
      "SCENE STATE: entering snapshots the ECS world; exiting restores that snapshot, so everything the running game changed in the ECS world is DISCARDED. Terrain reverts zone payloads only (sculpt/heightmap stores are untouched), physics is reset rather than restored, and audio voices are stopped. Nothing is ever saved on your behalf — save first if the pre-play edits matter. " +
      "Exiting can land in 'change_review' rather than 'editing' when editor commands (not game code) ran during play: that state holds those edits pending, and a second 'exit' discards them, exactly as the toolbar Stop button does. " +
      "This never switches the editor to the fullscreen game layout. Entering play brings a docked Game View tab to the front and gives its viewport the keyboard focus, as the toolbar Play button does; stopping brings back the tab that was in front and gives the focus back to the element that had it. " +
      "and it skips the toolbar's pre-play pending-download prompt — playing proceeds even if assets are still downloading. " +
      "While game scripts are building, 'enter' answers with 'waitingForScriptBuild': true and 'playMode' 'editing': the editor shows its Entering Play Mode dialog and enters when the build finishes, or stays in editing when the build fails or the dialog is canceled; poll get_editor_state for the outcome. 'exit' during that wait drops the entry and answers 'entryCanceled': true. After a failed script build, 'enter' is refused until the module rebuilds. " +
      "IF YOUR SESSION TOUCHES GAME UI, PASS activateGameView — read its description first; without it managed UI resolves nothing and looks broken.",
    schema: {
      action: z.enum(["enter", "exit", "pause", "resume"]).describe(
        "enter: editing -> playing. exit: playing/paused -> editing (or change_review). pause: playing -> paused. resume: paused -> playing. There is no frame-step action in the editor."),
      activateGameView: z.boolean().optional().describe(
        "Open the Game View if it is closed, bring its tab to the front, give its viewport UI focus and raise the editor window, unless the editor was started with --start-unfocused and none of its windows has the keyboard focus, BEFORE the transition. Default false: entering play still brings a docked Game View to the front, but does not open a closed one. " +
        "PASS true FOR ANY SESSION THAT TOUCHES GAME UI. The Game View's composite is the only thing that publishes the gameplay UI host, so while another tab is in front NO UI DOCUMENT IS MOUNTED: C# Ui.FindElement returns null and [UiElement] fields never bind. " +
        "That failure is indistinguishable from a broken scripting ABI, and the Scene View's HUD preview keeps drawing the HUD while it happens, so the screenshot looks right while every probe reads dead. " +
        "If the main editor window is unavailable the transition is refused outright rather than entering play with the caller believing the view is up. " +
        "Otherwise read the result rather than assuming it: the response carries 'gameViewActive' (read back from the dock model — this is the one that governs whether UI mounts) and 'gameViewViewportFocused' (input routing only; it can be false on the first call after the panel was closed, because the viewport element is not mounted the same frame — call again if you need input to reach the game)."),
    },
  }),

  proxyTool({
    name: "focus_view",
    category: "editor",
    description:
      "Bring the Scene View or Game View tab to the front of its dock group in the main editor window and give that view the input focus it expects. " +
      "Use it before a screenshot to choose which view is captured, or before send_key/simulate input to choose which view receives it. " +
      "The two views need opposite focus handling and this applies the right one: the Game View's viewport takes UI focus so input reaches the running game, " +
      "while the Scene View's must have UI focus cleared or UIManager would swallow its W/A/S/D camera keys. " +
      "Reports 'active', 'viewportFocused' and 'focusedElementId' read back from the dock model and UI manager after the change, not assumed from the request. " +
      "If the panel was closed it is re-docked at its default placement — its viewport may not be mounted the same frame, so if 'viewportFocused' comes back false, call again.",
    schema: {
      view: z.enum(["scene", "game"]).describe("Which viewport panel to bring to the front and focus."),
    },
  }),
];
