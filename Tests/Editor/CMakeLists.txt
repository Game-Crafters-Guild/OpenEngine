# Editor Test Sources (Google Test based)
#
# Note: These tests currently focus on SceneView/TransformTool behavior and do
# not depend on the legacy UISystem. They do, however, transitively depend on
# the new UI module via AssetRuntime's ParserRegistry (UILayoutAsset/UIStyleAsset
# registration).
set(EDITOR_TEST_SOURCES
	# The per-window dock Mount hold behind MountedViewPanels (header only).
	MountedViewPanelsTests.cpp
	CssInspectorIdleTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/CssInspector/CssInspector.cpp
	SceneViewTransformToolTests.cpp
	SceneViewTransformToolFarFromOriginTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/MeasureSceneGizmo.cpp
	# The shared gizmo icon helpers: billboard basis, icon world radius, circle emitter.
	SceneViewGizmoHelpersTests.cpp
	SceneViewGridPushBlockTests.cpp
	SceneViewFramingTests.cpp
	SceneViewProjectionTests.cpp
	MarkupEditorBridgeTests.cpp
	EntityDisplayNameTests.cpp
	MarkupRequestsTests.cpp
	MarkupRegionInspectorTests.cpp
	EntityMemberListTests.cpp
	MarkupRegionSceneViewTests.cpp
	MarkupSceneViewTests.cpp
	# The Mark-up tool menu's shape rows and their icons.
	MarkupToolMenuTests.cpp
	# The debug server's request gates over a loopback connection, with the mark-ups' gate.
	DebugServerRequestGatesTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/EditorDebugServer.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/AssistantSessionHandlers.cpp
	PickRootResolverTests.cpp
	SceneViewToolStripTests.cpp
	# The tool strip's badge count, laid out over the real editor stylesheets: inside its strip at
	# every count it can show, in both floating orientations and in the toolbar.
	SceneViewToolStripBadgeLayoutTests.cpp
	# The floating tool strip over the real editor stylesheets at UI scale 1, 1.5 and 2: centered,
	# clear of the FPS label, pinned under the viewport's top when it cannot fit, kept where dragged.
	SceneViewToolOverlayPlacementTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/Widgets/SceneView/SceneViewToolOverlay.cpp
	# The Scene View toolbar from SceneViewPanel.uxml over the real editor stylesheets: no control
	# overlap or horizontal overflow across narrow pane widths, and single-row order at wide width.
	SceneViewToolbarLayoutTests.cpp
	MarkupNotesEditCommandTests.cpp
	GizmoEllipseTests.cpp
	SceneViewPostProcessSwitchesTests.cpp
	SelectionOutlineContributorsTests.cpp
	SceneViewFarPlaneTests.cpp
	SceneViewCameraRigTests.cpp
	SceneViewCameraPoseFarFromOriginTests.cpp
	ScenePickPendingBvhTests.cpp
	# The extrude controller's hold over a mesh still preparing its picking data,
	# driven on RenderServices with no device. It stays here for its one case over an
	# editor pick provider.
	SplineConformHoldTests.cpp
	TerrainBrushPlanetCastTests.cpp
	TerrainBrushSettingsTests.cpp
	TerrainBrushBarTests.cpp
	TerrainBrushBarLayoutTests.cpp
	TerrainBrushToolTests.cpp
	TerrainHandZonesTests.cpp
	UndoRedoServiceTests.cpp
	SceneDocumentHistoryTests.cpp
	MaterialInspectorHistoryTests.cpp
	MaterialInspectorSaveTests.cpp
	# A shared lock on a range of a file, as another program that holds the file sets (Windows only).
	${CMAKE_SOURCE_DIR}/Tests/ScopedFileRangeHold.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LiveMaterialInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/MaterialInspector.cpp
	EntityMaterialTextureAssignTests.cpp
	PlayModeChangeReviewTests.cpp
	PlayModeMarkupNotesTests.cpp
	PlayModePauseTests.cpp
	PlayModeSystemGatingTests.cpp
	PlayModePlayerSettingsTests.cpp
	PlayModeSceneDirtyTests.cpp
	PlayModeSceneLoadTests.cpp
	PlayModeTimelineTests.cpp
	PlayModeAnimationGraphTests.cpp
	PlayModeValueCurveTests.cpp
	RenderPipelineInspectorTests.cpp
	# The shader inspector's stage handling for a .slang module.
	ShaderInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ShaderInspector.cpp
	InspectorSimulationRefreshTests.cpp
	InspectorSourceRowTests.cpp
	TextureCoveragePolicyRowsTests.cpp
	# The texture inspector's header suffix while the texture's first load cooks.
	TextureLoadingSuffixTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Texture/TextureLoadingSuffix.cpp
	# The status bar's registered items and "Preparing N textures".
	StatusBarItemTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Registries/StatusBarItemRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/TexturePreparingStatusItem.cpp
	ScriptVariablesEmptyStateTests.cpp
	EntityDuplicateTests.cpp
	# The editor's teleport of a live physics body to an exact world position.
	PhysicsBodyTeleportTests.cpp
	SplineNetworkUndoTests.cpp
	DefaultSceneEntitiesTests.cpp
	NewSceneSeedTests.cpp
	MaterialInspectorRemoveUnusedValuesTests.cpp
	SceneViewExposureTests.cpp
	# The Exposure settings page, which a Match test opens.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SceneViewExposureSettingsPage.cpp
	TerrainZoneStrokeCommandTests.cpp
	PlanetSculptStrokeCommandTests.cpp
	SceneBackupZonePayloadFlushTests.cpp
	PlanetHeightLayerSaveTests.cpp
	SceneBackupRecoveryTests.cpp
	SceneSaveDrivesOnceTests.cpp
	SaveBlockedDuringPlayTests.cpp
	SceneSaveStepFailureTests.cpp
	SceneLoadFailureTests.cpp
	LoadControlLayoutTests.cpp
	ScriptStatusIndicatorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scripting/ScriptStatusIndicator.cpp
	# The script menu snapshot fingerprint: an identical snapshot leaves the toolbar clean.
	ScriptMenuRegistryTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scripting/EditorScriptMenuRegistry.cpp
	TerrainEntityUndoResolutionTests.cpp
	# The Add Component preset vocabulary: the table pairing a terrain preset with
	# its canonical effect, and the three answers derived from it (picker catalog,
	# undo name, created-component list) — the sites that used to restate the
	# Terrain*Area enumerators as case labels. Leaf TU over World + the component
	# headers, so it compiles in rather than dragging InspectorPanel.cpp, which
	# keeps only the UI wiring.
	ComponentPresetsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ComponentPresets.cpp
	# A terrain area preset on a new terrain changes the ground inside its area at once, and a
	# saved area loads with the values its scene holds.
	TerrainAreaPresetGroundTests.cpp
	# Shared terrain material-layer descriptors + edit helpers behind the Terrain
	# inspector's layer cards. Header-only, so there is no production TU to compile
	# here; the widget wiring itself is covered by the editor visual gate.
	TerrainLayerTests.cpp
	SceneSwapOrderingTests.cpp
	SkeletonRuntimeUndoTests.cpp
	SplineToolTests.cpp
	SplineJunctionMarkerTests.cpp
	# Draped spline display polylines (centerline + width envelope) against the
	# shared conform ray. The drape TU shares CenterSample/HoldSurfaceAcrossGaps
	# and the world-length scaling with the placement leaf TUs below;
	# the engine's SceneRaycast provides the raycast.
	SplineDrapeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineDrapePolylines.cpp
	# Shared module suites exercise the runtime implementation through Engine.
	# Editor controller/integration tests retain the Placement forwarding headers.
	${CMAKE_SOURCE_DIR}/Engine/Modules/SplineLayout/Tests/TileLayoutTests.cpp
	# Per-station variation over that same API: the jitter/dropout/end-taper knobs
	# and their determinism contract, plus the golden that pins the DEFAULT layout
	# to what it was before the knobs existed.
	${CMAKE_SOURCE_DIR}/Engine/Modules/SplineLayout/Tests/SplineStationJitterTests.cpp
	${CMAKE_SOURCE_DIR}/Engine/Modules/SplineLayout/Tests/SeamShearTests.cpp
	${CMAKE_SOURCE_DIR}/Engine/Modules/SplineLayout/Tests/CenterlineSamplingTests.cpp
	# Fence layout: per-run station walk, bisector corner yaw, closed-loop wrap,
	# variable-length span fill and derived span frames, supplied by Engine.
	${CMAKE_SOURCE_DIR}/Engine/Modules/SplineLayout/Tests/FenceLayoutTests.cpp
	# Recipe contract: pool selection hash goldens, active-prefix/hole rules,
	# and the every-field equality guard (header-only — no extra TU).
	SplinePlacementRecipeTests.cpp
	# Same contract for the fence recipe, plus the NaN self-inequality guard
	# that keeps the settle-timer rebuild from re-arming forever.
	SplineFenceRecipeTests.cpp
	# A fence's span overrides follow its spline's points through insert,
	# delete and resample, and undo with them.
	FenceSpanOverrideRemapTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Placement/FenceSpanOverrideRemap.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Placement/RecipeEditorHooks.cpp
	# The ground authority's recipe-created cleanup through the undo journal; the
	# rest of the authority's suite is SplineRecipesTests.
	SplineGroundAuthorityUndoTests.cpp
	# Piece entities are children of the placer, so the pose both controllers
	# write is parent-local. The runtime helper uses TileLayout's TilePose; the
	# coherence half drives the real TransformHierarchySystem.
	PlacementPieceParentingTests.cpp
	# The inspector's notice control, a statement and optionally the one action
	# that resolves it: its text and action from construction, and its layout
	# over the real editor stylesheets. Its layout file is staged below; the control
	# ships in EditorSDK.dll (linked below).
	InspectorNoticeTests.cpp
	# The transient notice that confirms an action the user cannot see (a copy): shown on Show,
	# hidden once its duration passes. Its layout file is staged below.
	TransientNoticeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/TransientNotice.cpp
	# The custom title bar: when its layout or style does not load, Bind removes the custom frame, so
	# the window shows its system title bar.
	EditorTitleBarTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/EditorTitleBar.cpp
	# A row disabled through its control: every element inside the control takes the state, so an
	# enum field's dropdown draws its disabled look. Leaf TU over the editor stylesheets.
	InspectorDisabledRowTests.cpp
	# An open dropdown inside .inspector-scrollview must not inherit the Inspector's scroll-content
	# padding. Leaf TU over the editor stylesheets.
	InspectorDropdownPopupLayoutTests.cpp
	# The override marks keep a row's and a header's content in place, and a removed component's
	# title is muted. Leaf TU over the editor stylesheets.
	InspectorOverriddenMarkLayoutTests.cpp
	# The Cube LUT preview's enlarged view: a click opens it in the window, a click or Escape
	# closes it. Leaf TUs over the UI element tree.
	CubeLutPreviewPopoverTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/CubeLut/CubeLutPreview.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/CubeLut/CubeLutPreviewPopover.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/CubeLut/CubeLutStripRequest.cpp
	# The Cube LUT effect's stage notice: its text both ways, and its build from a loaded or loading
	# asset over a live asset manager.
	CubeLutStageNoticeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/CubeLut/CubeLutStageNotice.cpp
	# The effect inspector, so the notice's action is tested through the inspector's own wiring.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/CubeLut/CubeLutEffectInspector.cpp
	# The two halves that keep a generated entity from being treated as authored
	# content: the hierarchy drop rule, and the Inspector notice that says what a
	# generated entity is and selects its owner. Leaf TUs over World and the UI
	# element tree.
	GeneratedEntityGuardTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyDataProvider.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyReparentRules.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/GeneratedEntityNotice.cpp
	# The Hierarchy's Create Empty Parent over a selection: placement under the common
	# ancestor, world poses kept through the real TransformHierarchySystem, and one
	# undo step that restores the hierarchy exactly. Leaf TU over World; the ordering
	# and reparent TUs it uses are listed with their other users.
	HierarchyEmptyParentTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEmptyParent.cpp
	# A Hierarchy drop beside a sibling: the index among the children that stay, also when the target moves.
	HierarchyReparentTests.cpp
	# The Settings tree's model: order, labels, search expansion, and pages that a
	# module registers or that an aborted load purges. Leaf TU over the two registries
	# in EditorSDK.dll; the purge goes through EditorModuleRegistries.
	SettingsTreeDataProviderTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsTreeDataProvider.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Registries/EditorModuleRegistries.cpp
	# The notice a component carries when this build could not read one of its
	# authored values, in both its placements: inline over the row for the
	# reflection-driven path, hoisted to the component for a custom inspector,
	# which never runs that path. Same leaf-TU shape as the notice above.
	PreservedFieldNoticeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PreservedFieldNotice.cpp
	# The Navigation Agent inspector: the Surface row and the status of the agent's request.
	NavigationAgentInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Navigation/NavigationAgentInspector.cpp
	# The Navigation Surface inspector: its reflected rows per mode, the bake status notice and the
	# Bake action, over the reflection-driven row builder it composes.
	NavigationSurfaceInspectorTests.cpp
	# The Spline inspector's Resample Tolerance row: its simplify measures the samples in world units.
	SplineInspectorResampleTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Spline/SplineInspector.cpp
	SplineRecipeInspectorTests.cpp
	# The paving inspector: its sections, picture rows, members, junctions, notices, header badge and ground note.
	SplinePavingInspectorTests.cpp
	NavigationBakedDataSaveTests.cpp
	OceanDepthCacheSaveTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Navigation/NavigationSurfaceInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineRecipe/SplineRecipeInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineRecipe/Paving/SplinePavingInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineRecipe/Paving/SplinePavingSettingRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/SplineJunctionList/SplineJunctionList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Spline/SplineExtrudeInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineFence/SplineFenceInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineFence/SplineFencePartRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineFence/SplineFencePreview.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineRecipe/SplineRecipePreviewCanvas.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/ListItemActions.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineFence/SplineFenceOverrideFields.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SplineFence/SplineFenceOverrideRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Spline/SplinePlacementInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/DefaultComponentInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/RenderLayers/RenderLayerField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/Gizmos/NavigationSurfaceGizmo.cpp
	# The navigation debug gizmo: the agent marker 300 km out draws on the agent.
	NavDebugGizmoTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/NavDebugGizmo.cpp
	# The Model Inspector's per-submesh LOD badge: whether the renderer draws the
	# chain the importer read. The classifier asks the shared geometry resolver,
	# so the rule an author reads is checkable without a running editor.
	SubmeshLodProvenanceTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/SubmeshLodProvenance.cpp
	# The sky's Day of year field: a typed date reads as the day it falls on.
	DayOfYearTextTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/DayOfYearText.cpp
	# The control every explanatory card is built through, and the property the
	# notice tests below rest on: the copy is a Label in the tree from
	# construction, so a card is readable without a layout pass. Ships in
	# EditorSDK.dll (linked below), so there is no TU to compile in here.
	CollapsibleInfoCardTests.cpp
	# The outlined inspector action: the icon before the text, and an icon swap
	# (Pause to Play) that leaves only the new class. Ships in EditorSDK.dll too.
	InspectorActionButtonTests.cpp
	# The wide inspector button that opens a picker under itself: its width and place in the
	# column, one picker per button, and the picker again after Escape. Ships in EditorSDK.dll too.
	InspectorPickerButtonTests.cpp
	# The material inspector's two notices: the values the shader ignores and the unknown keys.
	# Same leaf-TU shape as the notices above.
	MaterialUndeclaredKeysNoticeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/MaterialKeyNotices/UndeclaredKeysNotice.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/MaterialKeyNotices/UnusedValuesNotice.cpp
	# The material inspector's section and line builders: MaterialInspectorLayoutTests builds
	# its sections and lines with them.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/MaterialInspectorSections.cpp
	# The Shape::Global authoring notices: what the shape takes away (edge,
	# falloff, transform-scoped region) and which effect it silently drops.
	# Same leaf-TU shape as the generated-entity notice above.
	TerrainVolumeNoticeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainVolumeNotices.cpp
	# The order that puts a section host ahead of the sections it hosts, over the
	# traits registry in EditorSDK.dll. Leaf TU, like the notices above.
	InspectorSectionHostsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/InspectorSectionHosts.cpp
	# The Add Component picker's icon, read from the traits registry by class. Leaf TU
	# over the component headers and the registry, like the host order above.
	ComponentPickerIconTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ComponentIconClass.cpp
	# The editor registers no UIStyle factory, so the parser gives each sheet its origin.
	EditorAssetRegistrationsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/EditorAssetRegistrations.cpp
	# The Surface Rules condition widget's testable halves: the unit and band
	# copy, the per-row ignored state, and the arm that holds the terrain preview
	# cadence open for a drag. Leaf TUs over the component header, the UI element
	# tree and TerrainService — the widget's own layout is the visual gate's, since
	# this target runs no layout pass.
	TerrainSurfaceRuleWidgetTests.cpp
	PlanetEditsNoticeTests.cpp
	TerrainDrawnNoticeTests.cpp
	TerrainSizingNoticeTests.cpp
	# The scene save's terrain step: the saved scene's identity on the document's terrains.
	TerrainSceneIdentitySaveTests.cpp
	# The grass Render Mode row's copy: the tooltip and the inactive note, over the one
	# gating answer (TerrainGrassNeedsAlpha) both are derived from. Leaf TU, no UI types.
	TerrainGrassVocabularyTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainGrass/TerrainGrassVocabulary.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleConditionVocabulary.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleNotices.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleAddPicker.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleAddSearchProvider.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleEdit.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/Planet/PlanetEditsNotice.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/Planet/PlanetAtmosphereRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainDrawnNotice.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainSizingNotice.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Texture/TextureCoveragePolicyRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainInteractiveModifierEdit.cpp
	AxisLayoutSerializerTests.cpp
	CancellableShellProcessTests.cpp
	DetachedLaunchTests.cpp
	VCSCommandExecutorTests.cpp
	# The temp root of each test program (Tests/TestTempRoot.cpp), through ProcessStreamProbe.
	TestTempRootTests.cpp
	VCSStatusPollerTests.cpp
	LoreJsonEventsTests.cpp
	SceneDiffTests.cpp
	SceneDiffLiveOverlayTests.cpp
	DrivenLinesLeftOutLogTests.cpp
	SceneDiffVcsTests.cpp
	GitUnbornHeadTests.cpp
	HierarchySearchTests.cpp
	EditorTreeResizeGestureTests.cpp
	PolyhavenDownloadCompletenessTests.cpp
	PolyhavenThumbnailCacheTests.cpp
	EditorStartupTests.cpp
	EditorCommandLineTests.cpp
	EditorSessionDescriptorTests.cpp
	StartupWindowShowGateTests.cpp
	WindowForegroundRuleTests.cpp
	# The menu bar's heading order and the contributed menu paths.
	EditorMenuBarBuilderTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorToolbar/EditorMenuBarBuilder.cpp
	# The caption row and the window title of the main window.
	MainWindowTitleTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Application/MainWindowTitle.cpp
	# The status bar's left corner: the build configuration and the editor version. Its layout file is
	# staged below; the version reads the generated build commit.
	EditorBuildStatusTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/EditorBuildStatus.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Application/BuildConfigStatus.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Application/EditorVersion.cpp
	# The Build panel's Requirements rows: a check, an install and the check after it, with stand-in
	# commands. Its layout file is staged below.
	ExportRequirementsSectionTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/BuildPanel/ExportRequirementsSection.cpp
	MainThreadHangWatchdogTests.cpp
	OpenSceneResolutionTests.cpp
	# The `path` parameter of open_asset/select_asset: resolved through the asset
	# mounts, never the CWD the engine parks at the project root. Leaf TU
	# (AssetManager only), so it compiles in rather than dragging DebugHandlers.cpp.
	OpenAssetPathTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/OpenAssetPath.cpp
	RevertSceneTests.cpp
	# SettingsStore itself ships in EditorSDK.dll (linked below); these tests
	# lock the multi-process merge-on-save contract for Preferences.json.
	SettingsStoreTests.cpp
	# The working dock layout's save and restore, over a scratch user-data root.
	WorkingLayoutPersistenceTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Docking/WorkingLayoutPersistence.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Docking/LayoutPresetController.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/LayoutPresetToolbar.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorDockNodeJson.cpp
	PhysicsProjectSettingsTests.cpp
	ShaderErrorRowsTests.cpp
	ScriptDiagnosticsByAssemblyTests.cpp
	# Script Editor language dispatch + tokenizer: shader extensions highlight as
	# GLSL, everything else as C#; pure over strings, no UI.
	ScriptSyntaxTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Script/ScriptSyntax.cpp
	ScriptDocumentDiskTests.cpp
	ScriptTextAreaTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Script/ScriptEditorPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Script/ScriptTextArea.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/CompletionPopup.cpp
	# B1: pooled GraphPortedNode slots, BindModel, Display:None surplus.
	# Leaf TUs over the Graph UI elements (no GraphCanvas.cpp — canvas compile is
	# gated by Editor; these tests cover pool/node binding without it).
	MaterialGraphVariablesTests.cpp
	MaterialGraphDiagnosticsSummaryTests.cpp
	# The verdict the controller hands the shader panel when a graph comes into
	# view. The controller TU compiles in; the preview atlas and preview host it
	# reaches are link-time no-op stubs (see MaterialGraphPreviewStubs.cpp).
	MaterialGraphControllerTests.cpp
	MaterialGraphPreviewStubs.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphController.cpp
	GraphNodePoolTests.cpp
	GraphPortDropSlotTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodeIcons.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphPort/GraphPort.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphPortedNode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphVariables.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphDiagnosticsSummary.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphNode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphPort/GraphPortDropSlot.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphCanvasEditKeys.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodePool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphOverlay.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodeSummary.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphVariableValues.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphNodeTypes.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodeRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/AnimationGraphNodeTypes.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphKindChrome.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphSubgraphStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNest.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphBlendSpace1DStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphBlendSpace2DStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphTransitionStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphAnimationRuntimeDebug.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/NodeColorSettings.cpp
	# Source-level guard: staged engine assets are resolved through
	# ApplicationPaths::GetInstallAssetsRoot() (EditorPaths' installAssetsRoot in editor
	# code), never by joining the executable directory to "Assets" or spelling the
	# bundle's Resources/Assets sibling by hand — the first offset does not exist
	# inside a macOS app bundle, the second exists only in one, and the loaders
	# that get it wrong fall back silently. Scans the production source roots,
	# compiles none of them.
	StagedAssetPathGuardTests.cpp
	# Source-level guard: no debug-server handler may reach for an engine call
	# that mutates the state it reports. It scans the editor source tree, so it
	# needs none of those sources compiled in.
	DebugServerReadPurityTests.cpp
	# The socket contract the debug server's port-exclusivity refusal rests on:
	# SO_REUSEADDR really does permit a second live bind, and a probe-connect
	# separates a live listener from a TIME_WAIT remnant. Raw sockets only, so it
	# compiles none of the server.
	DebugServerPortExclusivityTests.cpp
	# Source-level guard: the scene view keeps no cross-frame texture handle
	# outside the device-scoped cache, so no read of one can skip the rebuild
	# generation compare. Scans the source tree, compiles none of it.
	SceneViewSnapshotCacheGuardTests.cpp
	# Scene view toolbar wiring is one-shot per button instance: the panel pushes its
	# controller every frame and the UI re-runs the wiring pass on every layout, so
	# neither may re-bind an already-wired button. Leaf TU apart from
	# SceneViewController's two out-of-line members (stubbed in SceneViewLeafStubs.cpp)
	# and ToolbarDragDrop, which compiles in below.
	SceneViewToolbarWiringTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/SceneViewToolbar.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ActivateOnRelease.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ToolbarDragDrop.cpp
	# Which buttons ToolbarDragDrop::Setup makes draggable, and that the answer survives
	# the re-Setup the toolbar performs on every layout pass. Shares the ToolbarDragDrop
	# TU compiled in just above.
	ToolbarDragDropSetupTests.cpp
	# The Play button's "Audio Enabled" menu row: it toggles the engine audio mute and the
	# editor preference together, and the saved choice reaches the next session.
	PlayButtonMenuTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/PlayButtonMenu.cpp
	# The Play button's play-active class survives a click during play.
	PlayButtonStateTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/PlayButtonState.cpp
	# Shared audio mute preference used by PlayButtonMenu and EditorTopToolbar.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/AudioEnabledSettings.cpp
	# The top toolbar Play button's tooltip tracks the audio mute state on startup and toggle.
	EditorTopToolbarTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/EditorTopToolbar.cpp
	# set_component's key-consumption contract: a values key that names no field must be
	# reported, never answered `ok`. The reader is a leaf TU (nlohmann only), so it
	# compiles in directly rather than dragging DebugHandlers.cpp.
	ComponentValueReaderTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Components/ComponentValueReader.cpp
	# set_component's render layer, enum, entity and world position values: a JSON list, the scene text, all and
	# none; an enumerator name or a declared integer; a live entity id or the unset value; [x, y, z] in doubles;
	# and refusals that name the accepted values. Leaf TU (the scene text parser, the reflection table and the World).
	RenderLayerMaskValueTests.cpp
	EnumFieldValueTests.cpp
	EntityFieldValueTests.cpp
	WorldPositionFieldValueTests.cpp
	# A field of several elements is written whole or refused, with the field unchanged; one vector
	# keeps the components a short array does not give; a Transform part keeps what it does not give.
	FieldValueWriteTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Components/FieldValueReaders.cpp
	# set_component's write and get_entity_components' read through a hand-written scene schema
	# (Terrain, Spline): a read writes back unchanged, and a refused key leaves the component and a
	# spline's knots as they were. Leaf TU (scene schema + ECS + spline service).
	SchemaComponentApplyTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Components/SchemaComponentApply.cpp
	# The `sceneDegraded` shape get_editor_state reports. It reconciles two records whose
	# disagreement is the whole point — the load-time one the window title reads, and the
	# outstanding one a save answers for — so the shape is a contract worth pinning. Same leaf-TU
	# shape as the reader above (SceneLoadFailure + nlohmann), so it compiles in rather than
	# dragging DebugHandlers.cpp.
	SceneDegradedReportTests.cpp
	# The Monitors panel's Render/SkippedIndirectDraws row: the frame's count from the device's
	# running total. Header only (EditorDebugMetrics.h), so EditorDebugMetrics.cpp is not compiled in.
	EditorDebugMetricsTests.cpp
	# The Monitors panel's long monitor name ellipsis, fixed value column, and full-name tooltips
	# over the real editor stylesheets.
	MonitorsPanelTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/MonitorsPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/SceneDegradedReport.cpp
	# get_job_system's reply shape: field names and units an agent reads (the
	# thread names, runningForMs only where the pool has a start time). Leaf TU
	# (JobSystemStatistics + nlohmann).
	JobSystemReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/JobSystem/JobSystemReport.cpp
	# get_ai_trace's reply: the fields of a traced agent's decisions on a test world. Leaf TU
	# (AiTrace + nlohmann).
	AiTraceReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/AI/AiTraceReport.cpp
	# get_ecs_wave_trace's reply: the derived times and counts over hand-built frames. Leaf TU
	# (SystemWaveTrace's frame layout + nlohmann).
	SystemWaveTraceReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/SystemWaveTraceReport.cpp
	# get_render_stats' ecsSystems rows: the times and whether the pass runs each system now. Leaf TU
	# (SystemManager + nlohmann).
	EcsSystemTimesReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/EcsSystemTimesReport.cpp
	# get_frame_phases' reply and the phase history it reads: which frames are listed, the phase
	# a slow frame's excess names, spike spacing, the ECS join. Leaf TUs (the ring, the
	# SystemWaveTrace frame layout + nlohmann).
	FramePhaseReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/FramePhase/FramePhaseReport.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Diagnostics/FramePhase/FramePhaseHistory.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Diagnostics/FramePhase/FramePhaseRecorder.cpp
	# get_gpu_profiler's reply: pass rows, warnings, and the pipeline-statistics counters or the
	# reason a row has none. Leaf TU (RGFrame's timing rows + nlohmann).
	GpuProfilerReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/GpuProfiler/GpuProfilerReport.cpp
	# Where synthesized pointer input enters the engine. Injection that calls
	# UIManager directly reaches the UI alone, leaving the editor InputSystem and
	# the play-pointer remap — the whole runtime-input leg gameplay reads — unfed
	# and untestable. Leaf TU (WindowInputRouter + UIManager + Window), so it
	# compiles in rather than dragging DebugHandlers.cpp and EditorApplication.
	InjectedInputRoutingTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/InjectedInput.cpp
	# What the game's input system keeps across a switch-off of game input, and the
	# play surface it is given. Leaf TU (InputSystem and UIElement only), so it compiles
	# in rather than dragging EditorApplication.
	RuntimeInputConnectionTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/RuntimeInputConnection.cpp
	# When the editor grants the game's pointer lock, and which lock a window
	# holds. Leaf TUs (InputSystem + Window), so they compile in rather than
	# dragging EditorApplication.
	GameViewPointerLockTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/GameViewPointerLock.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/WindowCursorLock.cpp
	# Where the keyboard focus goes at Play and Stop, over a UI and a dock model with no device.
	PlayModeGameViewFocusTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/PlayModeGameViewFocus.cpp
	# The colour picker dialog's own routing: a UI-only chain, plus the
	# eyedropper's screen-wide pointer grab and the Escape that ends it. Leaf TU
	# (WindowInputRouter + std::function), so it compiles in rather than dragging
	# ColorPickerWindow.cpp and EditorApplication.
	ColorPickerWindowInputTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ColorPicker/ColorPickerWindow/ColorPickerWindowInput.cpp
	# A colour picker closes with the scope of the page that opened it. Leaf TU
	# (std::function + weak_ptr), so it compiles in rather than dragging the
	# presenter and EditorApplication.
	ColorPickerScopeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ColorPicker/ColorPickerScope.cpp
	# The color picker's box, bars and wheel end their drag when the press ends as a cancel, and
	# the picker shows its color as text in a pinned format.
	ColorPickerDragCancelTests.cpp
	ColorPickerValueTextTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/ColorPicker.cpp
	# Source-level guard: WindowInputRouter::BindBasicHandlers is the only place
	# production code binds a window's platform input handlers, so no window can be
	# given a partial chain by hand. Scans the source tree, compiles none of it.
	WindowInputRouterBindingGuardTests.cpp
	# The request-shaped half of that gate: which field a rejected pointer coordinate
	# is attributed to, and that the reply echoes the raw request number rather than
	# the infinity it narrows to. Leaf TU (nlohmann + the injection predicate above),
	# so it compiles in rather than dragging DebugHandlers.cpp.
	PointerCoordsRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/PointerCoordsRequest.cpp
	# The key readers of the debug server's input requests: the "mods" field and send_key's key
	# names. Leaf TU (nlohmann + the key codes), so it compiles in rather than dragging DebugHandlers.cpp.
	KeyRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/KeyRequest.cpp
	# The debug server's drop: a payload reaches the drop target under a point through the
	# window's drag-and-drop manager. Leaf TU (UIManager), so it compiles in rather than
	# dragging DebugHandlers.cpp.
	PerformDropRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/PerformDropRequest.cpp
	# A drag of files from another program, step by step, through the window's drag-and-drop
	# manager: the drop frame during the drag and one drop at the release. Leaf TU (UIManager).
	SystemFileDragTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/SystemFileDrag.cpp
	# The other half of the same gate: an elementId that resolves to an element with no
	# layout box. FindById is visibility-blind, so hidden elements and mount hosts come back
	# with a 0x0 box, and the centre of that box is the window corner — the pointer lands on
	# whatever is there while the reply reports success. Leaf TU (UIElement + nlohmann), so
	# it compiles in rather than dragging DebugHandlers.cpp.
	ElementPointerTargetTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/ElementPointerTarget.cpp
	# How a handler's result becomes the response: a RefuseRequest refusal goes out as
	# ok:false, any other result — one with its own "error" member included — as ok:true;
	# plus a source scan that no handler spells a refusal as an "error" member. Leaf TU
	# (nlohmann only); the pointer-request helpers above refuse through it as well.
	DebugServerReplyTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/DebugServerReply.cpp
	# Whether a UI-tree dump may claim it can prove an id absent. Two defaults quietly cut the
	# walk — maxDepth, and the hidden filter that drops whole subtrees — so an incomplete dump
	# is the normal reply, and this bookkeeping is what stops a caller reading a filter as an
	# absence. Leaf TU (UIElement + nlohmann).
	UITreeDumpTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/UITreeDump.cpp
	# Stroke-endpoint resolution for terrain_sculpt_dab. A rejected endpoint here is the
	# only place a degenerate target can die: downstream every guard is a length test, and
	# a non-finite target passes all of them. Leaf TU (nlohmann + Vector3), so it compiles
	# in directly rather than dragging TerrainDebugHandlers.cpp and EditorApplication.
	TerrainStrokeTargetTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Terrain/TerrainStrokeTarget.cpp
	# Parameter resolution for physics_raycast. Same disease as the stroke target above: a
	# JSON number outside float range narrows to inf and the backend's segment math has no
	# guard for it. Leaf TU (nlohmann + header-only Physics query types), so it compiles in
	# directly rather than dragging PhysicsDebugHandlers.cpp and the physics world service.
	PhysicsRaycastRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Physics/PhysicsRaycastRequest.cpp
	# get_render_graph_resources' lifetime/type/aliveOnly selector. The handler used to
	# discard its request context, so every filtered query answered with the full list -
	# a wrong answer shaped exactly like a right one. Leaf TU (nlohmann only), so it
	# compiles in directly rather than dragging DebugHandlers.cpp.
	RenderGraphResourceFilterTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/RenderGraphResourceFilter.cpp
	# set_play_mode's action/state contract. Play-mode transitions are the one editor
	# action where a silent no-op looks exactly like success: EnterPlayMode and
	# ExitPlayMode both return early when already in the requested state, so a request
	# that was merely forwarded would answer ok having done nothing. Also pins the wire
	# spelling shared with get_editor_state. Leaf TU (nlohmann + the state enum), so it
	# compiles in directly rather than dragging DebugHandlers.cpp.
	PlayModeRequestTests.cpp
	SaveBeforeProjectSwitchTests.cpp
	PlayModeEntryGateTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/PlayModeRequest.cpp
	# focus_view's view -> panel + focus-policy mapping. The Scene View needs UI focus
	# CLEARED (or UIManager eats its W/A/S/D camera keys) and the Game View needs its
	# viewport FOCUSED - opposite rules that look identical in a screenshot when swapped.
	# Leaf TU (nlohmann + the panel-id constants).
	ViewFocusRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/ViewFocusRequest.cpp
	# send_key's tap count: one key event a frame, so the game reads each tap as a press.
	KeyTapSequenceTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/KeyTapSequence.cpp
	# send_scroll's wheel: one delta a frame for `count` frames, after a hover frame when the pointer moves.
	ScrollSequenceTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/ScrollSequence.cpp
	# set_parallax_steps_view's enable/toggle contract: a toggle reads what the Scene Views
	# show, and a non-boolean enable is refused rather than read as truthy. Leaf TU
	# (nlohmann only).
	ParallaxStepsViewRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Parallax/ParallaxStepsViewRequest.cpp
	# bake_far_form's frameSize: a value wider than 32 bits is refused before it is narrowed.
	FarFormFrameSizeRequestTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/FarRepresentation/FarFormFrameSizeRequest.cpp
	# The material inspector's hand-off of a document's textures to the runtime material:
	# the write-back of every surface slot and the by-name transform routing
	# (Editor/Materials/MaterialRuntimeTextures, in EditorSDK).
	MaterialRuntimeTexturesTests.cpp
	# The JSON pieces of get_camera and get_render_stats: the FOV axis, the aspect from the matrix,
	# and the environment source. Leaf TU (nlohmann and the reverse-Z projection helpers): it
	# compiles in, so the suite does not compile DebugHandlers.cpp.
	RenderedViewReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/RenderedViewReport.cpp
	# Parts of get_terrain_stats (the applied split threshold, the domain, the water plane, the merge counts, the planet
	# page table, a page pool's arrivals), the heights part of get_cbt_tree_audit, and the surface part of the ground
	# queries (the bake path of the terrain under a point). Leaf TU (nlohmann, the counts structs, the snapshot,
	# SurfaceHeightQuery, the terrain service, the CBT feature).
	TerrainSplitThresholdReportTests.cpp
	TerrainTessellationReportTests.cpp
	TerrainPlanetPageTableReportTests.cpp
	TerrainPagePoolReportTests.cpp
	CornerHeightAuditTests.cpp
	GroundSurfaceReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/Terrain/TerrainStatsReport.cpp
	# get_scene_hierarchy's report, compiled in on the same terms as the projection report.
	SceneHierarchyReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/SceneHierarchyReport.cpp
	# get_log's reply: the defaults, the since cursor, the size cap and the unchanged answer
	# over a hand-filled ring. Leaf TU (the Logger ring + nlohmann).
	LogQueryReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/LogQueryReport.cpp
	# get_build_status's summary: unique error lines capped, warnings counted unless asked
	# for. Leaf TU (the Build panel's status snapshot + nlohmann).
	BuildStatusReportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/BuildStatusReport.cpp
	# The Build panel's status texts: a failed build's first error line, a completed build's warning count,
	# the refusal of a build with no scene, and the refusal while the project's startup scan runs.
	# Leaf TU (the build progress + the asset registry).
	BuildPanelStatusTextTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/BuildPanel/StatusText.cpp
	# Panel tab-icon defaults. The two panels compiled in are the light,
	# self-contained end of the panel set (Engine-only dependencies) and are enough
	# to exercise a real editor panel built the way the fallback docking path
	# builds one; the rest of the panel types are covered by the source scan.
	PanelDefaultTabIconTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/UIDemoPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/UndoHistory/UndoHistoryPanel.cpp
	# Whether a dock config authored icon= at all, and whether it authored it
	# empty, are different instructions. The two TUs below are the pair that has
	# to keep them apart: the element that receives the attribute and the parser
	# that lifts it into a panel def. Both are self-contained (UIElement only).
	DockConfigIconAttributeTests.cpp
	# menu= (panel-listing visibility) rides the same two TUs: attribute intake
	# on the element, default-true lift into the panel def, and the guarantee
	# that a delisted panel still registers and activates by id.
	DockConfigMenuAttributeTests.cpp
	# The shipped default layout through the same parser: the tabs that a new user sees first.
	DefaultDockLayoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Layout/DockConfigElements.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Layout/EditorDockConfigParser.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Startup/EditorStartup.cpp
	# Parser TU for EditorCommandLineTests — stateless free functions, same
	# compile-the-source pattern EditorStartup.cpp above uses.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Startup/EditorCommandLine.cpp
	# Sole owner of the project settings "physics" block; stateless free
	# functions over SettingsStore, same compile-the-source pattern.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/PhysicsProjectSettings.cpp
	# Session-provenance derivation for EditorSessionDescriptorTests — same
	# stateless free-function pattern; it takes the exe directory as a parameter
	# so tests can point it at synthetic trees.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Startup/EditorSessionDescriptor.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Startup/StartupWindowShowGate.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Startup/WindowForegroundRule.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchySearch.cpp
	# The tree resize step both editor trees share; free functions over the UI module.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorTreeTitleIconVars.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/VersionControl/SceneDiff/SceneDiff.cpp
	# The live overlay of the scene diff, with the driven fields that it leaves out (SceneDiffLiveOverlayTests).
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/VersionControl/SceneDiff/SceneDiffLiveOverlay.cpp
	# The scene diff's memo over the active provider (SceneDiffVcsTests); the
	# provider registry it reads ships in EditorSDK.dll.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/VersionControl/SceneDiff/SceneDiffVcs.cpp
	# Sole owner of the Shader Errors row model (parse + classify + order);
	# stateless free functions, same compile-the-source pattern.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/ShaderErrors/ShaderErrorRows.cpp
	# The Script Errors panel's rows kept per assembly; a leaf over the
	# compile-server diagnostic type, same compile-the-source pattern.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Script/ScriptDiagnosticsByAssembly.cpp
	# The editor's pick over the engine raycast (ScenePickPendingBvhTests). EditorPickProviderRegistry
	# is deliberately NOT compiled in: it ships in EditorSDK.dll (linked below), so a second copy
	# here would clone the registry singleton (issue #356 disease).
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Picking/ScenePick.cpp
	# The Scene View drop queries over the picks (ScenePickPendingBvhTests).
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewDropPlacement.cpp
	# A viewport's world edits land in its bound world and undo service (SceneViewportEditsTests).
	SceneViewportEditsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewport/SceneViewportEdits.cpp
	# The prefab drop: the placement, the refusal notice, the drop's undo step; Create Prefab, its dialog and its
	# undo step; Create Prefab from a Hierarchy entity dropped on an Assets folder (PrefabPlaceTests).
	PrefabPlaceTests.cpp
	# A prefab file change held back during Play and reported to the panels (PrefabPropagationTests).
	PrefabPropagationTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetsFolderDropRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabService.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/CreatePrefab/CreatePrefabCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/CreatePrefab/CreatePrefabDialog.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabBar.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabOverridesList/DiscardStaleOverrideCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabOverridesList/PrefabOverridesList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabOverridesList/PrefabOverridesListModel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/UnpackPrefabCommand.cpp
	# The prefab instance in the Hierarchy and the Scene View pick (PrefabHierarchyTests).
	PrefabHierarchyTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabEditorRegistration.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabHierarchyRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabInstanceDescriptions.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabOverrideRecordsCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabRemovedComponents.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/ApplyRevert/ApplyPrefabOverrideCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/InspectorOverrideRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/ApplyRevert/PrefabOverrideMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Prefabs/PrefabThumbnailHandler.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Picking/PickRootResolver.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewCameraPoseForms.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewFraming.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewProjection.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/ConvertMarkupShapeCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupEditorBridge.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupEditorSurfaces.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupRequestGate.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupCommentText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupDrawList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupGizmo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupKind.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupLabelOverlay.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupNotesEditCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupPresentation.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupRenderFeature.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupPathPort.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupRegion/MarkupRegionDisplay.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupInspectorRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupPathInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupRegion/MarkupRegionInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/EntityMemberList/EntityMemberList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupRegion/MarkupRegionPort.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupRequests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupTool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupsPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Markups/MarkupsPanelRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/AssetBoundDockPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewToolStrip.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewToolStripRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineToolStripEntry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainBrushTool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainBrushSettings.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainBrushPointerHold.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainHandZones.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainHandZoneStroke.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainBrushBar.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBrush/TerrainBrushToolStripEntry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainPresence.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewAutoExposure.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewPostProcessSwitches.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewEye.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SelectionOutlineContributors.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewGizmos.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewGizmoThickLines.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewGridPushBlock.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineOwnerQuery.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineStrokeCapture.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineTool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineSceneGizmo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SplineTool/SplineJunctionMarkers.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/Spline/SplinePointEdits.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/Spline/SplineNetworkRecordCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewTransformTool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewSelectionTool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/AnimationPreviewManager.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/PlayModeEntryGate.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/PlayModeManager.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneAutoSaveSettings.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneEditorController.cpp
	# SceneEditorController opens a project's startup scene from its build scenes and settings.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectStartupScene.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/BuildSettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneDocumentManager.cpp
	# SceneDocumentManager logs the lines a save left out once for each document.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DrivenFields/DrivenLinesLeftOutLog.cpp
	# SceneDocumentManager's asset resolver reports references it could bind to
	# neither a record nor a file into the tracker.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/MissingAssetTracker.cpp
	# SceneDocumentManager scopes its scene-build drain in a HangWatchdogPhase;
	# self-contained (Logger, the JobSystem headers and Win32), so compiling it
	# in costs nothing.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Diagnostics/MainThreadHangWatchdog.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneBackupRecovery.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainZonePayloadSaver.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/Planet/PlanetHeightLayerSaver.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Navigation/NavigationBakedDataSave.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Ocean/OceanDepthCacheSave.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/SaveSceneAsModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/SaveSceneChangesModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/RestoreSceneBackupModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/ConfirmActionModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/DefaultSceneEntities.cpp
	# The Hierarchy row icon a seeded entity gets (DefaultSceneEntitiesTests: the ground's plane icon).
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/ModelAnimationPlayMode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/AnimationPlayModeHelpers.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/AnimatorInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/TransformInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Vector3Row.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/MeshRendererInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/RenderPipelineInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Assets/AssetRelativePath.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/Render/RenderPipelineSettings.cpp
	# Inspectors build menus through CreateContextMenu(), which wraps them in
	# the InterceptableContextMenu decorator (debug-server menu automation).
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/ContextMenuBackendPolicy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/InterceptableContextMenu.cpp
	# The ownership slot every call site that does not keep a menu member shows
	# through, plus the reentrancy and shutdown hazards owning one introduces.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	OwnedContextMenuLifetimeTests.cpp
	# Handlers set on a menu built before a backend change must survive the
	# inner-backend swap its next Clear() performs.
	ContextMenuBackendSwapHandlerTests.cpp
	# The drawn menu reads an icon path as alias:path or as a file; a Windows
	# drive is a file.
	ContextMenuItemIconSourceTests.cpp
	# A press on a submenu parent keeps the menu open; a submenu opens beside
	# its parent panel, flipped left at the window edge.
	UIContextMenuSubmenuTests.cpp
	# The Hierarchy's entity edits: menu entries and keys share command ids; a
	# delete takes each selected subtree once, undoably.
	HierarchyEntityEditTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEntity/HierarchyEntityCommands.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEntity/HierarchyEntityDelete.cpp
	# Inline rename: the session the Assets browser and the Hierarchy share, and
	# the Hierarchy's entity rename on it.
	InlineRenameTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/EntityHeader/InspectorEntityNameField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/InlineRenameSession.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEntity/HierarchyEntityRename.cpp
	# The wire router: a route that crosses no body, and the short one among those.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphRouteSolver.cpp
	GraphRouteSolverTests.cpp
	GraphRouteSolverHostileTests.cpp
	# The capture fields automation reads through open_context_menu, for the
	# state only a backend setter carries (SetItemColor's swatch hex).
	MenuCaptureColorTests.cpp
	# Command id 0 addresses no row, so the decorator's setters refuse it rather
	# than smearing one stamp across every separator, submenu and label row.
	MenuCaptureZeroIdTests.cpp
	# SettingsStore/EditorPaths ship in EditorSDK.dll (linked below); the VCS
	# seam is the EditorVcsProviderRegistry there too — with no providers
	# registered in tests, ActiveIntegration() is null (the old stub behavior).
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/Polyhaven/PolyhavenService.cpp
	# The two editor surfaces that enumerate the whole registry — smart folder
	# collection and global asset search — against a project holding one asset of
	# a type both used to omit. AssetSearchProvider ships in EditorSDK.dll (linked
	# below, so no TU here); the smart folder evaluator is an Editor.exe source and
	# compiles in as a leaf over AssetRegistry plus the VCS seam noted above.
	AssetSurfaceTypeCoverageTests.cpp
	# The asset pickers leave out the editor mount's files (AssetSearchProvider, EditorSDK.dll).
	AssetPickerMountTests.cpp
	# A replaced asset search's listing job adds nothing to the newer search (AssetSearchProvider).
	AssetSearchGenerationTests.cpp
	# DeleteAssetPaths refuses a weakly-canonical path that is not strictly
	# under AssetsRoot (symlink-to-Documents). Header-only guard, same helper
	# the controller calls; AssetsBrowserController.cpp is not in this target.
	AssetDeletePathGuardTests.cpp
	# The folder a drop on the Assets folder tree lands in, and the refusal of asset files that are there
	# already. The leaf TU the controller calls; AssetsBrowserController.cpp is not in this target.
	AssetsDropDestinationTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetsDropDestination.cpp
	# The undoable delete on a watched source: its removal and its Undo's restore are each
	# announced once per asset, though the watcher reports both as well. A tag removal on the
	# same source is one undo step that tags every asset again.
	DeleteAssetPathsCommandTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/EditorTags.cpp
	# Inline rename: stem validation, the shader+material pair lookup/rewrite, and the
	# undoable command over a temp directory (no AssetManager — registry updates are the
	# command's other half and need a live editor), and the controller's rename field ending
	# when a view binds its pooled row to another entry.
	AssetRenameTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetRename.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetRenameController.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/DirectoryMenuEditItems.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/RenameAssetCommand.cpp
	# The undoable import-setting write, over a live registry: the command keys on the
	# asset's GUID, so a rename between the edit and the undo still undoes the edit.
	AssetMetaValueCommandTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/SetAssetMetaValueCommand.cpp
	# A drop's material export binds each spawned part with no material to its slot's file.
	ModelMaterialExportBindingTests.cpp
	# The Rig tab's Edit rig and Use automatic rig: the model's rig file and its key.
	ModelRigFileTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Model/ModelRigFile.cpp
	# The Inspector's Ship in builds row: what it reads for a selection, its undoable write, and its
	# column layout inside asset content.
	ShipRuleRowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ShipRules/ShipRuleRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ShipRules/ShipRuleSelection.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ShipRules/SetShipRuleCommand.cpp
	# A raw heightmap's grid edit: one undo step, the stored value back on undo, one re-decode
	# per write and none for the value the store already holds.
	RawHeightmapSettingsCommitTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/RawHeightmapSettingsCommit.cpp
	# A 16-bit PNG heightmap past the decoder's limit: refused at the terrain's decode with the fix.
	PngHeightmapDecodeLimitTests.cpp
	# A tiled heightmap base's range: the lowest and highest finite sample of the decoded heightmap.
	HeightmapDecodeRangeTests.cpp
	# A terrain heightmap's cooked pages packed into its shipped terrain container.
	TerrainPageExportTests.cpp
	# The opener registry every open entry point (Assets double-click, inspector
	# buttons) goes through, and the editor's own openers. GraphKindChrome.cpp is
	# already compiled in above for the graph-panel extension query.
	AssetOpenerRegistryTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Registries/AssetOpenerRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Assets/BuiltInAssetOpeners.cpp
	# The Scribe panel: a state-tree program file opened through the opener registry, its outline, its edits
	# and its save.
	ScribePanelTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Scribe/ScribeDocument.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Scribe/ScribeEditCommand.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Scribe/ScribePanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Scribe/ScribeWorkspace.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/FloatRangeField.cpp
	# A create from the Assets panel: the file and its undo step come together, or neither.
	AssetCreationTests.cpp
	# The selection that the reveal of a created file makes joins the create's undo step; nothing else does.
	CreatedFileSelectionJoinTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/CreatedFileSelectionJoin.cpp
	# The Terrain panel: a terrain's modifiers with the last applied on top, the switch as one undo step, the
	# selection, the empty text and the terrain picker.
	TerrainPanelTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainPanel/TerrainModifierRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainPanel/TerrainPanel.cpp
	# The Mark-ups panel bound to its shipped layout: Show All and Hide All on the Mark-ups tab only.
	# MarkupsPanel.cpp is compiled in with the other mark-up sources.
	MarkupsPanelLayoutTests.cpp
	# The C# file location a log line names, which a Log double-click opens.
	# Pure over the line text; the opener that acts on it needs a live editor.
	SourceLocationTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ScriptEditor/SourceLocation.cpp
	# The Log panel's entries, filters, counts per severity, copy text and
	# double-click decision. No UI; the panel binds a list to it.
	LogModelTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/LogModel.cpp
	# The Log list keeps its selection only on the lines it shows. Its row layout is staged below.
	LogViewTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/LogView.cpp
	# The Log panel's Channels list: the search, the count, Show All and Hide All, a row's toggle and level.
	LogChannelPopoverTests.cpp
	# The Channels list laid out over the editor stylesheets: the Level column and its heading.
	LogChannelPopoverLayoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/LogChannelPopover.cpp
	# The C# project a script opens with in the external editor: the path the
	# scripts project is generated at. Opening the editor itself needs a desktop.
	ExternalScriptEditorLauncherTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ExternalScriptEditorLauncher.cpp
	# The key the browser compares file-watch events against its current
	# directory with: the registry hands out folded roots while the watcher
	# delivers on-disk case, so both sides must key through the registry's own
	# normalizer. Header-only, same helper the controller and the data
	# providers call; AssetsBrowserController.cpp is not in this target.
	AssetPathKeyTests.cpp
	# The terrain material library inspector: registered from its own TU (no
	# BuiltInInspectorRegistration here), driven over a real asset on disk.
	TerrainMaterialLibraryInspectorTests.cpp
	MaterialTexturePreviewHostTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainMaterialLibraryInspector.cpp
	# The inspector's texture rows go through InspectorTextureSlotPreview.h, which
	# builds a MaterialTexturePreviewHost inline.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/MaterialTexturePreviewHost.cpp
	# The view overlay host and the overlay registered on it first.
	ViewOverlayHostTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ViewOverlay/ViewOverlayHost.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ViewOverlay/ViewOverlayLayer.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneLoadProgressOverlay.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/RenderPipeline/RenderPipelineStandInNotice.cpp
	# The Scene View's exposure notice: when it shows, what it says, and its Match game camera and
	# Dismiss buttons (SceneViewExposureTests holds what Match gives the Scene View).
	SceneViewExposureHintTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewExposureHintOverlay.cpp
	# The load-then-continue helper the drops and inspectors use.
	AsyncAssetHelpersTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AsyncAssetHelpers.cpp
	# A model's settings reload, which requests a model that is not loaded instead of waiting.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ModelSettingsReload.cpp
	# Source-level guard: the terrain panel and the library panel name the
	# terrain-level tiling scale identically. The terrain inspector is a component
	# inspector over a live World and the terrain service, so it is scanned rather
	# than compiled in — same shape as PanelDefaultTabIconTests above.
	TerrainMaterialPanelVocabularyTests.cpp
	# The Scene View's component-keyed gizmo registry and the volume gizmos registered on it.
	ComponentGizmoRegistryTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/ComponentGizmoRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/PostProcessVolumeGizmo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/WindVolumeGizmo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/LocalVolumeGizmo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/Gizmos/ParticleEmitterGizmo.cpp
	# The sky's Scene View overlay, registered on that registry.
	SkyPathGizmoTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyPathGizmo.cpp
	# What the sun does over the day, read once for the overlay and the readout.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunDayKind.cpp
	# The night stars' looks: their values, one undo step, the rest of the sky left alone, Custom when
	# a dial differs, Seen by independent of the look, and the pictures' values.
	StarLookPresetTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/StarLookPresets.cpp
	# The sky's star rows: the Preset list with pictures, a pick, Custom, and the Seen by tiles.
	SkyStarRowsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyStarLookRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyStarSeenByRow.cpp
	# The picture choice field (the sky's Seen by tiles): its tiles from its layout, a left click and
	# the arrows select. Its layout file is staged below.
	PictureChoiceFieldTests.cpp
	# The setup step list: one row per step, its mark, its finding and its fix. Its row layout is
	# staged below.
	SetupStepListTests.cpp
	# The Terrain Grass Preset row: Custom is a state once a dial differs, and a pick applies the preset
	# as one undo step.
	TerrainGrassPresetRowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainGrass/TerrainGrassPresetRow.cpp
	# Option pictures: every declared class has a rule naming an existing file, and back.
	OptionPicturesTests.cpp
	# The sky inspector's sun readout: its wording and the info card it is shown in.
	SkySunReadoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunReadoutCard.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunReadoutText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunPathCaptions.cpp
	# Switching the Sun path across a selection, over the real undo service.
	SkySunPathSwitchTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunPathSwitch.cpp
	# Switching the sun light's illuminance source and replacing the curve, over the real undo service.
	SkySunIlluminanceSwitchTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunIlluminanceSwitch.cpp
	# The Sun illuminance row's Link action, shown only while the scene has a sun, through the shipped sheets.
	SkySunIlluminanceRowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunIlluminanceRow.cpp
	# The card under the Sun Light field: which sun the sky uses and what moves it.
	SkySunLightCardTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunLightCard.cpp
	# What the sun illuminance curve's reference line is drawn from, compared field by field.
	SkySunCurveReferenceTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunCurveReference.cpp
	# Switching the Sky Mode across a selection, the same way.
	SkyModeSwitchTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyEnvironment/SkyEnvironmentEdit.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LuxText.cpp
	# Source-level guard on the sky inspector: which container each group's rows are added to.
	SkyInspectorSectionsTests.cpp
	# Undo of the sky edits that start and end its sun light drive, over the real undo
	# service and the production sky system, including the generic edits (the component
	# header's enable toggle, Remove Component, creation) that start one through the sky's
	# registered record.
	SkySunLinkUndoTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunLinkUndo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyEnvironment/SkyEnvironmentComponentTraits.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyEnvironment/SkyEnvironmentCreation.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyOrdering.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyReparent.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/GenericEditUndo.cpp
	# The editor's terrain creation over the engine's provisioning: the rules volume's
	# hierarchy position and the refusal text.
	TerrainEntityProvisioningTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainEntityProvisioning.cpp
	# After a create or a ground change the Scene View camera sees the terrain: the framing bounds of a
	# terrain and the lift over a new ground.
	TerrainInViewTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainInView/NewPlanetFrame.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainInView/TerrainGroundWatch.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainInView/TerrainInViewOverlay.cpp
	# The creation switches the template ground off through the entity toggle.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEnableState.cpp
	# The inspector's render layer rows: one layer per selected entity, for a reflected row and the
	# Terrain row (DefaultComponentInspector.cpp and TerrainInspector.cpp compile in above).
	RenderLayersRowTests.cpp
	# The element tree searches that the Editor tests share (UIElementSearch.h).
	UIElementSearchTests.cpp
	# The terrain inspectors' edits as undo steps: a terrain area's Weight (a drag, a typed value, Escape) and the terrain's shadow toggles.
	TerrainInspectorUndoTests.cpp
	# The default inspector's row and option words from // @ge-label, else the identifier as words.
	InspectorLabelRowTests.cpp
	# The default inspector's float64 row: the exact double on display, on a typed commit and on a label drag.
	InspectorDoubleRowTests.cpp
	# The default inspector's world position rows: one exact double row per axis, shown and committed.
	InspectorWorldPositionRowTests.cpp
	# The default inspector's string row: Escape cancels on one entity and over names that differ.
	InspectorStringRowTests.cpp
	# The default inspector's number rows over values that differ: Escape and a cancelled label drag write nothing.
	InspectorMixedNumberRowTests.cpp
	# The shared slider rows over values that differ: Escape during a drag or after typing writes nothing.
	InspectorComponentSliderRowCancelTests.cpp
	# The Physics Body, Physics Collider and Character Controller number rows over values that differ: Escape writes nothing.
	InspectorPhysicsNumberRowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Physics/PhysicsBodyInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Physics/PhysicsColliderInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/CharacterControllerInspector.cpp
	# The Transform inspector's Local Position row: the exact double position on display and on a typed commit.
	TransformInspectorPositionRowTests.cpp
	# The Transform inspector over a selection of two: Escape and a cancelled label drag keep each transform.
	TransformInspectorEscapeTests.cpp
	# The Transform inspector and the basis: a typed position keeps a sheared or mirrored basis, and each scale or
	# rotation preview starts from the transform at the start of the edit.
	TransformInspectorBasisTests.cpp
	# The Mesh Renderer's Shadow Casting row: one choice sets the mode on each selected entity.
	ShadowCastingRowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ShadowCastingRow.cpp
	# The Hierarchy's render layer row: the project's names in its text, and the per-layer edit of
	# a selection.
	HierarchyRenderLayerEditTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyRenderLayerEdit.cpp
	# The Scene View's layer filter, saved per user and per project.
	SceneViewLayerFilterTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewLayerFilter.cpp
	# One undo step for a write that adds or changes components it does not name in advance.
	EntityComponentsEditTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/EntityComponentsEdit.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Entities/ComponentEnabledToggle.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Entities/ComponentRemoval.cpp
	# Source-level guard on dropdown option icons: the classes the Light and Camera fields
	# declare, the rules that answer them, and the artwork those rules name must agree. The
	# fields are component inspectors, so they are scanned rather than compiled in.
	DropdownOptionIconsTests.cpp
	# Source-level guard on the other half of that panel: its sections are bars, which only
	# happens while the class it asks for and the rule that answers it both exist.
	TerrainInspectorSectionStyleTests.cpp
	# The component color row on a ColorLinear member: apply, alpha kept, undo.
	InspectorComponentColorRowTests.cpp
	InspectorEffectColorPickerTests.cpp
	# A cancelled color-grade wheel drag keeps the band offset and adds no undo step.
	ColorGradeWheelCancelTests.cpp
	# A color-grade band's hex field shows and reads the band's tint as #RRGGBB.
	ColorGradeHexFieldTests.cpp
	# A color-grade band range row stores a typed limit and keeps a band's start at or below its end.
	ColorGradeBandRangeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/ColorGradeEffectInspector.cpp
	# Every row label of a hand-built inspector reads as words; the inspectors are compiled in.
	InspectorRowLabelWordsTests.cpp
	# The Audio Emitter inspector's Audio Clip field: first row, Audio filter, undo and multi-selection.
	AudioEmitterInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/AudioEmitterInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/CrtEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessVolumeInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/VolumetricCloudsInspector.cpp
	LensFlareColorPickerTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LensFlareSourceInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurvePresetPicker.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurvePresets.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/RenameLayoutModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/BloomEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/ColorFilterEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/AtmosphericCloudLayerInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/FilmSimulationEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/HeightFogEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/VolumetricFogEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/VhsEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PostProcessEffects/VignetteEffectInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
	# The grass inspector's Root Color row (Auto or authored), built in process over a live
	# World with a stub colour picker. The terrain panel's inspectors register from one TU.
	TerrainGrassRootColorRowTests.cpp
	# The grass inspector's soil rows (Darken Ground, Soil Color), built the same way.
	TerrainGrassSoilRowsTests.cpp
	# The planet rows: a Planet Radius commit rebuilds the inspector for the sculpt refusal notice.
	TerrainPlanetRowsTests.cpp
	# The Domain and grass Render Mode dropdowns: a value that is not a number changes nothing.
	TerrainInspectorDropdownValueTests.cpp
	# The planet's atmosphere rows: the mode, the height in the mode's unit, Auto read-only, one undo step.
	PlanetAtmosphereRowsTests.cpp
	# The planar terrain's read-only Height range line, in meters.
	TerrainHeightRangeRowTests.cpp
	# The planar terrain's Samples Per Meter row and Match Heightmap action at the 0.01 minimum.
	TerrainSamplesPerMeterRowTests.cpp
	# The Noise effect rows: the Mode and Preset rows and the notices of a Generated noise.
	TerrainNoiseEffectRowsTests.cpp
	# The terrain area inspector: Add Effect starts an effect with its preset's values, and the Paint
	# Layer rows read the terrain a new paint area paints.
	TerrainAreaInspectorTests.cpp
	# The Base section's Function rows: the registered names, the Seed field and its dice button, the
	# notice and the Generating badge.
	TerrainFunctionBaseRowsTests.cpp
	# The Base section's Heightmap picker: the formats the base reads, no other texture, no editor file.
	TerrainHeightmapPickerTests.cpp
	# The Surface Rules rows: an Inspector edit of a rule row clears the provisioned mark.
	TerrainRuleRowsProvisionedMarkTests.cpp
	# The Add Rule picker: its two groups, a ready-made rule in one pick, and the question before a
	# rule set replaces rules.
	TerrainRuleAddPickerTests.cpp
	# The rule list: a moved rule changes the stored order as one undo step, and the Measures list
	# follows the inspected terrain's own kind.
	TerrainRuleListTests.cpp
	# The provisioned surface rules in a save of the tiled-stream fixture: the mark and no rule row,
	# the same bytes after edit-mode frames, and a file of either form loads.
	ProvisionedSurfaceRulesSaveTests.cpp
	# A condition's band in an Inspector 384 px and 360 px wide: the high edge's field is inside its
	# row and the weight profile strip has the slider track's width.
	TerrainRuleBandRowLayoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRule/TerrainRuleWeightProfileStrip.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/ReorderableSectionList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainBaseSourceSection.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainHeightmapCandidates.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainModifier/GeneratedNoiseNoticeHost.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainModifier/TerrainModifierInspectors.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/SeedField.cpp
	# The Grass Area region's Darken Ground row: the absolute it lands on, its zero-amount notice and
	# the drag holding the terrain's interactive-edit signal.
	TerrainGrassRegionRowsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainGrass/TerrainGrassRegionRows.cpp
	# Source-level guard on the Asset View preview: it fits a raw texture only while it both asks
	# for contain sizing and overrides the texture's intrinsic 9-slice with a zero slice. The panel
	# drives a video player and GPU texture uploads, so it is scanned rather than compiled in.
	AssetViewPreviewSliceTests.cpp
	# The measured half of that same pair, for the class an inspector sub-heading shares with a
	# component title: a declaration that suits the fixed-height header row can cost the
	# sub-heading its height, which no structural check can see. Lays the real widgets out over
	# the real editor stylesheets, so the section widget is compiled in rather than scanned.
	InspectorSectionHeaderLayoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/InspectorSection.cpp
	# The material inspector's row rhythm, measured the same way: every section bar, row and line
	# one row gap below the last, open or closed, in the entity inspector and the asset view.
	MaterialInspectorLayoutTests.cpp
	# The percent row's value box holds "100 %" at the inspector's default width.
	InspectorPercentRowLayoutTests.cpp
	# The X, Y and Z boxes of a Vector3 field never lie over each other: in a narrow inspector row and on a graph
	# node at the lowest zoom.
	Vector3FieldLayoutTests.cpp
	# An inspector label drag locks the pointer only past the drag threshold.
	InspectorLabelDragPointerLockTests.cpp
	# A pending asset's header: the name ellipsises first and "preparing" stays right after it.
	PendingAssetHeaderLayoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/PendingAssetHeader.cpp
	# The Hierarchy's slider-and-search row, laid out over the real editor stylesheets, and the
	# search-bar placement that moves it. The row, its slider and the search-bar registry are
	# compiled in.
	HierarchyNavigationBarLayoutTests.cpp
	# A panel search with a filter keeps its hint's room at rest and makes room for the filter on focus.
	PanelSearchBarLayoutTests.cpp
	# The row's slider contract: wheel pass-through, the resize gesture, the size round trip.
	HierarchyNavigationBarTests.cpp
	# The editor theme's own slider track colours, over the real theme sheets.
	EditorSliderThemeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyNavigationBar.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/ItemSizeSlider.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/EditorSearchBars.cpp
	# The accent sheet a picked accent color writes: the active tool's fill follows the accent.
	EditorAccentColorStylesheetTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/UIAccentStyleHelper.cpp
	# The terrain panel's material surface: the library's materials as a grid, the channel-role
	# binding under it, and the picker semantics both terrain material surfaces share. Sits over
	# the library asset, UndoRedoService and the library inspector's tint encoding — that TU is
	# compiled in above — and is where the library inspector takes its undoable whole-document
	# edit and its add path from.
	TerrainRoleMaterialsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainRoleMaterials.cpp
	# TerrainRoleMaterials calls InspectorUI::AddComponentSection, which lives here.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/InspectorComponent/InspectorComponentSection.cpp
	# The material-library mint, reached from SceneDocumentManager::Save above. Its file
	# creation goes through AssetCreation, whose other entry points are Engine-side (material
	# compiler, model bridge) and resolve through Engine.dll.
	TerrainMaterialLibraryMintTests.cpp
	# The join between a bound library and the entries extraction reads. An engine-side chain
	# (AssetManager + TerrainMaterialLibraryCache), hosted here because it needs an initialized
	# EngineCore, which this target already stands up for the terrain picking tests.
	TerrainMaterialLibraryConsumptionTests.cpp
	# The whole chain at once, editor-shaped: the REAL ComposedIsland scene through the real
	# loader + real TerrainExtractionSystem against a Vulkan device, asserting on the mapped
	# table SSBO bytes. Fixture: Engine/Tests/Fixtures/TerrainMatlibScene (StageTestAssets).
	TerrainMaterialLibraryEditorSceneTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Terrain/TerrainMaterialLibraryMint.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetCreation.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/EntityMaterialTextureAssign.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Materials/MaterialFile.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/SmartFolder/SmartFolderFilterEvaluator.cpp
	# SettingsPanel / shortcut-catalog stub: real SettingsPanel.cpp is ~7000
	# lines with heavy UI control deps, and EditorShortcuts.cpp loads
	# Preferences.json. Compiled TUs call NotifyActivePipelineChanged,
	# MatchesCatalogShortcut, and ShouldSuppressEditorShortcutActions; the
	# stub defines those without pulling the panel or the catalog TU.
	SettingsPanelStub.cpp
	# Leaf stubs for SceneViewController members that SelectionTool and the
	# toolbar call; the real definitions live in SceneViewController.cpp (heavy
	# deps). No EditorTests test file exercises scene-view pick callbacks, so
	# no-op link-time stubs are sufficient.
	SceneViewLeafStubs.cpp
	# Additional layout/pool cases (same production TUs as GraphNodePoolTests above).
	ActivateOnReleaseTests.cpp
	GraphDiagnosticsStripTests.cpp
	GraphNodeLayoutTests.cpp
	GraphNodeIconsTests.cpp
	GraphNodeRegistryTests.cpp
	GraphKindChromeTests.cpp
	GraphSubgraphStoreTests.cpp
	GraphBlendSpace1DStoreTests.cpp
	GraphBlendSpace2DStoreTests.cpp
	GraphTransitionStoreTests.cpp
	GraphLocomotionSampleTests.cpp
	GraphAnimationRuntimeDebugTests.cpp
	GraphNestTests.cpp
	# Node-preview atlas cell bookkeeping: stable assignment across graph edits,
	# page growth, recycling, and the CSS sprite addressing a thumb paints with.
	# Pure logic — no device — so the layout TU compiles in as a leaf.
	GraphPreviewAtlasLayoutTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/GraphPreview/GraphPreviewAtlasLayout.cpp
	# The preview projection that turns constant-node values into material param
	# lane reads. Pure model-to-model logic — no device, no EditorContext — so it
	# compiles in as a leaf the same way the layout does.
	MaterialGraphPreviewModelTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphPreviewModel.cpp
	# The atlas's ViewRegistry camera/view slots: allocated on the first tick with
	# cells, and handed back on Shutdown. Needs a real device + RenderServices, so
	# it skips where no Vulkan device is available.
	GraphPreviewAtlasViewLifetimeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/GraphPreview/GraphPreviewAtlas.cpp
	# The registration surface panel-owned render-graph participants reach the
	# frame through. Needs a real RGFrame (headless device via UIRgTestHarness),
	# so it skips where no Vulkan device is available.
	RenderGraphTickRegistryTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/RenderGraphTickRegistry.cpp
	# The impostor tracker: its change detection, the Impostor switch, the far mark and the model's list.
	FarRepresentationEditorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarPlacementTracker.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarNeedSweep.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarBuild/FarBuildSceneRead.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarBuild/FarBuildBake.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarRefusal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarFormPreviews.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarRepresentationBakeService.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/FarRepresentation/FarRepresentationEditorService.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/FarRepresentation/ModelImpostor/ModelImpostorList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/FarRepresentation/ModelImpostor/ModelImpostorSection.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/FarRepresentation/FarForm/FarFormList.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/FarRepresentation/FarForm/FarFormRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/FarRepresentation/FarForm/FarFormStatusView.cpp
	# Staging viewports: each shows its own pooled view through its own texture name.
	StagingViewportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/StagingViewport.cpp
	# Inspector graph parameter rows: schema/keys, not typeId special cases.
	# Leaf TU — InspectorPanel.cpp stays out of EditorTests.
	GraphInspectorRowsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphInspectorRows.cpp
	# The reference fields show the object a GUID names: name, glyph, tooltip, missing state.
	ReferenceFieldTests.cpp
	# A window resize recreates the swapchain once per frame, and only at a new size.
	WindowSwapchainResizeTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Display/WindowSwapchainResize.cpp
	# The missing-asset tracker rescans when the asset manager reports changed files.
	MissingAssetTrackerTests.cpp
	# The Hierarchy's identity diff asks for no rebuild when entities are only switched on or off.
	HierarchyRowComponentsTests.cpp
	# A row's tree id: the codec round trip, and a ghost row that decodes to no entity.
	HierarchyTreeIdTests.cpp
	# Suites above leave the engine running; this shuts it down before the process exits.
	${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
	# The run's own editor user-data root, and the failure of a test that leaves another root.
	EditorTestUserDataRootGuard.cpp
)
# Always create EditorTests when BUILD_TESTING is enabled; no UISystem/UI gating.
add_executable(UndoHistoryTests
	UndoHistoryTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/History/HistoryGraph.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/UndoRedoService.cpp
)
target_include_directories(UndoHistoryTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Apps/Editor/Include
    ${CMAKE_SOURCE_DIR}/Engine/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/Mathematics/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/Events/Include
)
target_link_libraries(UndoHistoryTests PRIVATE Engine GTest::gtest_main)
ge_set_output_tests(UndoHistoryTests)
ge_stage_runtime_dependencies(UndoHistoryTests)
add_test(NAME UndoHistoryTests
    COMMAND "${CMAKE_COMMAND}"
        -DTEST_EXE=$<TARGET_FILE:UndoHistoryTests>
        -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:UndoHistoryTests>
        -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

add_executable(EditorTests ${EDITOR_TEST_SOURCES})

# Find Google Test
find_package(GTest REQUIRED)

add_executable(GraphPanelHistoryTests
	GraphPanelHistoryTests.cpp
	GraphCanvasTests.cpp
	SettingsPanelStub.cpp
	GraphPanelVariableNameTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/InspectorNotice.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphNodeTypes.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/ShaderGraph/MaterialGraph/MaterialGraphNode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/EditorSearchBars.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/ContextMenuBackendPolicy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/InterceptableContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/AnimationGraphNodeTypes.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphInspectorRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphVariableValues.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/GraphPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/ConfirmActionModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/SaveSceneChangesModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphCanvas.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphCanvasEditKeys.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphRouteSolver.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodeIcons.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodeRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodePool.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNode/GraphNodeSummary.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphPort/GraphPort.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphPort/GraphPortDropSlot.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphPortedNode.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphOverlay.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphKindChrome.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphSubgraphStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphNest.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/GraphTransitionStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Graph/NodeColorSettings.cpp
)
target_include_directories(GraphPanelHistoryTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
	${CMAKE_SOURCE_DIR}/Tests
)
target_link_libraries(GraphPanelHistoryTests PRIVATE Engine EditorSDK GTest::gtest_main)
if(MSVC)
	target_compile_options(GraphPanelHistoryTests PRIVATE /bigobj /wd4100)
endif()
set_target_properties(GraphPanelHistoryTests PROPERTIES
	CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(GraphPanelHistoryTests)
ge_stage_runtime_dependencies(GraphPanelHistoryTests)
if(TARGET StageTestAssets)
	add_dependencies(GraphPanelHistoryTests StageTestAssets)
endif()
add_test(NAME GraphPanelHistoryTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:GraphPanelHistoryTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:GraphPanelHistoryTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The Scene View notice overlay itself: EditorTests and the create targets stub it to read the notice text.
add_executable(SceneViewNoticeOverlayTests
	SceneViewNoticeOverlayTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewNoticeOverlay.cpp
)
target_include_directories(SceneViewNoticeOverlayTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
)
target_link_libraries(SceneViewNoticeOverlayTests PRIVATE Engine EditorSDK GTest::gtest_main)
set_target_properties(SceneViewNoticeOverlayTests PROPERTIES
	CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(SceneViewNoticeOverlayTests)
ge_stage_runtime_dependencies(SceneViewNoticeOverlayTests)
# The banner with a button is an InspectorNotice, which builds its plate from this layout.
ge_stage_test_asset(SceneViewNoticeOverlayTests
	"${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/InspectorNotice/InspectorNotice.uxml"
	"Assets/UI/controls/InspectorNotice/InspectorNotice.uxml")
add_test(NAME SceneViewNoticeOverlayTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:SceneViewNoticeOverlayTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:SceneViewNoticeOverlayTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# Pure editing algorithms, independent of UI initialization and engine fixtures.
add_executable(AnimationEditingTests AnimationEditingTests.cpp)
target_include_directories(AnimationEditingTests PRIVATE ${CMAKE_SOURCE_DIR}/Apps/Editor/Include)
target_compile_features(AnimationEditingTests PRIVATE cxx_std_20)
target_link_libraries(AnimationEditingTests PRIVATE GTest::gtest GTest::gtest_main)
ge_set_output_tests(AnimationEditingTests)
add_test(NAME AnimationEditingTests COMMAND $<TARGET_FILE:AnimationEditingTests>)

# Keep the entity toggle's coverage focused and out of EditorTests' large Unity batches.
# Inserting files into those batches can reshuffle unrelated editor translation units whose
# anonymous namespaces contain duplicate helper names.
add_executable(HierarchyEnableStateTests
	HierarchyEnableStateTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEnableState.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyRowActivity.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyRowEye.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewEye.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyLightIconTint.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Entities/EntityDisplayName.cpp
	# EntityDisplayName reads a component's UntitledName from the traits registry.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Entities/EditorComponentTraits.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/InspectorEntityActivity.cpp
	# The undo service replays its steps through the history graph.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/History/HistoryGraph.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/UndoRedoService.cpp
)
target_include_directories(HierarchyEnableStateTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	# UIRgTestHarness.h: a headless device for the tree the row test lays out.
	${CMAKE_SOURCE_DIR}/Engine/Modules/UI/Tests
)
target_link_libraries(HierarchyEnableStateTests PRIVATE
	Engine
	SharedHeadlessDeviceTestSupport
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(HierarchyEnableStateTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(HierarchyEnableStateTests)
ge_stage_runtime_dependencies(HierarchyEnableStateTests)
add_test(NAME HierarchyEnableStateTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:HierarchyEnableStateTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:HierarchyEnableStateTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The Hierarchy's model-thumbnail lookup with and without the panel's child lists.
# Its own target for the same reason as HierarchyEnableStateTests.
add_executable(HierarchyModelThumbnailTests
	HierarchyModelThumbnailTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.cpp
	# What HierarchyEntityIcon.cpp reaches: the component traits registry for an
	# entity's kind, and the Polyhaven cache directory for a placeholder's thumbnail.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Entities/EditorComponentTraits.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/Polyhaven/PolyhavenService.cpp
	# PolyhavenService reads its cache directory from the editor preferences.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
)
target_include_directories(HierarchyModelThumbnailTests PRIVATE ${CMAKE_SOURCE_DIR}/Apps/Editor/Include)
target_link_libraries(HierarchyModelThumbnailTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(HierarchyModelThumbnailTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(HierarchyModelThumbnailTests)
ge_stage_runtime_dependencies(HierarchyModelThumbnailTests)
add_test(NAME HierarchyModelThumbnailTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:HierarchyModelThumbnailTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:HierarchyModelThumbnailTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# What the 9-slice editor offers on a texture it cannot write. Its own target
# rather than a file in EDITOR_TEST_SOURCES, for the reason above: the control's
# anonymous namespace would join EditorTests' unity batches.
add_executable(NineSliceFieldTests
	NineSliceFieldDisabledInputTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/NineSliceField.cpp
)
target_include_directories(NineSliceFieldTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
)
target_link_libraries(NineSliceFieldTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(NineSliceFieldTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(NineSliceFieldTests)
ge_stage_runtime_dependencies(NineSliceFieldTests)
add_test(NAME NineSliceFieldTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:NineSliceFieldTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:NineSliceFieldTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The shared curve editor's axis, reference line and playback marker. Its own
# target for the reason above; it links EditorSDK for the curve editor settings
# the playback indicator reads its colour from.
add_executable(CurveFieldTests
	CurveFieldTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
)
target_include_directories(CurveFieldTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Engine/Modules/UI/Tests
)
target_link_libraries(CurveFieldTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(CurveFieldTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(CurveFieldTests)
ge_stage_runtime_dependencies(CurveFieldTests)
ge_stage_test_asset(CurveFieldTests
	"${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/Fonts/Roboto-Regular.ttf"
	"Assets/Fonts/Roboto-Regular.ttf"
)
add_test(NAME CurveFieldTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:CurveFieldTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:CurveFieldTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The light inspector's color reset over its real label events and undo service.
add_executable(LightInspectorTests
	LightInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LightInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LuxText.cpp
)
target_include_directories(LightInspectorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
)
target_link_libraries(LightInspectorTests PRIVATE Engine EditorSDK GTest::gtest GTest::gtest_main)
set_target_properties(LightInspectorTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(LightInspectorTests)
ge_stage_runtime_dependencies(LightInspectorTests)
add_test(NAME LightInspectorTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:LightInspectorTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:LightInspectorTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# An undo step recorded by the PhysicsBody Inspector section applies after the section is destroyed.
add_executable(PhysicsBodyInspectorUndoTests
	PhysicsBodyInspectorUndoTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Physics/PhysicsBodyInspector.cpp
)
target_include_directories(PhysicsBodyInspectorUndoTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
)
target_link_libraries(PhysicsBodyInspectorUndoTests PRIVATE Engine EditorSDK GTest::gtest GTest::gtest_main)
set_target_properties(PhysicsBodyInspectorUndoTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(PhysicsBodyInspectorUndoTests)
ge_stage_runtime_dependencies(PhysicsBodyInspectorUndoTests)
add_test(NAME PhysicsBodyInspectorUndoTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:PhysicsBodyInspectorUndoTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:PhysicsBodyInspectorUndoTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The retarget map inspector's notices about the map's models, read from the built inspector tree.
add_executable(RetargetMapInspectorTests
	RetargetMapInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/RetargetMapInspector.cpp
)
target_include_directories(RetargetMapInspectorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
)
target_link_libraries(RetargetMapInspectorTests PRIVATE Engine EditorSDK GTest::gtest GTest::gtest_main)
set_target_properties(RetargetMapInspectorTests PROPERTIES
	CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(RetargetMapInspectorTests)
ge_stage_runtime_dependencies(RetargetMapInspectorTests)
# The notices are InspectorNotice controls, which build their plate from this layout.
ge_stage_test_asset(RetargetMapInspectorTests
	"${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/InspectorNotice/InspectorNotice.uxml"
	"Assets/UI/controls/InspectorNotice/InspectorNotice.uxml")
add_test(NAME RetargetMapInspectorTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:RetargetMapInspectorTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:RetargetMapInspectorTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

add_executable(MeasureInspectorTests
	MeasureInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/MeasureInspector.cpp
)
target_include_directories(MeasureInspectorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
)
target_link_libraries(MeasureInspectorTests PRIVATE Engine EditorSDK GTest::gtest GTest::gtest_main)
set_target_properties(MeasureInspectorTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(MeasureInspectorTests)
ge_stage_runtime_dependencies(MeasureInspectorTests)
add_test(NAME MeasureInspectorTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:MeasureInspectorTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:MeasureInspectorTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The sky inspector's sun path rows, typed into and dragged over the real undo
# service. Its own target for the reason above: the rows draw the day on the
# shared curve editor, whose sources stay out of EditorTests' unity batches.
add_executable(SkySunPathRowsTests
	SkySunPathRowsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunPathRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunPathCaptions.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunReadoutCard.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunReadoutText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LuxText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/DayOfYearText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunDayKind.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunPathSwitch.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyEnvironment/SkyEnvironmentEdit.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunLinkUndo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
)
target_include_directories(SkySunPathRowsTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
)
target_link_libraries(SkySunPathRowsTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(SkySunPathRowsTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(SkySunPathRowsTests)
ge_stage_runtime_dependencies(SkySunPathRowsTests)
add_test(NAME SkySunPathRowsTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:SkySunPathRowsTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:SkySunPathRowsTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The Day Cycle editor surfaces (the profile inspector, the Day Cycle window, the working copy they
# share, the save rule and the scrub of the scene's time of day) over a real asset manager, the real
# undo service and the production sky system. Its own target for the reason above: the track rows
# draw on the shared curve editor.
add_executable(DayCycleEditorTests
	DayCycleProfileSaveTests.cpp
	DayCycleProfileInspectorTests.cpp
	DayCycleWindowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleAxis.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleDescriptionField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleEditorServices.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleProfile/DayCycleProfileControls.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleProfile/DayCycleProfileInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleProfile/DayCycleProfileSave.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleRowsHost.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleScrub.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleShippedProfiles.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleTrackRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleWindow/DayCycleWindow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleWindow/DayCycleWindowRegistration.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DayCycle/DayCycleWorkingCopy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetCreation.cpp
	SceneViewNoticeDialogStub.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/EntityMaterialTextureAssign.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Materials/MaterialFile.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LuxText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunPathCaptions.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunReadoutText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunDayKind.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyEnvironment/SkyEnvironmentEdit.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunLinkUndo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
	${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
)
target_include_directories(DayCycleEditorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Engine/Tests
	${CMAKE_SOURCE_DIR}/Tests
)
target_link_libraries(DayCycleEditorTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(DayCycleEditorTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(DayCycleEditorTests)
ge_stage_runtime_dependencies(DayCycleEditorTests)
ge_stage_test_asset(DayCycleEditorTests
	"${CMAKE_SOURCE_DIR}/Engine/Assets/DayCycles/Default.daycycle.json"
	"Assets/DayCycles/Default.daycycle.json"
)
ge_stage_test_asset(DayCycleEditorTests
	"${CMAKE_SOURCE_DIR}/Engine/Assets/DayCycles/ClearDay.daycycle.json"
	"Assets/DayCycles/ClearDay.daycycle.json"
)
add_test(NAME DayCycleEditorTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:DayCycleEditorTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:DayCycleEditorTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The sky inspector's drive set: the custom illuminance curve switch and the colour switch shown
# under it. Its own target for the reason above: the drive rows draw the curve on the shared curve
# editor, with its preset picker and its context menu.
add_executable(SkySunDriveRowsTests
	SkySunDriveRowsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunDriveRows.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyDayCurveRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunCurveReference.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/LuxText.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunIlluminanceSwitch.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkyEnvironment/SkyEnvironmentEdit.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Sky/SkySun/SkySunLinkUndo.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CubicBezierField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurvePresetPicker.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurvePresets.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/ContextMenuBackendPolicy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/InterceptableContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/RenameLayoutModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
)
target_include_directories(SkySunDriveRowsTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
)
target_link_libraries(SkySunDriveRowsTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(SkySunDriveRowsTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(SkySunDriveRowsTests)
ge_stage_runtime_dependencies(SkySunDriveRowsTests)
add_test(NAME SkySunDriveRowsTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:SkySunDriveRowsTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:SkySunDriveRowsTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The camera inspector's Compensation Curve row over the real undo service. Its own target for the
# reason above: the row draws the curve on the shared curve editor, with its context menu.
add_executable(ExposureCompensationCurveRowTests
	ExposureCompensationCurveRowTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/ExposureCompensationCurveRow.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/ContextMenuBackendPolicy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/InterceptableContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/RenameLayoutModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
)
target_include_directories(ExposureCompensationCurveRowTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
)
target_link_libraries(ExposureCompensationCurveRowTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ExposureCompensationCurveRowTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ExposureCompensationCurveRowTests)
ge_stage_runtime_dependencies(ExposureCompensationCurveRowTests)
add_test(NAME ExposureCompensationCurveRowTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ExposureCompensationCurveRowTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ExposureCompensationCurveRowTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The particle stack inspector over a processor type registered by the test, not the particle
# module: its section, rows, picker entry and undo come from the descriptor alone. Its own target
# for the reason above: the inspector draws curves on the shared curve editor.
add_executable(ParticleStackInspectorTests
	ParticleStackInspectorTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Particles/ParticleStack/ParticleStackInspector.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Particles/ParticleStack/ParticleStackEditor.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Particles/ParticleParameterFields.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Vector3Row.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Particles/ParticleProcessorSearchProvider.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/Particles/ParticleStack/ParticleStackReference.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/InspectorComponent/InspectorComponentSection.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/CurveTangents.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/ContextMenuBackendPolicy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/InterceptableContextMenu.cpp
)
target_include_directories(ParticleStackInspectorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
)
target_link_libraries(ParticleStackInspectorTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ParticleStackInspectorTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ParticleStackInspectorTests)
ge_stage_runtime_dependencies(ParticleStackInspectorTests)
add_test(NAME ParticleStackInspectorTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ParticleStackInspectorTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ParticleStackInspectorTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# Shipped outdoor scenes must be lit for the stop the Scene View pins. Leaf TU:
# it needs the engine's shared manual-exposure default and its photometric
# conversion, and nothing the editor links.
add_executable(ShippedSceneExposureTests
	ShippedSceneExposureTests.cpp
)
target_include_directories(ShippedSceneExposureTests PRIVATE
	${CMAKE_SOURCE_DIR}/Engine/Tests
)
target_link_libraries(ShippedSceneExposureTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ShippedSceneExposureTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
# The suite reads the shipped scene bytes out of the staged mirror.
if(TARGET StageTestAssets)
	add_dependencies(ShippedSceneExposureTests StageTestAssets)
endif()
ge_set_output_tests(ShippedSceneExposureTests)
ge_stage_runtime_dependencies(ShippedSceneExposureTests)
add_test(NAME ShippedSceneExposureTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ShippedSceneExposureTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ShippedSceneExposureTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)


# Shortcut catalog persistence + capture suppression, hermetic: the tests
# build SettingsStore instances on paths they never Load()/Save(), and the
# tests that read the binding cache point the preferences at a scratch
# directory, so this machine's Preferences.json is never read or written.
# Compiles the real EditorShortcuts.cpp
# (EditorTests links a stub instead — see SettingsPanelStub.cpp).
add_executable(EditorShortcutsTests
	EditorShortcutsTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Shortcuts/EditorShortcuts.cpp
	# The Hierarchy's key map reads the catalog's Hierarchy bindings, and its menu rows and the
	# folder tree's show the keys bound to them.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Hierarchy/HierarchyEntity/HierarchyEntityCommands.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/DirectoryMenuEditItems.cpp
	# The editor's action registration, whose reserved shortcuts the routing rows read.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorInputActions.cpp
	# The size slider's tooltip follows the real catalog's Resize Items binding.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/ItemSizeSlider.cpp
)
target_include_directories(EditorShortcutsTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
)
target_link_libraries(EditorShortcutsTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(EditorShortcutsTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(EditorShortcutsTests)
ge_stage_runtime_dependencies(EditorShortcutsTests)
add_test(NAME EditorShortcutsTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:EditorShortcutsTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorShortcutsTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The per-frame allocation contract of ToolbarDragDrop::Setup. Its own target because it
# counts allocations in a process-wide window, which must not take in the work of
# EditorTests' shared batches.
add_executable(ToolbarDragDropAllocationTests
	ToolbarDragDropAllocationTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ToolbarDragDrop.cpp
	# ToolbarDragDrop persists button order through the editor preference store.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
)
target_include_directories(ToolbarDragDropAllocationTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
)
target_link_libraries(ToolbarDragDropAllocationTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ToolbarDragDropAllocationTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ToolbarDragDropAllocationTests)
ge_stage_runtime_dependencies(ToolbarDragDropAllocationTests)
add_test(NAME ToolbarDragDropAllocationTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ToolbarDragDropAllocationTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ToolbarDragDropAllocationTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The scenes a build ships. Its own target because each test points EngineCore's
# process-wide workspace root at a temporary project.
add_executable(BuildSceneListTests
	BuildSceneListTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/BuildSettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectStartupScene.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneBackupRecovery.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/EditorTags.cpp
)
target_include_directories(BuildSceneListTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Tests
	${CMAKE_SOURCE_DIR}/Engine/Tests
)
target_link_libraries(BuildSceneListTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(BuildSceneListTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(BuildSceneListTests)
ge_stage_runtime_dependencies(BuildSceneListTests)
add_test(NAME BuildSceneListTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:BuildSceneListTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:BuildSceneListTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The render pipelines an export ships: the build-settings resolve, then the collector. Its
# own target because each test points EngineCore's process-wide workspace root at a temporary
# project, which must not land in EditorTests' shared batches.
add_executable(BuildRenderPipelineExportTests
	BuildRenderPipelineExportTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/BuildRenderPipelineSettings.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/BuildSettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectStartupScene.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneBackupRecovery.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/Render/RenderPipelineSettings.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Assets/AssetRelativePath.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
	# The registry's derived cache, registered the way AssetSystemTests registers it.
	${CMAKE_SOURCE_DIR}/Tests/Assets/AssetDbCacheFactoryTestEnv.cpp
)
target_include_directories(BuildRenderPipelineExportTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Tests
)
target_link_libraries(BuildRenderPipelineExportTests PRIVATE
	Engine
	AssetDatabaseSqlite
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(BuildRenderPipelineExportTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(BuildRenderPipelineExportTests)
ge_stage_runtime_dependencies(BuildRenderPipelineExportTests)
add_test(NAME BuildRenderPipelineExportTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:BuildRenderPipelineExportTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:BuildRenderPipelineExportTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The deferred panel-bind latch: OnPostLayout must schedule the bind once, not once per
# layout pass while the .uxml resolves. Its own target because it initializes the engine to
# get an AssetManager and installs a thread-local UI dispatcher for the whole process —
# neither belongs in EditorTests' shared batches.
add_executable(PanelDeferredBindLatchTests
	PanelDeferredBindLatchTests.cpp
	${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/WebPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/GameViewPanel.cpp
	# GameViewPanel publishes its viewport to the view overlay host.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ViewOverlay/ViewOverlayHost.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ViewOverlay/ViewOverlayLayer.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/UIDemoPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/AssetBoundDockPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
	WebPanelLeafStubs.cpp
)
target_include_directories(PanelDeferredBindLatchTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
)
target_link_libraries(PanelDeferredBindLatchTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(PanelDeferredBindLatchTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(PanelDeferredBindLatchTests)
ge_stage_runtime_dependencies(PanelDeferredBindLatchTests)
add_test(NAME PanelDeferredBindLatchTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:PanelDeferredBindLatchTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:PanelDeferredBindLatchTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# One Scene View pane, the SceneViewport control: its live-list lifetime, the slot ids its layout builds,
# the hover actions it sends to its host, the pane bounds, its hover pill beside the pointer, the 2D
# rulers' text, the camera gesture rules every pane shares, and the pane as the drop target under the
# pointer (SceneViewportDropTests, through the debug drop). The controller, the tool context and the
# overlays the pane calls are leaf stubs (SceneViewportLeafStubs.cpp); so is the editor code the drop
# calls (SceneViewportDropLeafStubs.cpp). The layout cases of the pill and the ruler readout read the
# editor sheets from the source tree over a headless device (UIRgTestHarness.h).
add_executable(SceneViewportTests
	SceneViewportTests.cpp
	SceneViewportDropTests.cpp
	SceneViewCameraGestureTests.cpp
	SceneViewHoverPillTests.cpp
	SceneViewRulerLabelsTests.cpp
	SceneViewRulerReadoutLayoutTests.cpp
	SceneViewportLeafStubs.cpp
	SceneViewportDropLeafStubs.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/DebugServer/PerformDropRequest.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewport/SceneViewHoverPill.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/Controls/Widgets/SceneView/SceneViewRulerLabels.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewport/SceneViewport.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewport/SceneViewportDrop.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewport/SceneViewportRegistry.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/SceneViewProjection.cpp
)
target_include_directories(SceneViewportTests PRIVATE
	${CMAKE_SOURCE_DIR}/Engine/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
	${CMAKE_SOURCE_DIR}/Engine/Modules/UI/Tests
)
target_link_libraries(SceneViewportTests PRIVATE
	Engine
	EditorSDK
	SharedHeadlessDeviceTestSupport
	GTest::gtest
	GTest::gtest_main
)
target_compile_definitions(SceneViewportTests PRIVATE
	GE_EDITOR_SOURCE_DIR="${CMAKE_SOURCE_DIR}/Apps/Editor"
	GE_UI_MODULE_SOURCE_DIR="${CMAKE_SOURCE_DIR}/Engine/Modules/UI")
set_target_properties(SceneViewportTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(SceneViewportTests)
ge_stage_runtime_dependencies(SceneViewportTests)
ge_stage_test_asset(SceneViewportTests
	"${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SceneViewport/SceneViewport.uxml"
	"Assets/UI/controls/SceneViewport/SceneViewport.uxml")
add_test(NAME SceneViewportTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:SceneViewportTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:SceneViewportTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The project picker's network jobs on their channels: the community catalog fetch and a
# project acquisition hold no compute worker, and the catalog service's destructor waits for a
# fetch in flight; a zip source's inner-folder extraction; and the startup scene a project opens
# on and is given when created, for every built-in template too, plus real loads of the staged
# template scenes. Its own target because its tests point GE_EDITOR_USER_DATA_ROOT, a variable
# of the whole process, at scratch preferences of their own.
add_executable(ProjectPickerJobTests
	ProjectCatalogServiceTests.cpp
	ProjectAcquisitionTests.cpp
	ProjectStartupSceneTests.cpp
	ShippedTemplateSceneTests.cpp
	NewProjectLocationTests.cpp
	ProjectCatalogTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectCatalogService.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectCatalog.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/NewProjectLocation.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectAcquisition.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/ProjectStartupScene.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Scene/SceneBackupRecovery.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Projects/SubprocessStream.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/ZipArchiveReader.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
)
target_include_directories(ProjectPickerJobTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Engine/Tests
)
target_compile_definitions(ProjectPickerJobTests PRIVATE
	GE_EDITOR_SOURCE_DIR="${CMAKE_SOURCE_DIR}/Apps/Editor")
target_link_libraries(ProjectPickerJobTests PRIVATE
	Engine
	EditorMiniz
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ProjectPickerJobTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ProjectPickerJobTests)
ge_stage_runtime_dependencies(ProjectPickerJobTests)
add_dependencies(ProjectPickerJobTests StageTestAssets)
add_test(NAME ProjectPickerJobTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ProjectPickerJobTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ProjectPickerJobTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The zip reader through the EditorSDK export package modules link: archives on disk and in
# memory, listing, chosen-entry extraction, unsafe entry names and malformed archives (truncated,
# overlapping, oversized and repeated entries). The test writes its archives with its own link
# of the miniz library; the SDK exports none of it.
add_executable(ZipArchiveReaderTests
	ZipArchiveReaderTests.cpp
)
target_include_directories(ZipArchiveReaderTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
)
target_link_libraries(ZipArchiveReaderTests PRIVATE
	Engine
	EditorSDK
	EditorMiniz
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ZipArchiveReaderTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ZipArchiveReaderTests)
ge_stage_runtime_dependencies(ZipArchiveReaderTests)
add_test(NAME ZipArchiveReaderTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ZipArchiveReaderTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ZipArchiveReaderTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# The Polyhaven download manager is constructed before the engine initializes, so it creates
# its transfer channel on first use. Its own target because its test needs a process whose
# engine never initializes, and EditorTests leaves the engine running between suites.
add_executable(PolyhavenDownloadManagerTests
	PolyhavenDownloadManagerTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/Polyhaven/PolyhavenDownloadManager.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/Polyhaven/PolyhavenService.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/DownloadPillOverlay.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AsyncAssetHelpers.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetCreation.cpp
	SceneViewNoticeDialogStub.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/EntityMaterialTextureAssign.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Materials/MaterialFile.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/SpriteEntityFactory.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorComponentInstantiations.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
)
target_include_directories(PolyhavenDownloadManagerTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source
)
target_link_libraries(PolyhavenDownloadManagerTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(PolyhavenDownloadManagerTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(PolyhavenDownloadManagerTests)
ge_stage_runtime_dependencies(PolyhavenDownloadManagerTests)
add_test(NAME PolyhavenDownloadManagerTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:PolyhavenDownloadManagerTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:PolyhavenDownloadManagerTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# A panel destroyed while its asset load is in flight must not be called back. Its own
# target for the same reasons as the latch suite above, plus a held UI-asset parser and an
# editor asset source it mounts on the engine's AssetManager for the whole process.
add_executable(PanelAssetLoadWithdrawalTests
	PanelAssetLoadWithdrawalTests.cpp
	${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/WebPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/AssetBoundDockPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
	WebPanelLeafStubs.cpp
)
target_include_directories(PanelAssetLoadWithdrawalTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Tests
)
target_link_libraries(PanelAssetLoadWithdrawalTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(PanelAssetLoadWithdrawalTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(PanelAssetLoadWithdrawalTests)
ge_stage_runtime_dependencies(PanelAssetLoadWithdrawalTests)
add_test(NAME PanelAssetLoadWithdrawalTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:PanelAssetLoadWithdrawalTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:PanelAssetLoadWithdrawalTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# A layout reconcile leaves the animation panel with no freed element and each replaced control wired
# once. Own target: it starts the engine and mounts an editor asset source. NewTimelineFileTests.cpp
# is here because this target compiles the window's New Timeline writer and its timeline open.
add_executable(AnimationPanelReconcileTests
	AnimationPanelReconcileTests.cpp
	NewTimelineFileTests.cpp
	${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Animation/AnimationWindowPanel.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/Animation/ElementInstanceLedger.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/CurvesGraphView.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/DopeSheetView.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/LaneClipEditorView.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/TimelineBarElement.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/SequencerModelSerialization.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/TimeComposite/TimeCompositeView.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/TimeComposite/TimeCompositeTimelineBridge.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/ConfirmActionModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/RenameLayoutModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/SaveSceneChangesModal.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/AssetCreation.cpp
	SceneViewNoticeDialogStub.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Assets/EntityMaterialTextureAssign.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Materials/MaterialFile.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Shortcuts/EditorShortcuts.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/AssetField.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/EditorSearchBars.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/InspectorSection.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ToolbarDragDrop.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/ContextMenuBackendPolicy.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/UIContextMenu.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules/EditorContextMenu/InterceptableContextMenu.cpp
	AnimationPanelLeafStubs.cpp
)
target_include_directories(AnimationPanelReconcileTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
	${CMAKE_SOURCE_DIR}/Tests
	${CMAKE_SOURCE_DIR}/Engine/Tests
)
target_link_libraries(AnimationPanelReconcileTests PRIVATE
	Engine
	EditorSDK
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(AnimationPanelReconcileTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
if(MSVC)
	target_compile_options(AnimationPanelReconcileTests PRIVATE /bigobj /wd4100)
endif()
ge_set_output_tests(AnimationPanelReconcileTests)
ge_stage_runtime_dependencies(AnimationPanelReconcileTests)
ge_stage_test_asset(AnimationPanelReconcileTests
	"${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/AnimationWindowPanel.uxml"
	"Assets/UI/panels/AnimationWindowPanel.uxml")
ge_stage_test_asset(AnimationPanelReconcileTests
	"${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/AnimationWindowPanel.css"
	"Assets/UI/panels/AnimationWindowPanel.css")
add_test(NAME AnimationPanelReconcileTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:AnimationPanelReconcileTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:AnimationPanelReconcileTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# Real editor UIManager -> viewport -> gameplay UIManager/Button input, without a
# GPU or render tick. Its own process keeps UI dispatch ownership isolated.
add_executable(GameViewPointerDeliveryTests
	GameViewPointerDeliveryTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Panels/GameViewPanel.cpp
	# GameViewPanel publishes its viewport to the view overlay host.
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ViewOverlay/ViewOverlayHost.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UI/ViewOverlay/ViewOverlayLayer.cpp
)
target_include_directories(GameViewPointerDeliveryTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
)
target_link_libraries(GameViewPointerDeliveryTests PRIVATE GTest::gtest GTest::gtest_main Engine)
set_target_properties(GameViewPointerDeliveryTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(GameViewPointerDeliveryTests)
ge_stage_runtime_dependencies(GameViewPointerDeliveryTests)
add_test(NAME GameViewPointerDeliveryTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:GameViewPointerDeliveryTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:GameViewPointerDeliveryTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# Actual controller input uses the last presented extent and world scope without
# creating a GPU device; camera readback uses a headless device in a separate fixture.
# The movie capture's recording status and the record route run without a device.
add_executable(GameViewControllerInputTests
	GameViewControllerInputTests.cpp
	GameViewMovieCaptureTests.cpp
	GameViewRecordRouteTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/GameView/GameViewController.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/GameView/GameViewMovieCapture.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/ProjectUIScaleBinding.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/UIScaleProjectSettingsWriter.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Settings/SettingsStore.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/EditorPaths.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/ViewPresentationSnapshot.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/ViewSnapshotTexture.cpp
)
target_include_directories(GameViewControllerInputTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Engine/Tests
)
target_link_libraries(GameViewControllerInputTests PRIVATE GTest::gtest GTest::gtest_main Engine)
set_target_properties(GameViewControllerInputTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(GameViewControllerInputTests)
ge_stage_runtime_dependencies(GameViewControllerInputTests)
add_test(NAME GameViewControllerInputTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:GameViewControllerInputTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:GameViewControllerInputTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# Device-scoped texture cache for the editor's cross-frame snapshots, and the
# ViewPresentationSnapshot wrapper its consumers read through. Its own target
# for the same reason as HierarchyEnableStateTests, plus one of its own: the
# rebuild cases inject a device loss, which must not run inside EditorTests'
# shared-process batches.
add_executable(ViewSnapshotTextureTests
	ViewSnapshotTextureTests.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/ViewSnapshotTexture.cpp
	${CMAKE_SOURCE_DIR}/Apps/Editor/Source/SceneView/ViewPresentationSnapshot.cpp
)
target_include_directories(ViewSnapshotTextureTests PRIVATE
	${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	${CMAKE_SOURCE_DIR}/Engine/Tests
)
target_link_libraries(ViewSnapshotTextureTests PRIVATE
	Engine
	GTest::gtest
	GTest::gtest_main
)
set_target_properties(ViewSnapshotTextureTests PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ViewSnapshotTextureTests)
ge_stage_runtime_dependencies(ViewSnapshotTextureTests)
add_test(NAME ViewSnapshotTextureTests
	COMMAND "${CMAKE_COMMAND}"
		-DTEST_EXE=$<TARGET_FILE:ViewSnapshotTextureTests>
		-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:ViewSnapshotTextureTests>
		-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
)

# Child fixture for RunProcessCapturedTests and VCSCommandExecutorTests: what a
# shell-free spawn delivers can only be read from the child's argv, so the test
# needs a program that reports it.
# Staged beside EditorTests, which resolves it from its own executable directory.
add_executable(ArgvEcho ArgvEcho.cpp)
set_target_properties(ArgvEcho PROPERTIES
	FOLDER "Tests"
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ArgvEcho)
add_dependencies(EditorTests ArgvEcho)

# Child fixture for VCSCommandExecutorTests' environment tests: prints the
# variables it was given. Staged beside EditorTests like ArgvEcho.
add_executable(EnvEcho EnvEcho.cpp)
set_target_properties(EnvEcho PROPERTIES
	FOLDER "Tests"
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(EnvEcho)
add_dependencies(EditorTests EnvEcho)

# Child fixture for the argv CancellableShellProcess::Run tests: writes known
# shapes to stdout, stderr and from stdin. Staged beside EditorTests like ArgvEcho.
add_executable(ProcessStreamProbe ProcessStreamProbe.cpp)
set_target_properties(ProcessStreamProbe PROPERTIES
	FOLDER "Tests"
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED ON
	VCPKG_APPLOCAL_DEPS OFF
)
ge_set_output_tests(ProcessStreamProbe)
add_dependencies(EditorTests ProcessStreamProbe)
# Child fixture for the Platform::LaunchDetached tests: a program of the windows subsystem, so a detached start
# opens no window. It writes its arguments into a mark file beside itself. Staged beside EditorTests like ArgvEcho.
if(WIN32)
	add_executable(DetachedStartProbe WIN32 DetachedStartProbe.cpp)
	set_target_properties(DetachedStartProbe PROPERTIES
		FOLDER "Tests"
		CXX_STANDARD 20
		CXX_STANDARD_REQUIRED ON
		VCPKG_APPLOCAL_DEPS OFF
	)
	ge_set_output_tests(DetachedStartProbe)
	add_dependencies(EditorTests DetachedStartProbe)
endif()

# The library MainThreadHangWatchdogTests loads to stall its thread inside the loader.
# Staged beside EditorTests like ArgvEcho.
if(WIN32)
	add_library(HangWatchdogLoaderProbe SHARED HangWatchdogLoaderProbe.cpp)
	set_target_properties(HangWatchdogLoaderProbe PROPERTIES
		FOLDER "Tests"
		CXX_STANDARD 20
		CXX_STANDARD_REQUIRED ON
		VCPKG_APPLOCAL_DEPS OFF
	)
	ge_set_output_tests(HangWatchdogLoaderProbe)
	add_dependencies(EditorTests HangWatchdogLoaderProbe)
endif()

# Stop vcpkg's applocal.ps1 from copying DLLs: ge_stage_runtime_dependencies stages them.
set_target_properties(EditorTests PROPERTIES VCPKG_APPLOCAL_DEPS OFF)

# Link required libraries:
# - Engine for ECS/World/Engine::GetInstance, AssetRuntime, and the UI module
#   (UI is an OBJECT module spliced into Engine.dll — linking it here as well
#   would give the exe a second copy of its file-scope state, issue #356, same
#   disease as #340; symbols resolve through Engine's export table).
# - EditorSDK carries the editor extension registries (InspectorRegistry,
#   EditorPluginRegistry, component traits, pick providers) the compiled-in
#   editor sources dispatch through. Link it — NEVER compile its sources into
#   this exe, which would clone the registry singletons (issue #356 disease).
# - GTest for the test framework
# - LoreJsonEvents lives in the lore-vcs package module (the editor core
#   carries no provider code); LoreJsonEventsTests pins the `lore --json` wire
#   shapes the provider reads (status, revision header, history) by compiling
#   the package TU directly. Pure functions over nlohmann, no state.
# - GitIntegration and GitCommandExecutor live in the git-vcs package module;
#   GitUnbornHeadTests runs their status poll against a scratch repository
#   with the git executable, so both TUs compile in the same way.
target_sources(EditorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Packages/lore-vcs/Editor/LoreJsonEvents.cpp
	${CMAKE_SOURCE_DIR}/Packages/git-vcs/Editor/GitIntegration.cpp
	${CMAKE_SOURCE_DIR}/Packages/git-vcs/Editor/GitCommandExecutor.cpp)
target_include_directories(EditorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Packages/lore-vcs/Editor
	${CMAKE_SOURCE_DIR}/Packages/git-vcs/Editor
	${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source)
# The mark-up glow's rim term (Shaders/Includes/markup_glow_rim.glsl) is EXTRACTED and compiled
# as C++ through the shared GLSL shim, so MarkupSceneViewTests run the shipped term rather than a
# copy of it. A missing or reordered marker fails the build.
set(MARKUP_GLOW_RIM_GLSL ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/markup_glow_rim.glsl)
set(MARKUP_GLOW_SHIM_DIR ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Tests)
set(MARKUP_GLOW_RIM_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/MarkupGlowRimExtracted.h)
add_custom_command(
	OUTPUT ${MARKUP_GLOW_RIM_HEADER}
	COMMAND ${CMAKE_COMMAND} -DSRC=${MARKUP_GLOW_RIM_GLSL}
	                         -DOUT=${MARKUP_GLOW_RIM_HEADER}
	                         "-DBEGIN_MARKER=// GE_SHARED_MARKUP_GLOW_RIM_BEGIN"
	                         "-DEND_MARKER=// GE_SHARED_MARKUP_GLOW_RIM_END"
	                         -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
	DEPENDS ${MARKUP_GLOW_RIM_GLSL} ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
	COMMENT "Extracting the mark-up glow's rim from markup_glow_rim.glsl"
	VERBATIM)
target_sources(EditorTests PRIVATE ${MARKUP_GLOW_RIM_HEADER})
target_include_directories(EditorTests PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated ${MARKUP_GLOW_SHIM_DIR})
# Shuts the engine down before main returns: fixtures here initialize it and
# never do, so the process would otherwise exit with job workers still running.
target_sources(EditorTests PRIVATE
	${CMAKE_SOURCE_DIR}/Tests/EngineShutdownEnvironment.cpp)
target_link_libraries(EditorTests
    PRIVATE
	    Engine
	    EditorSDK
	    SharedHeadlessDeviceTestSupport
	    PlatformTestSupport
    GTest::gtest
    GTest::gtest_main
)

# DebugServerPortExclusivityTests talks to the socket stack directly (the debug
# server's own Winsock use lives behind Engine's PRIVATE link).
if(WIN32)
    target_link_libraries(EditorTests PRIVATE ws2_32)
endif()

# EditorTests does not link GameEngine.Native by default: the GE_* hot-reload entry
# points then resolve to the no-op dispatcher that Engine.dll exports
# (Engine/Source/HotReloadNativeStubs.cpp).
option(EDITOR_TESTS_LINK_NATIVE_ABI "Link GameEngine.Native into EditorTests" OFF)
if(EDITOR_TESTS_LINK_NATIVE_ABI AND TARGET GameEngine.Native)
    target_link_libraries(EditorTests PRIVATE GameEngine.Native)
endif()

# Include directories and properties guarded by target existence
if(TARGET EditorTests)
	target_include_directories(EditorTests
	    PRIVATE
	    ${CMAKE_SOURCE_DIR}/Engine/Source
	    ${CMAKE_SOURCE_DIR}/Apps/Editor/Source
	    ${CMAKE_SOURCE_DIR}/Apps/Editor/Include
	    ${CMAKE_SOURCE_DIR}/Apps/Editor/Modules
	    # StagedTestPaths.h, the log captures and PendingBvhGrid.h, shared with the engine tests.
	    ${CMAKE_SOURCE_DIR}/Engine/Tests
	    # UIRgTestHarness.h: headless device for a real UIManager.
	    ${CMAKE_SOURCE_DIR}/Engine/Modules/UI/Tests
	    # SplineGroundAuthorityTestWorld.h, the test world the undo cases share with SplineRecipesTests.
	    ${CMAKE_SOURCE_DIR}/Engine/Modules/SplineRecipes/Tests
	    # TestTempDir.h + WatchedFileEvents.h, shared across the test trees.
	    ${CMAKE_SOURCE_DIR}/Tests
	    ${CMAKE_SOURCE_DIR}/dependencies/vcpkg/installed/x64-windows/include
	)

	# Set target properties
	set_target_properties(EditorTests PROPERTIES
	    CXX_STANDARD 20
	    CXX_STANDARD_REQUIRED ON
	)

	# PanelDefaultTabIconTests scans the editor sources it locks (the panel
	# headers, layout.uxml and the dock-config factory) to prove every panel type
	# carries a tab-icon default. Source-level invariant, so it reads the source
	# tree rather than the staged output.
	# TerrainLayerTests locks the editor's mirror of the engine's untextured layer palette
	# against the engine source that owns it (file-local, so nothing links the two).
	# The layout tests read the UI module's control sheets from its source tree.
	target_compile_definitions(EditorTests PRIVATE
	    GE_EDITOR_SOURCE_DIR="${CMAKE_SOURCE_DIR}/Apps/Editor"
	    GE_UI_MODULE_SOURCE_DIR="${CMAKE_SOURCE_DIR}/Engine/Modules/UI"
	    GE_REPO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

	# Output layout: bin/<Config>/Tests
	ge_set_output_tests(EditorTests)
	ge_stage_runtime_dependencies(EditorTests)
	# The suite reads fixtures out of the staged repo mirrors under the build root.
	if(TARGET StageTestAssets)
		add_dependencies(EditorTests StageTestAssets)
	endif()
	# The mark-up glow tests read the compiled shader packages from the build root.
	if(TARGET CompileShaderPkgs)
		add_dependencies(EditorTests CompileShaderPkgs)
	endif()

	# GraphPortedNode resolves its inner template through the editor
	# install-assets root, which for a test executable — never an app bundle —
	# is <exe>/Assets on every platform. Stage the .uxml there so the graph node
	# tests exercise the template body rather than the C++ fallback. Nothing may
	# be staged at bin/<Config>/Resources: a directory beside the shared Tests
	# tree is not part of any executable's layout.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/Graph/graph-ported-node.uxml"
	    "Assets/UI/Graph/graph-ported-node.uxml")

	# Layout measurements must use the shipped faces, not platform fallback metrics.
	foreach(_face IN ITEMS Roboto-Regular.ttf Roboto-Medium.ttf Roboto-Bold.ttf)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/Fonts/${_face}"
	        "Assets/Fonts/${_face}")
	endforeach()

	# InspectorNotice builds its plate, text and action from its layout, read
	# from the same install-assets root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/InspectorNotice/InspectorNotice.uxml"
	    "Assets/UI/controls/InspectorNotice/InspectorNotice.uxml")

	# The model inspector's impostor list builds its list, rows and status view from their layouts.
	foreach(_layout FarFormList/FarFormList FarFormList/FarFormRow FarFormStatusView/FarFormStatusView)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/inspectors/${_layout}.uxml"
	        "Assets/UI/inspectors/${_layout}.uxml")
	endforeach()

	# EditorBuildStatus builds its two labels from its layout, read from the same install-assets root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/EditorBuildStatus/EditorBuildStatus.uxml"
	    "Assets/UI/controls/EditorBuildStatus/EditorBuildStatus.uxml")
	# ExportRequirementsSection finds its rows container in its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/BuildPanel/ExportRequirementsSection.uxml"
	    "Assets/UI/controls/BuildPanel/ExportRequirementsSection.uxml")
	# EditorVersion.cpp reads the build commit.
	add_dependencies(EditorTests BuildCommit)
	target_include_directories(EditorTests PRIVATE "${GE_BUILD_COMMIT_INCLUDE_DIR}")

	# CreatePrefabDialog builds its fields from its layout, read from the same install-assets root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/CreatePrefabDialog/CreatePrefabDialog.uxml"
	    "Assets/UI/controls/CreatePrefabDialog/CreatePrefabDialog.uxml")

	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/UndoHistory/UndoHistory.uxml"
	    "Assets/UI/controls/UndoHistory/UndoHistory.uxml")
	foreach(_layout HistoryRevision HistoryLane HistoryLaneEmpty HistoryNotice)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/UndoHistory/${_layout}.uxml"
	        "Assets/UI/controls/UndoHistory/${_layout}.uxml")
	endforeach()

	# StagingViewport binds its image from its layout, read from the same install-assets root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/StagingViewport/StagingViewport.uxml"
	    "Assets/UI/controls/StagingViewport/StagingViewport.uxml")

	# PrefabBar builds its two lines from its layout, read from the same install-assets root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/PrefabBar/PrefabBar.uxml"
	    "Assets/UI/controls/PrefabBar/PrefabBar.uxml")
	# The Overrides list builds its frame, groups and rows from these layouts.
	foreach(_layout PrefabOverridesList PrefabOverrideGroup PrefabOverrideRow)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/PrefabOverridesList/${_layout}.uxml"
	        "Assets/UI/controls/PrefabOverridesList/${_layout}.uxml")
	endforeach()
	# The reference fields build their parts from this layout.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/ReferenceField/ReferenceField.uxml"
	    "Assets/UI/controls/ReferenceField/ReferenceField.uxml")

	# The editor's modals build their trees from their layouts, read from the same root; LoadControlLayoutTests
	# reads them.
	foreach(_modal IN ITEMS SaveSceneChangesModal RestoreSceneBackupModal ConfirmActionModal RenameLayoutModal
	        DownloadInProgressModal PlayModeEntryModal CameraCustomAspectModal PlayModeChangeReviewModal
	        SaveSceneAsModal AddTagModal VideoPlayerModal VcsCommitDialog)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/${_modal}/${_modal}.uxml"
	        "Assets/UI/controls/${_modal}/${_modal}.uxml")
	endforeach()

	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/AddTagModal/AddTagModalList.uxml"
	    "Assets/UI/controls/AddTagModal/AddTagModalList.uxml")
	foreach(_layout IN ITEMS ProjectPickerNewProjectView ProjectPickerNewProjectGrid ProjectPickerImportView
	                        ProjectPickerNewProjectActions ProjectPickerImportActions ProjectCard
	                        RecentProjectNewCard RecentProjectOpenCard ProjectPickerRecentGrid)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/ProjectPicker/${_layout}.uxml"
	        "Assets/UI/controls/ProjectPicker/${_layout}.uxml")
	endforeach()

	# TerrainBrushBarTests build the Terrain Brush's bar from its layout.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/TerrainBrushBar/TerrainBrushBar.uxml"
	    "Assets/UI/controls/TerrainBrushBar/TerrainBrushBar.uxml")

	# The rows that AddTagModal, PlayModeChangeReviewModal and SaveSceneAsModal build per item.
	foreach(_row IN ITEMS AddTagModal/AddTagModalTagRow PlayModeChangeReviewModal/PlayModeChangeReviewRow
	        SaveSceneAsModal/SaveSceneAsFolderRow)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/${_row}.uxml"
	        "Assets/UI/controls/${_row}.uxml")
	endforeach()

	# LoadControlLayoutTests reads the Log panel and the folder bake status layouts from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/LogPanel/LogPanel.uxml"
	    "Assets/UI/panels/LogPanel/LogPanel.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/thumbnails/FolderBakeStatus/FolderBakeStatus.uxml"
	    "Assets/UI/thumbnails/FolderBakeStatus/FolderBakeStatus.uxml")
	# DefaultDockLayoutTests parses the editor's shipped default layout.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/layout.uxml"
	    "Assets/UI/layout.uxml")
	# ScribePanelTests binds the Scribe panel to its shipped layout.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/Scribe/ScribePanel.uxml"
	    "Assets/UI/panels/Scribe/ScribePanel.uxml")
	# MarkupsPanelLayoutTests binds the Mark-ups panel to its shipped layout.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/MarkupsPanel.uxml"
	    "Assets/UI/panels/MarkupsPanel.uxml")
	# TerrainPanelTests binds the Terrain panel to its shipped layout and style.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/TerrainPanel/TerrainPanel.uxml"
	    "Assets/UI/panels/TerrainPanel/TerrainPanel.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/TerrainPanel/TerrainPanel.css"
	    "Assets/UI/panels/TerrainPanel/TerrainPanel.css")
	# The panel's rows load their own layout and style from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/TerrainPanel/TerrainModifierRow.uxml"
	    "Assets/UI/panels/TerrainPanel/TerrainModifierRow.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/TerrainPanel/TerrainModifierRow.css"
	    "Assets/UI/panels/TerrainPanel/TerrainModifierRow.css")
	# The Scribe panel's Range row is a FloatRangeField, built from its layout under the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/FloatRangeField/FloatRangeField.uxml"
	    "Assets/UI/controls/FloatRangeField/FloatRangeField.uxml")

	# PictureChoiceField builds its tiles from its layout, read from the same install-assets root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/PictureChoiceField/PictureChoiceField.uxml"
	    "Assets/UI/controls/PictureChoiceField/PictureChoiceField.uxml")
	# SetupStepList builds its head and each step's row from its layouts, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SetupStepList/SetupStepList.uxml"
	    "Assets/UI/controls/SetupStepList/SetupStepList.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SetupStepList/SetupStepRow.uxml"
	    "Assets/UI/controls/SetupStepList/SetupStepRow.uxml")

	# ListItemActions builds its three buttons from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/ListItemActions/ListItemActions.uxml"
	    "Assets/UI/controls/ListItemActions/ListItemActions.uxml")

	# SeedField builds its field and its dice button from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SeedField/SeedField.uxml"
	    "Assets/UI/controls/SeedField/SeedField.uxml")

	# EntityMemberList builds the region's member list and each row from its layouts, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/EntityMemberList/EntityMemberList.uxml"
	    "Assets/UI/controls/EntityMemberList/EntityMemberList.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/EntityMemberList/EntityMemberRow.uxml"
	    "Assets/UI/controls/EntityMemberList/EntityMemberRow.uxml")

	# SplineJunctionList builds the paving's junction list and each row from its layouts.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SplineJunctionList/SplineJunctionList.uxml"
	    "Assets/UI/controls/SplineJunctionList/SplineJunctionList.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SplineJunctionList/SplineJunctionRow.uxml"
	    "Assets/UI/controls/SplineJunctionList/SplineJunctionRow.uxml")

	# SplineFencePartRow builds each fence part row from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/inspectors/SplineFencePartRow/SplineFencePartRow.uxml"
	    "Assets/UI/inspectors/SplineFencePartRow/SplineFencePartRow.uxml")

	# The spline recipe preview strips build their plate from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/inspectors/SplineRecipePreview/SplineFencePreview.uxml"
	    "Assets/UI/inspectors/SplineRecipePreview/SplineFencePreview.uxml")
	# SplineFenceOverrideRow builds each span override row from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/inspectors/SplineFenceOverrideRow/SplineFenceOverrideRow.uxml"
	    "Assets/UI/inspectors/SplineFenceOverrideRow/SplineFenceOverrideRow.uxml")
	# The Inspector's header row ends with the badge and the history arrows from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/inspectors/EntityHeader/EntityHeader.uxml"
	    "Assets/UI/inspectors/EntityHeader/EntityHeader.uxml")

	# TransientNotice builds its plate and text from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/TransientNotice/TransientNotice.uxml"
	    "Assets/UI/controls/TransientNotice/TransientNotice.uxml")

	# The Hierarchy's bottom bar builds its rows glyph from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/HierarchyNavigationBar/HierarchyNavigationBar.uxml"
	    "Assets/UI/panels/HierarchyNavigationBar/HierarchyNavigationBar.uxml")

	# ShipRuleRow builds its dropdown, caption and Clear rule rows from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/inspectors/ShipRuleRow/ShipRuleRow.uxml"
	    "Assets/UI/inspectors/ShipRuleRow/ShipRuleRow.uxml")

	# The Script Packages page builds its list and each package row from their layouts, read from the same root.
	foreach(_layout IN ITEMS ScriptPackagesList ScriptPackageRow)
	    ge_stage_test_asset(EditorTests
	        "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/ScriptPackagesList/${_layout}.uxml"
	        "Assets/UI/controls/ScriptPackagesList/${_layout}.uxml")
	endforeach()

	# LoadControlLayoutTests reads the settings group break layout from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SettingsSectionBreak/SettingsSectionBreak.uxml"
	    "Assets/UI/controls/SettingsSectionBreak/SettingsSectionBreak.uxml")

	# The Log list builds each row from its layout, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/LogPanel/LogRow.uxml"
	    "Assets/UI/panels/LogPanel/LogRow.uxml")

	# The Log panel's Channels list builds itself and each channel row from its layouts, read from the same root.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/LogPanel/LogChannelPopover.uxml"
	    "Assets/UI/panels/LogPanel/LogChannelPopover.uxml")
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/panels/LogPanel/LogChannelRow.uxml"
	    "Assets/UI/panels/LogPanel/LogChannelRow.uxml")

	# The shipped animation-graph sample, read from the same exe-anchored asset
	# root the editor loads it from.
	ge_stage_test_asset(EditorTests
	    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/Graphs/LocomotionSample.animgraph"
	    "Assets/Graphs/LocomotionSample.animgraph")

	# EditorTests compiles the editor's GraphNodeRegistry, whose material palette
	# comes from reflecting the engine shader-graph node library off disk.
	ge_stage_shader_graph_nodes(EditorTests)

	# The whole suite is one CTest test, with no build-time test discovery:
	# gtest_discover_tests would run the test binary during the build.
	add_test(NAME EditorTests
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	# Focused aliases to make it easy to run a specific suite via CTest:
	#   ctest -R EditorTests.PlayModeChangeReview -C <Config>
	add_test(NAME EditorTests.PlayModeChangeReview
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=PlayModeChangeReviewTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.SceneViewFraming
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=SceneViewFramingTests.*:SceneViewPerspectiveFraming.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.SceneViewTransformTool
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=SceneViewTransformToolTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.UndoRedoService
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=UndoRedoServiceTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.SkeletonRuntimeUndo
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=SkeletonRuntimeUndoTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.InspectorSimulationRefresh
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=InspectorSimulationRefreshTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.MeshBvhDiskFormat
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=MeshBvhDiskFormatTest.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.SceneBackupRecovery
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=SceneBackupRecoveryTests.*:SceneBackupZonePayloadFlushTests.*:PlanetHeightLayerSaveTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.SaveBlockedDuringPlay
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=SaveBlockedDuringPlayTests.*:SaveBlockedDuringPlayWiring.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.SettingsStore
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=SettingsStoreTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	# Spline recipe geometry the editor still holds: the fence layout solver, the
	# placement and fence recipe contracts and the span override remap. The builders'
	# suites are SplineRecipesTests.
	add_test(NAME EditorTests.SplineRecipes
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=FenceLayout.*:FenceSpanOverrideRemap.*:SplinePointEdits.*:SplineFenceRecipe.*:SplinePlacementRecipe.*:SplinePoolSelection.*:TileLayout.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	add_test(NAME EditorTests.CancellableShellProcess
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=CancellableShellProcessTests.*:RunProcessCapturedTests.*
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	# The stall report test runs alone in its own process. In EditorTests whole an
	# earlier watchdog test does the first DbgHelp start, so a slow first start does not show.
	add_test(NAME EditorTests.MainThreadHangWatchdogFirstStall
	  COMMAND "${CMAKE_COMMAND}"
	    -DTEST_EXE=$<TARGET_FILE:EditorTests>
	    -DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorTests>
	    -DTEST_ARGS=--gtest_filter=MainThreadHangWatchdogTest.StallReportNamesWhatEachJobSystemThreadRuns
	    -P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)

	# Copy required DLLs for Editor tests
	if(WIN32)
	    # Copy Engine DLLs
	    add_custom_command(TARGET EditorTests POST_BUILD
	        COMMAND ${CMAKE_COMMAND} -E copy_if_different
	        $<TARGET_FILE:Engine>
	        $<TARGET_FILE_DIR:EditorTests>
	    )
	endif()
endif()

# Exercise the real Editor entry point against the shared embedded-source resolver.
add_executable(EditorEmbeddedAnimationTests
    ${CMAKE_SOURCE_DIR}/Engine/Tests/EmbeddedAnimationPersistenceTests.cpp
    ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/ModelAnimationPlayMode.cpp
    ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/PlayMode/AnimationPlayModeHelpers.cpp
    ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Inspectors/AnimationPreviewManager.cpp)
target_link_libraries(EditorEmbeddedAnimationTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(EditorEmbeddedAnimationTests PRIVATE ${CMAKE_SOURCE_DIR}/Apps/Editor/Include)
target_compile_definitions(EditorEmbeddedAnimationTests PRIVATE EMBEDDED_ANIMATION_EDITOR_TESTS=1)
set_target_properties(EditorEmbeddedAnimationTests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON FOLDER "Editor/Tests")
ge_set_output_tests(EditorEmbeddedAnimationTests)
ge_stage_runtime_dependencies(EditorEmbeddedAnimationTests)
add_test(NAME EditorEmbeddedAnimationTests COMMAND $<TARGET_FILE:EditorEmbeddedAnimationTests>)

# A process that leaves with the engine initialized while its startup scan runs
# faults inside a job worker. Its own target: the executable's exit code is the
# result, and the widened exit window in the file must not touch other tests.
# ELF and Mach-O only: the exit-window guard uses usleep, and the race is only
# verified there.
if(NOT WIN32)
	add_executable(EngineExitDuringScanTests
		EngineExitDuringScanTests.cpp
		${CMAKE_SOURCE_DIR}/Tests/EngineShutdownEnvironment.cpp
	)
	target_include_directories(EngineExitDuringScanTests PRIVATE
		${CMAKE_SOURCE_DIR}/Tests
	)
	target_link_libraries(EngineExitDuringScanTests PRIVATE
		Engine
		GTest::gtest
		GTest::gtest_main
	)
	set_target_properties(EngineExitDuringScanTests PROPERTIES
		CXX_STANDARD 20
		CXX_STANDARD_REQUIRED ON
		VCPKG_APPLOCAL_DEPS OFF
	)
	ge_set_output_tests(EngineExitDuringScanTests)
	ge_stage_runtime_dependencies(EngineExitDuringScanTests)
	add_test(NAME EngineExitDuringScanTests
		COMMAND "${CMAKE_COMMAND}"
			-DTEST_EXE=$<TARGET_FILE:EngineExitDuringScanTests>
			-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EngineExitDuringScanTests>
			-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)
endif()

# Opening a project in the real editor writes no engine content into it (#2510).
# Each case launches the built editor, so it needs a display and a GPU device;
# it builds the editor first, and reads the engine's ForwardPlus from the
# Assets/ mirror StageTestAssets stages into the build root.
if(TARGET Editor)
	add_executable(EditorProjectOpenTests
		EditorProjectOpenTests.cpp
	)
	target_include_directories(EditorProjectOpenTests PRIVATE
		${CMAKE_SOURCE_DIR}/Tests
		# StagedTestPaths.h — exe-anchored resolution of the staged Assets/ root.
		${CMAKE_SOURCE_DIR}/Engine/Tests
	)
	target_link_libraries(EditorProjectOpenTests PRIVATE
		Engine
		GTest::gtest
		GTest::gtest_main
	)
	target_compile_definitions(EditorProjectOpenTests PRIVATE
		GE_TEST_EDITOR_EXE="$<TARGET_FILE:Editor>"
	)
	if(WIN32)
		target_link_libraries(EditorProjectOpenTests PRIVATE ws2_32)
	endif()
	set_target_properties(EditorProjectOpenTests PROPERTIES
		CXX_STANDARD 20
		CXX_STANDARD_REQUIRED ON
		VCPKG_APPLOCAL_DEPS OFF
		FOLDER "Editor/Tests"
	)
	add_dependencies(EditorProjectOpenTests Editor)
	if(TARGET StageTestAssets)
		add_dependencies(EditorProjectOpenTests StageTestAssets)
	endif()
	ge_set_output_tests(EditorProjectOpenTests)
	ge_stage_runtime_dependencies(EditorProjectOpenTests)
	add_test(NAME EditorProjectOpenTests
		COMMAND "${CMAKE_COMMAND}"
			-DTEST_EXE=$<TARGET_FILE:EditorProjectOpenTests>
			-DTEST_WORKING_DIR=$<TARGET_FILE_DIR:EditorProjectOpenTests>
			-P "${CMAKE_SOURCE_DIR}/cmake/RunTestExecutable.cmake"
	)
	set_tests_properties(EditorProjectOpenTests PROPERTIES LABELS "Editor" TIMEOUT 1900)
endif()
