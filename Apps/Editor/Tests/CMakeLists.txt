# Editor-side unit tests. Compiles the units under test directly rather than
# linking Editor.exe, so a test run costs one small object plus Engine.dll.

find_package(GTest QUIET)
if(NOT GTest_FOUND)
    message(STATUS "GTest not found, skipping Editor tests")
    return()
endif()

add_executable(EditorDeviceLossTests
    DeviceLossSurfacerTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/DeviceLossSurfacer.cpp
)

target_include_directories(EditorDeviceLossTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
)

target_link_libraries(EditorDeviceLossTests
    PRIVATE
        Engine
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorDeviceLossTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorDeviceLossTests)
ge_stage_runtime_dependencies(EditorDeviceLossTests)

add_test(NAME EditorDeviceLossTests COMMAND EditorDeviceLossTests)

# The startup shader preload's channel job, queued from its load's callback.
add_executable(EditorChannelJobAfterLoadTests
    ChannelJobAfterLoadTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Startup/ChannelJobAfterLoad.cpp
)
target_include_directories(EditorChannelJobAfterLoadTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../Source)
target_link_libraries(EditorChannelJobAfterLoadTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_compile_features(EditorChannelJobAfterLoadTests PRIVATE cxx_std_20)
ge_set_output_tests(EditorChannelJobAfterLoadTests)
ge_stage_runtime_dependencies(EditorChannelJobAfterLoadTests)

add_test(NAME EditorChannelJobAfterLoadTests COMMAND EditorChannelJobAfterLoadTests)

# The Unity import window and its phases on its job channel, compiled from the package tree.
add_executable(UnityImportJobsTests
    ${CMAKE_SOURCE_DIR}/Packages/unity-import/Tests/UnityImportJobsTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/unity-import/Tests/UnityImportModalTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/unity-import/Editor/UnityImportJobs.cpp
    ${CMAKE_SOURCE_DIR}/Packages/unity-import/Editor/UnityImportModal.cpp
)
target_include_directories(UnityImportJobsTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Packages/unity-import/Editor
    ${CMAKE_CURRENT_SOURCE_DIR}/../Include
)
target_link_libraries(UnityImportJobsTests PRIVATE Engine EditorSDK GTest::gtest GTest::gtest_main)
target_compile_features(UnityImportJobsTests PRIVATE cxx_std_20)
ge_set_output_tests(UnityImportJobsTests)
ge_stage_runtime_dependencies(UnityImportJobsTests)

add_test(NAME UnityImportJobsTests COMMAND UnityImportJobsTests)

add_executable(EditorCaptureOutputDirectoryTests
    CaptureOutputDirectoryTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Editor/CaptureOutputDirectory.cpp
)

target_include_directories(EditorCaptureOutputDirectoryTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
        ${CMAKE_CURRENT_SOURCE_DIR}/../Source
)

target_link_libraries(EditorCaptureOutputDirectoryTests
    PRIVATE
        Engine
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorCaptureOutputDirectoryTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorCaptureOutputDirectoryTests)
ge_stage_runtime_dependencies(EditorCaptureOutputDirectoryTests)

add_test(NAME EditorCaptureOutputDirectoryTests COMMAND EditorCaptureOutputDirectoryTests)

add_executable(EditorScreenshotCaptureWaitTests
    ScreenshotCaptureWaitTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/DebugServer/ScreenshotCaptureWait.cpp
)

target_include_directories(EditorScreenshotCaptureWaitTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
        ${CMAKE_CURRENT_SOURCE_DIR}/../Source
)

target_link_libraries(EditorScreenshotCaptureWaitTests
    PRIVATE
        Engine
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorScreenshotCaptureWaitTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorScreenshotCaptureWaitTests)
ge_stage_runtime_dependencies(EditorScreenshotCaptureWaitTests)

add_test(NAME EditorScreenshotCaptureWaitTests COMMAND EditorScreenshotCaptureWaitTests)

add_executable(EditorFrameSequenceRecordingTests
    FrameSequenceRecordingTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/DebugServer/Capture/FrameSequence/FrameSequenceRecording.cpp
)

target_include_directories(EditorFrameSequenceRecordingTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
        ${CMAKE_CURRENT_SOURCE_DIR}/../Source
)

target_link_libraries(EditorFrameSequenceRecordingTests
    PRIVATE
        Engine
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorFrameSequenceRecordingTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorFrameSequenceRecordingTests)
ge_stage_runtime_dependencies(EditorFrameSequenceRecordingTests)

add_test(NAME EditorFrameSequenceRecordingTests COMMAND EditorFrameSequenceRecordingTests)

add_executable(EditorThumbnailTests
    TextureThumbnailHandlerTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/TextureThumbnailHandler.cpp
)

target_include_directories(EditorThumbnailTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
        ${CMAKE_SOURCE_DIR}/Engine/Tests
        ${CMAKE_SOURCE_DIR}/Tests
)

target_link_libraries(EditorThumbnailTests
    PRIVATE
        Engine
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorThumbnailTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorThumbnailTests)
ge_stage_runtime_dependencies(EditorThumbnailTests)

add_test(NAME EditorThumbnailTests COMMAND EditorThumbnailTests)

# ShowThumbnail and ShowImage, the editor's thumbnail on an element, over a fake thumbnail provider.
add_executable(EditorElementThumbnailsTests
    ElementThumbnailsTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Editor/Assets/ElementThumbnails.cpp
)

target_include_directories(EditorElementThumbnailsTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
        ${CMAKE_CURRENT_SOURCE_DIR}/../Source
)

target_link_libraries(EditorElementThumbnailsTests
    PRIVATE
        Engine
        EditorSDK
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorElementThumbnailsTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorElementThumbnailsTests)
ge_stage_runtime_dependencies(EditorElementThumbnailsTests)

add_test(NAME EditorElementThumbnailsTests COMMAND EditorElementThumbnailsTests)

# Global search palette: lexical searches and the code index run as JobSystem jobs.
add_executable(EditorUniversalSearchTests
    UniversalSearchProviderTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/UI/UniversalSearchProvider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Assets/AssetSearch/AssetSearchProvider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Assets/AssetSearch/AssetSearchRows.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Assets/AssetSearch/AssetSearchCounts.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Assets/AssetSearch/AssetListingJob.cpp
)

target_include_directories(EditorUniversalSearchTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
)

target_link_libraries(EditorUniversalSearchTests
    PRIVATE
        Engine
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorUniversalSearchTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorUniversalSearchTests)
ge_stage_runtime_dependencies(EditorUniversalSearchTests)

add_test(NAME EditorUniversalSearchTests COMMAND EditorUniversalSearchTests)

# Routing-level companion: exercises ThumbnailService itself, which needs the
# handlers it dispatches through compiled alongside it.
add_executable(EditorThumbnailRoutingTests
    ThumbnailServiceRoutingTests.cpp
    ThumbnailResultCacheTests.cpp
    ModelThumbnailDrawnMaterialsTests.cpp
    ThumbnailUiBindingTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ThumbnailService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Inspectors/CubeLut/CubeLutStripBands.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Inspectors/CubeLut/CubeLutStripRequest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Inspectors/CubeLut/CubeLutThumbnailHandler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/FolderBakeReport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/TextureThumbnailHandler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/VideoThumbnailHandler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailHandler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailBakeQueue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailBakedImages.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailCacheFiles.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailImports.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailPngPersistence.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailPreviewScene.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/ModelThumbnailRenderLanes.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ShaderGraphThumbnailMaterial.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Prefabs/PrefabThumbnailHandler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Editor/Assets/ElementThumbnails.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../Source/Editor/Assets/ShaderGlslOpen.cpp
)

target_include_directories(EditorThumbnailRoutingTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../Include
        ${CMAKE_CURRENT_SOURCE_DIR}/../Source
        ${CMAKE_SOURCE_DIR}/Engine/Tests
        # UIRgTestHarness.h: a headless device for a real UIManager.
        ${CMAKE_SOURCE_DIR}/Engine/Modules/UI/Tests
)

target_link_libraries(EditorThumbnailRoutingTests
    PRIVATE
        Engine
        EditorSDK
        SharedHeadlessDeviceTestSupport
        GTest::gtest
        GTest::gtest_main
)

target_compile_features(EditorThumbnailRoutingTests PRIVATE cxx_std_20)

ge_set_output_tests(EditorThumbnailRoutingTests)
ge_stage_runtime_dependencies(EditorThumbnailRoutingTests)

add_test(NAME EditorThumbnailRoutingTests COMMAND EditorThumbnailRoutingTests)

# Execute the production scheduling, publication, slot-release, import-release, idle,
# folder-bake queue and lane-drain methods with deterministic hosts.
# This standalone target needs no full Editor or GPU to catch a whole-sweep return.
set(THUMBNAIL_CACHE_TEST_HEADERS)
# Each phase is extracted from the file that owns it: <phase>:<file under Source/Thumbnails/ModelThumbnail>.
foreach(entry IN ITEMS Schedule:ModelThumbnailPngPersistence.cpp Persist:ModelThumbnailPngPersistence.cpp
                       Release:ModelThumbnailBakedImages.cpp Imports:ModelThumbnailImports.cpp
                       Idle:ModelThumbnailHandler.cpp Bakes:ModelThumbnailBakeQueue.cpp
                       Focus:ModelThumbnailRenderLanes.cpp Drain:ModelThumbnailRenderLanes.cpp)
    string(REPLACE ":" ";" entry_parts "${entry}")
    list(GET entry_parts 0 phase)
    list(GET entry_parts 1 phase_source)
    string(TOUPPER "${phase}" phase_upper)
    set(header "${CMAKE_CURRENT_BINARY_DIR}/generated/ThumbnailCache${phase}Extracted.h")
    add_custom_command(OUTPUT "${header}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
        COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/../Source/Thumbnails/ModelThumbnail/${phase_source}
            -DOUT=${header}
            "-DBEGIN_MARKER=// GE_THUMBNAIL_CACHE_${phase_upper}_BEGIN"
            "-DEND_MARKER=// GE_THUMBNAIL_CACHE_${phase_upper}_END"
            -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
        DEPENDS ../Source/Thumbnails/ModelThumbnail/${phase_source}
            ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
        VERBATIM)
    list(APPEND THUMBNAIL_CACHE_TEST_HEADERS "${header}")
endforeach()
add_executable(EditorThumbnailPersistenceTests ThumbnailPersistenceTests.cpp ThumbnailDrainTests.cpp
    ${THUMBNAIL_CACHE_TEST_HEADERS}
    ${CMAKE_SOURCE_DIR}/Engine/Modules/AssetCore/Source/GUID.cpp)
target_include_directories(EditorThumbnailPersistenceTests PRIVATE
    ../Include ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/Engine/Modules/AssetCore/Include)
# Image: the extracted block's resample and encode, and the readback's decode.
# Mathematics: the extracted block's Clamp01. Types: the extracted block's UTF-8 path text.
target_link_libraries(EditorThumbnailPersistenceTests PRIVATE Image Logger Mathematics Types GTest::gtest_main)
target_compile_features(EditorThumbnailPersistenceTests PRIVATE cxx_std_20)
if(MSVC)
    target_compile_definitions(EditorThumbnailPersistenceTests PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
ge_set_output_tests(EditorThumbnailPersistenceTests)
add_test(NAME EditorThumbnailPersistenceTests COMMAND EditorThumbnailPersistenceTests)

# Pure path-key tests: no renderer, editor process, or repository needed.
add_executable(VCSPathKeyTests VCSPathKeyTests.cpp)
target_include_directories(VCSPathKeyTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Modules/VCSIntegration/Include)
# Logger: VCSPathKey.h logs the warning of a refused action.
target_link_libraries(VCSPathKeyTests PRIVATE Logger Types GTest::gtest_main)
target_compile_features(VCSPathKeyTests PRIVATE cxx_std_20)
ge_set_output_tests(VCSPathKeyTests)
add_test(NAME VCSPathKeyTests COMMAND VCSPathKeyTests)

# The AI Assistant package's agent interface, its providers and its settings page,
# compiled from the package tree: no editor process or network needed. The Claude API
# provider streams recorded replies from PlatformTestSupport's loopback server; the CLI
# session providers run FakeAgentCli, which replays the redacted recordings in
# AgentCliFixtures/ (both staged beside the suite).
find_package(nlohmann_json CONFIG REQUIRED)
add_executable(AgentProviderTests
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/AgentProviderTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/SseParserTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/ClaudeApiProviderTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/CliSessionProviderTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/AiAssistantSettingsTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/AgentSessionStateTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/CliSessionFilesTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/AssistantAttachmentTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/ReplyTextBlocksTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/ProgramCandidatesTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/SetupJobs.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantAttachment.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantMode.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantTools.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentSessionState.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AiAssistantSettings.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Setup/AiAssistantSetupPage.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Setup/AiAssistantApiKeyRow.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Setup/AiAssistantProgramList.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/ModelDisplayName.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/PromptFiles/PromptFiles.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/SseParser.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeApiStream.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeApiProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeUserContent.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ApiKeyStore.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/CliSessionProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeSessionProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/CodexSessionProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ReplyTextBlocks.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/CliSessionFiles.cpp)
target_include_directories(AgentProviderTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor
    ${CMAKE_SOURCE_DIR}/Engine/Tests
    # TestTempDir.h: the unique temp folders of the preferences roots.
    ${CMAKE_SOURCE_DIR}/Tests)
target_link_libraries(AgentProviderTests PRIVATE
    Engine EditorSDK PlatformTestSupport nlohmann_json::nlohmann_json GTest::gtest_main)
target_compile_features(AgentProviderTests PRIVATE cxx_std_20)
ge_set_output_tests(AgentProviderTests)
ge_stage_runtime_dependencies(AgentProviderTests)
add_test(NAME AgentProviderTests COMMAND AgentProviderTests)

add_executable(FakeAgentCli ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/FakeAgentCli.cpp)
set_target_properties(FakeAgentCli PROPERTIES
    FOLDER "Tests"
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    VCPKG_APPLOCAL_DEPS OFF)
ge_set_output_tests(FakeAgentCli)
add_dependencies(AgentProviderTests FakeAgentCli)
add_custom_command(TARGET AgentProviderTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/Fixtures
        $<TARGET_FILE_DIR:AgentProviderTests>/AgentCliFixtures)

# The AI Assistant panel's conversation half, without a UI: the controller's turn
# thread, serial queue, Stop and coalescing mailbox over scripted providers, the
# conversation model and the row model with its call rows, their inline images and asset
# tiles; the assistant's gate over the
# tool classes, its asking, its ledger and its undo steps; continued sessions over the
# Claude session connection running FakeAgentCli, and the Session control's rows.
add_executable(AiAssistantPanelTests
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/AiAssistantPanelTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/AssistantGateTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/DictationTextTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/MarkupContextTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/PromptFilesTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/PromptFileStripTests.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/PromptFiles/PromptFiles.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/PromptFiles/PromptFileStrip.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/PromptFiles/PromptFileItem.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/PromptFiles/PromptFileDropZone.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/PromptTextArea.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantGate.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantActionLedger.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantTurnUndo.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallRows.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallPieces.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallMedia.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallResourceResolver.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallResourceTile.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallImageView.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallFileMenu.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallRow.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentCallPieceView.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantAttachment.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantMode.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AssistantTools.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentConversationController.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentSessionSearchProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/ProviderButton/ProviderButtonState.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/ProviderButton/ProviderButton.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/ProviderButton/ProviderMenu.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/ModeControlFit.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentConversationRowModel.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentConversationRow.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentReplyActions.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AiAssistantPanelService.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/MarkupActions.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/MarkupChips.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/MarkupTokenPicker.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/MarkupContext.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/MarkupSearchProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Conversation.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentStatusMessages.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentSetupWatch.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentSetupNotice.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/SetupJobs.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/DictationText.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/TurnMailbox.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AgentSessionState.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/AiAssistantSettings.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Setup/AiAssistantSetupPage.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Setup/AiAssistantApiKeyRow.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Setup/AiAssistantProgramList.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/ModelDisplayName.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/SseParser.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeApiStream.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeApiProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeUserContent.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ApiKeyStore.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/CliSessionProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ClaudeSessionProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/CodexSessionProvider.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/ReplyTextBlocks.cpp
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor/Providers/CliSessionFiles.cpp)
target_include_directories(AiAssistantPanelTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Editor
    # UIRgTestHarness.h: a headless device for a real UIManager.
    ${CMAKE_SOURCE_DIR}/Engine/Modules/UI/Tests
    # Editor/Settings/SettingsCategoryOpener.h: the host side of ShowCategory, which the SDK does not export.
    ${CMAKE_SOURCE_DIR}/Apps/Editor/Source
    # TestTempDir.h: the unique temp folders of the preferences roots.
    ${CMAKE_SOURCE_DIR}/Tests)
target_link_libraries(AiAssistantPanelTests PRIVATE
    Engine EditorSDK PlatformTestSupport SharedHeadlessDeviceTestSupport nlohmann_json::nlohmann_json GTest::gtest_main)
target_compile_features(AiAssistantPanelTests PRIVATE cxx_std_20)
ge_set_output_tests(AiAssistantPanelTests)
ge_stage_runtime_dependencies(AiAssistantPanelTests)
# The editor's theme tokens: the prompt file strip test lays the strip out with the spacing and
# colors the editor gives it.
ge_stage_test_asset(AiAssistantPanelTests
    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/theme/tokens.css"
    "Assets/UI/theme/tokens.css")
# The setup page's tiles, step rows and fix notices build from these layouts, read from the
# install-assets root.
ge_stage_test_asset(AiAssistantPanelTests
    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/InspectorNotice/InspectorNotice.uxml"
    "Assets/UI/controls/InspectorNotice/InspectorNotice.uxml")
ge_stage_test_asset(AiAssistantPanelTests
    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/PictureChoiceField/PictureChoiceField.uxml"
    "Assets/UI/controls/PictureChoiceField/PictureChoiceField.uxml")
ge_stage_test_asset(AiAssistantPanelTests
    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SetupStepList/SetupStepList.uxml"
    "Assets/UI/controls/SetupStepList/SetupStepList.uxml")
ge_stage_test_asset(AiAssistantPanelTests
    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/SetupStepList/SetupStepRow.uxml"
    "Assets/UI/controls/SetupStepList/SetupStepRow.uxml")
# The provider button's and its menu's state dots.
ge_stage_test_asset(AiAssistantPanelTests
    "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/UI/controls/StatusDot/StatusDot.css"
    "Assets/UI/controls/StatusDot/StatusDot.css")
add_dependencies(AiAssistantPanelTests FakeAgentCli)
add_custom_command(TARGET AiAssistantPanelTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Tests/Fixtures/claude-dead-session.stdout
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/claude-dead-session.stdout
    COMMAND ${CMAKE_COMMAND} -E make_directory
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/panels
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/AiAssistantSetup
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/PromptFiles
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/ProviderButton
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/.assetmanifest
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/.assetmanifest
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantSetupPage.uxml
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantSetupPage.css
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantApiKeyRow.uxml
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantApiKeyRow.css
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantProgramList.uxml
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantProgramList.css
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AiAssistantSetup/AiAssistantProgramRow.uxml
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/AiAssistantSetup
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/panels/PromptPanel.css
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/panels/PromptPanel.uxml
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/panels
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/AgentConversationRow.uxml
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/AgentConversationRow.uxml
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/ProviderButton/ProviderButton.css
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/ProviderButton/ProviderMenu.uxml
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/ProviderButton/ProviderMenuRow.uxml
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/ProviderButton
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/PromptFiles/PromptFileItem.uxml
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/PromptFiles/PromptFileItem.css
        ${CMAKE_SOURCE_DIR}/Packages/ai-assistant/Assets/Editor/UI/controls/PromptFiles/PromptFileTooltip.uxml
        $<TARGET_FILE_DIR:AiAssistantPanelTests>/AiAssistantPanelFixtures/ai-assistant/Editor/UI/controls/PromptFiles)
add_test(NAME AiAssistantPanelTests COMMAND AiAssistantPanelTests)
