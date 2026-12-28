cmake_minimum_required(VERSION 3.20)

# These host-side checks (the runtime patches, the export's content staging, the package
# build, the engine pack checks, the examples) run on the build host, including desktop builds.
if(BUILD_TESTING)
    # The web scripts use calls of Python 3.10, the version BUILD.md asks for.
    find_package(Python3 3.10 COMPONENTS Interpreter)
    find_program(GE_WEB_TEST_NODE NAMES node)
    if(NOT Python3_FOUND)
        message(STATUS "Python 3.10+ not found - the web script tests (WebExportContent, WebEnginePack, "
                       "WebPackageBuild and the others of Tests/Wasm) not registered; configure with "
                       "-DPython3_EXECUTABLE=<a Python 3.10 or newer> to run them")
    endif()
    if(Python3_FOUND)
        add_test(NAME WebExportContent
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_export_web_player.py)
        set_tests_properties(WebExportContent PROPERTIES TIMEOUT 30)
        # With no --pack and no --program-index the script runs the tests of its own checks; a
        # cooked pack is checked by hand after the cook, and the web editor's build checks its own cache.
        add_test(NAME WebEnginePack
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_engine_pack.py)
        set_tests_properties(WebEnginePack PROPERTIES TIMEOUT 30)
    endif()
    if(Python3_FOUND AND GE_WEB_TEST_NODE)
        add_test(NAME WebMailboxPatch
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_patch_check_mailbox.py)
        set_tests_properties(WebMailboxPatch PROPERTIES TIMEOUT 60)
        add_test(NAME WebEnvironmentQuery
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_web_environment_query.py)
        set_tests_properties(WebEnvironmentQuery PROPERTIES TIMEOUT 30)
        # The package's packs are written and checked by ContentArchiveTool, a desktop program: a desktop
        # configure with tests builds it (the root CMakeLists.txt) and the test is given its path; a web
        # configure builds no desktop program, so it does not register this test.
        if(NOT EMSCRIPTEN)
            add_test(NAME WebPackageBuild
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_build_web_package.py)
            set_tests_properties(WebPackageBuild PROPERTIES
                TIMEOUT 120
                ENVIRONMENT "GE_CONTENT_ARCHIVE_TOOL=$<TARGET_FILE:ContentArchiveTool>")
        endif()
        add_test(NAME WebExamples
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_web_examples.py)
        set_tests_properties(WebExamples PROPERTIES TIMEOUT 30)
        add_test(NAME WebProgressGate
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_web_progress_gate.py)
        set_tests_properties(WebProgressGate PROPERTIES TIMEOUT 30)
        add_test(NAME WebPackageGate
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_web_package_gate.py)
        set_tests_properties(WebPackageGate PROPERTIES TIMEOUT 30)
        # Not every checkout has the scripts that publish the site.
        if(EXISTS "${CMAKE_SOURCE_DIR}/Tools/Web/test_commit_site_snapshot.py")
            add_test(NAME WebSiteSnapshot
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_commit_site_snapshot.py)
            set_tests_properties(WebSiteSnapshot PROPERTIES TIMEOUT 30)
        endif()
    endif()
endif()

# Runtime smoke executables link the wasm module graph. Keep the host-side
# patch checks above available to native builds.
if(NOT EMSCRIPTEN)
    return()
endif()

# Headless engine-core smoke for the wasm target (web platform plan, Phase 4).
# Boots Foundation + Platform capabilities + JobSystem + ECS — no renderer, no
# scripting — and prints PASS lines. The phase gate runs the .js output under
# node in both threading configs:
#
#   node build/wasm-debug/bin/EngineCoreSmoke.js                # threaded
#   node build/wasm-debug-singlethread/bin/EngineCoreSmoke.js   # inline JobSystem

add_executable(EngineCoreSmoke EngineCoreSmoke.cpp)
target_link_libraries(EngineCoreSmoke PRIVATE Logger Types AssetCore FileSystemCore JobSystem ECS Platform Memory)

if(EMSCRIPTEN)
    # Node-runnable output; EXIT_RUNTIME so the process ends when main returns
    # (with live pthreads the runtime otherwise keeps the event loop alive).
    set_target_properties(EngineCoreSmoke PROPERTIES SUFFIX ".js")
    target_link_options(EngineCoreSmoke PRIVATE
        "SHELL:-s ENVIRONMENT=node"
        "SHELL:-s EXIT_RUNTIME=1"
        # A storage that fails (the __wrap_ functions in EngineCoreSmoke.cpp).
        "SHELL:-Wl,--wrap=readdir,--wrap=stat,--wrap=lstat,--wrap=unlinkat")
endif()

# The file operations of the web build on each of its two file systems: WASMFS and emscripten's older one, both with
# their files in memory. Under node, in both threading configs, as EngineCoreSmoke.
foreach(_ge_file_smoke IN ITEMS FileSystemSmoke FileSystemSmokeMemfs)
    add_executable(${_ge_file_smoke} FileSystemSmoke.cpp)
    target_link_libraries(${_ge_file_smoke} PRIVATE Logger Types FileSystemCore)
    set_target_properties(${_ge_file_smoke} PROPERTIES SUFFIX ".js")
    target_link_options(${_ge_file_smoke} PRIVATE "SHELL:-s ENVIRONMENT=node" "SHELL:-s EXIT_RUNTIME=1")
endforeach()
target_link_libraries(FileSystemSmoke PRIVATE WebFileSystem)

# The same operations on a storage that is full, stops a read or refuses a move. The storage
# derives from the private classes of WASMFS.
add_executable(StorageFaultSmoke StorageFaultSmoke.cpp FaultyStorage.cpp)
target_link_libraries(StorageFaultSmoke PRIVATE Logger Types FileSystemCore WebFileSystem)
target_include_directories(StorageFaultSmoke SYSTEM PRIVATE ${EMSCRIPTEN_ROOT_PATH}/system/lib/wasmfs)
# The reader and the writer of a page store, without the rest of its module (the cook, the loader and their libraries).
set(_ge_page_streaming ${CMAKE_SOURCE_DIR}/Engine/Modules/PageStreaming)
target_sources(StorageFaultSmoke PRIVATE
    ${_ge_page_streaming}/Source/PageStore/PageStoreReader.cpp
    ${_ge_page_streaming}/Source/PageStore/PageStoreWriter.cpp
    ${_ge_page_streaming}/Source/PageStore/PageStoreSerialization.cpp
    ${_ge_page_streaming}/Source/PageStore/PageStoreFormat.cpp
    ${_ge_page_streaming}/Source/NonInheritedFile.cpp
    ${_ge_page_streaming}/Source/PageAddress.cpp
    ${_ge_page_streaming}/Source/PageCodec.cpp
    ${_ge_page_streaming}/Source/BytePageCodec.cpp
    ${_ge_page_streaming}/Source/Bc5PageCodec.cpp
    ${_ge_page_streaming}/Source/Height/HeightPageCodec.cpp)
target_include_directories(StorageFaultSmoke PRIVATE ${_ge_page_streaming}/Include ${_ge_page_streaming}/Source)
target_link_libraries(StorageFaultSmoke PRIVATE Mathematics BlockCompression)
# The save files of a game. FileSystem as a whole needs the job system, so its one source that the provider calls stands here.
target_link_libraries(StorageFaultSmoke PRIVATE PlatformProviderLocal)
target_sources(StorageFaultSmoke PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Modules/FileSystem/Source/OrphanedTemporaryFiles.cpp)
target_include_directories(StorageFaultSmoke PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include ${CMAKE_SOURCE_DIR}/Engine/Modules/Platform/Include)
set_target_properties(StorageFaultSmoke PROPERTIES SUFFIX ".js")
target_link_options(StorageFaultSmoke PRIVATE "SHELL:-s ENVIRONMENT=node" "SHELL:-s EXIT_RUNTIME=1")

# Full-graph link gate: every wasm engine module in one executable, booting
# what runs headless (no GPU/canvas — device init is environment-gated).
add_executable(EngineFullSmoke EngineFullSmoke.cpp)
target_link_libraries(EngineFullSmoke PRIVATE
    Logger Types AssetCore JobSystem ECS Platform Memory Mathematics Animation GenerationalVector
    FileSystem FileSystemCore FileWatcher Scheduler NumericExpression
    AssetDatabase AssetRuntime Audio Input
    Physics PhysicsECS Pathfinding
    Text GameEngineRendering Graph UI)

if(EMSCRIPTEN)
    # The production Engine target supplies asset types and their runtime
    # dependencies. Link that graph instead of maintaining a partial copy of
    # its source list in this gate.
    target_link_libraries(EngineFullSmoke PRIVATE Engine)
endif()

if(EMSCRIPTEN)
    set_target_properties(EngineFullSmoke PROPERTIES SUFFIX ".js")
    # ENVIRONMENT includes worker for the pthread pool; node is the smoke
    # runner. Larger initial memory: the full graph's static data plus
    # subsystem boot allocations overflow the default 16 MB before growth.
    target_link_options(EngineFullSmoke PRIVATE
        "SHELL:-s ENVIRONMENT=node,worker"
        "SHELL:-s EXIT_RUNTIME=1"
        "SHELL:-s INITIAL_MEMORY=128MB")
endif()

# The WebLibrary module's exports under node: the page module's own ABI objects with a
# headless boot in place of ge_create, driven by WebLibraryAbiSmoke.mjs:
#
#   node Tests/Wasm/WebLibraryAbiSmoke.mjs --module build/<preset>/bin/WebLibraryAbiSmoke.mjs
if(EMSCRIPTEN AND TARGET WebLibraryAbi)
    add_executable(WebLibraryAbiSmoke WebLibraryAbiSmoke.cpp)
    target_link_libraries(WebLibraryAbiSmoke PRIVATE WebLibraryAbi)
    target_include_directories(WebLibraryAbiSmoke PRIVATE
        ${CMAKE_SOURCE_DIR}/Apps/WebLibrary/Source
        # WorldTestAccess.h (smoke_set_dead_slot_version) and the Memory testing header it includes.
        ${CMAKE_SOURCE_DIR}/Tests/ECS
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Memory/Testing)
    set_target_properties(WebLibraryAbiSmoke PROPERTIES SUFFIX ".mjs")
    if(GE_WASM_SINGLE_THREAD)
        set(_ge_abi_smoke_env "SHELL:-s ENVIRONMENT=node")
    else()
        set(_ge_abi_smoke_env "SHELL:-s ENVIRONMENT=node,worker")
    endif()
    target_link_options(WebLibraryAbiSmoke PRIVATE
        ${_ge_abi_smoke_env}
        "SHELL:--no-entry"
        "SHELL:-s INITIAL_MEMORY=256MB"
        # smoke_main_thread_mallocs counts through the wrapper (WebLibraryAbiSmoke.cpp).
        "SHELL:-Wl,--wrap=malloc")
endif()

# The start of the web editor copies its sample project under a lock of the browser:
#
#   node build/<preset>/bin/SeedProjectSmoke.js
#
# ASYNCIFY is per target, as in the web editor: the start waits for the lock.
if(EMSCRIPTEN)
    add_executable(SeedProjectSmoke SeedProjectSmoke.cpp)
    target_link_libraries(SeedProjectSmoke PRIVATE Logger Types FileSystemCore Platform)
    set_target_properties(SeedProjectSmoke PROPERTIES SUFFIX ".js")
    target_link_options(SeedProjectSmoke PRIVATE
        "SHELL:-s ASYNCIFY" "SHELL:-s ENVIRONMENT=node" "SHELL:-s EXIT_RUNTIME=1"
        # A storage that does not find a folder that is there, and a full one (__wrap_* in SeedProjectSmoke.cpp).
        "SHELL:-Wl,--wrap=stat,--wrap=open,--wrap=fopen,--wrap=remove")
endif()

# The web editor clears the undo copies of closed tabs under their locks:
#
#   node build/<preset>/bin/UndoTrashSweepSmoke.js
#
# ASYNCIFY is per target: the test waits for the browser's answers.
if(EMSCRIPTEN)
    add_executable(UndoTrashSweepSmoke
        UndoTrashSweepSmoke.cpp
        ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/UndoTrash/UndoTrash.cpp
        ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/UndoRedo/UndoTrash/UndoTrashSweep_Web.cpp)
    target_include_directories(UndoTrashSweepSmoke PRIVATE ${CMAKE_SOURCE_DIR}/Apps/Editor/Include)
    target_link_libraries(UndoTrashSweepSmoke PRIVATE Logger Types FileSystemCore Platform AssetCore JobSystem Memory)
    set_target_properties(UndoTrashSweepSmoke PROPERTIES SUFFIX ".js")
    target_link_options(UndoTrashSweepSmoke PRIVATE
        "SHELL:-s ASYNCIFY" "SHELL:-s ENVIRONMENT=node" "SHELL:-s EXIT_RUNTIME=1")
endif()

# The import of a picked folder into the browser's storage; the page's picker and storage are stand-ins in memory.
# ASYNCIFY is per target, as in the web editor: the import waits for promises of the page.
if(EMSCRIPTEN)
    add_executable(FolderImportSmoke FolderImportSmoke.cpp)
    target_link_libraries(FolderImportSmoke PRIVATE Logger Types Platform)
    set_target_properties(FolderImportSmoke PROPERTIES SUFFIX ".js")
    target_link_options(FolderImportSmoke PRIVATE
        "SHELL:-s ASYNCIFY" "SHELL:-s ENVIRONMENT=node" "SHELL:-s EXIT_RUNTIME=1")
endif()

# Browser rendering gate: the engine's WebGPU backend renders a test pattern
# on a real canvas. Serve build/<preset>/bin with Tools/Web/serve.py and open
# RendererBrowserSmoke.html. ASYNCIFY is per-target (device bring-up pumps
# browser promises); the shell provides the #canvas the surface binds to.
if(EMSCRIPTEN)
    set(GE_WEB_SHELL ${CMAKE_SOURCE_DIR}/Tools/Web/shell.html)
    if(NOT GE_WASM_SINGLE_THREAD)
        add_executable(SvgWorkerBudgetBrowserSmoke SvgWorkerBudgetBrowserSmoke.cpp)
        target_link_libraries(SvgWorkerBudgetBrowserSmoke PRIVATE Engine)
        set_target_properties(SvgWorkerBudgetBrowserSmoke PROPERTIES
            SUFFIX ".html" LINK_DEPENDS ${GE_WEB_SHELL})
        target_link_options(SvgWorkerBudgetBrowserSmoke PRIVATE
            "SHELL:-s ENVIRONMENT=web,worker"
            "SHELL:-s EXIT_RUNTIME=1"
            "SHELL:-s INITIAL_MEMORY=128MB"
            "SHELL:-s PTHREAD_POOL_SIZE=8"
            "SHELL:--shell-file ${GE_WEB_SHELL}")
    endif()

    add_executable(RendererBrowserSmoke RendererBrowserSmoke.cpp)
    target_link_libraries(RendererBrowserSmoke PRIVATE Logger Types Platform AssetCore FileSystemCore GameEngineRendering)
    set_target_properties(RendererBrowserSmoke PROPERTIES SUFFIX ".html" LINK_DEPENDS ${GE_WEB_SHELL})
    if(GE_WASM_SINGLE_THREAD)
        set(_ge_browser_env "SHELL:-s ENVIRONMENT=web")
    else()
        set(_ge_browser_env "SHELL:-s ENVIRONMENT=web,worker")
    endif()
    target_link_options(RendererBrowserSmoke PRIVATE
        ${_ge_browser_env}
        "SHELL:-s ASYNCIFY"
        "SHELL:-s ASYNCIFY_STACK_SIZE=1048576"
        "SHELL:-s INITIAL_MEMORY=128MB"
        "SHELL:--shell-file ${GE_WEB_SHELL}")

    # Persistence gate for the OPFS project mount. Browser-only: OPFS does not
    # exist under node, so this is not one of the node smokes above.
    add_executable(WebStorageBrowserSmoke WebStorageBrowserSmoke.cpp)
    target_link_libraries(WebStorageBrowserSmoke PRIVATE Logger Types Platform FileSystemCore WebFileSystem)
    set_target_properties(WebStorageBrowserSmoke PROPERTIES
        SUFFIX ".html" LINK_DEPENDS ${GE_WEB_SHELL})
    target_link_options(WebStorageBrowserSmoke PRIVATE
        ${_ge_browser_env}
        "SHELL:--shell-file ${GE_WEB_SHELL}")
endif()

# Exercise cooked terrain WGSL on an actual browser GPU. Native heap32 SPIR-V
# cannot catch WGSL memory-location differences (notably vector component races).
if(EMSCRIPTEN AND TARGET WebEditorShaders)
    set(_cbt_browser_smoke_dir ${CMAKE_BINARY_DIR}/bin/CBTTerrainBrowserSmoke)
    add_custom_target(CBTTerrainBrowserSmoke
        COMMAND ${CMAKE_COMMAND} -E make_directory ${_cbt_browser_smoke_dir}
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_CURRENT_SOURCE_DIR}/CBTTerrainBrowserSmoke ${_cbt_browser_smoke_dir}
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_BINARY_DIR}/WebEditorShaders/CBT ${_cbt_browser_smoke_dir}/Shaders
        DEPENDS WebEditorShaders
        COMMENT "Staging the production WGSL terrain topology browser regression"
        VERBATIM)
endif()
