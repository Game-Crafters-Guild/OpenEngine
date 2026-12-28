cmake_minimum_required(VERSION 3.20)

project(Platform LANGUAGES CXX)

set(PLATFORM_SOURCES
	Source/Capabilities.cpp
	Source/Thread.cpp
	Source/Toolbar/ClientToolbar.cpp
)

# Desktop-only implementations: GLFW clipboard, OS shell
# integration, curl HTTP. The wasm list below carries a web-shaped counterpart
# for each.
if(NOT EMSCRIPTEN)
	list(APPEND PLATFORM_SOURCES
		Source/Window.cpp
		Source/Display/Display.cpp
		Source/Clipboard/Clipboard.cpp
		Source/Shell.cpp
		Source/HttpClient.cpp
	)
endif()

# Path-to-menu-tree construction: pure string work, every platform.
list(APPEND PLATFORM_SOURCES Source/ContextMenu/ContextMenuBuilder.cpp)

# The --window launch flag's value: pure string work, every platform.
list(APPEND PLATFORM_SOURCES Source/WindowGeometry/WindowGeometry.cpp)

# What a keyboard layout prints on a key: pure string work, every platform.
list(APPEND PLATFORM_SOURCES Source/KeyStroke.cpp Source/KeyTexts.cpp)

# The request-header rule both HttpClient backends apply.
list(APPEND PLATFORM_SOURCES Source/HttpHeaderRules.cpp)

# A child process's environment, built from this process's, and the program search: every platform.
list(APPEND PLATFORM_SOURCES Source/Process.cpp)

# The start of a program; on the web each start fails.
if(WIN32)
	list(APPEND PLATFORM_SOURCES Source/Program/ProgramStart_Win32.cpp)
else()
	list(APPEND PLATFORM_SOURCES Source/Program/ProgramStart.cpp)
endif()

# Whether a debugger is attached, and a stop in it: every platform.
list(APPEND PLATFORM_SOURCES Source/Debugger.cpp)

# The secret store (Platform/SecretStore.h): the name and value rules on every platform; the
# store itself per platform below. The Linux store is chosen where libsecret is probed.
list(APPEND PLATFORM_SOURCES Source/SecretStore/SecretStore.cpp)

# Speech input (Platform/SpeechInput.h): the Speech framework on macOS, a stub that reports it
# unavailable everywhere else.
if(APPLE)
	list(APPEND PLATFORM_SOURCES Source/SpeechInput_mac.mm)
	# The one ARC file in the module: its session object owns AVFoundation and Speech objects
	# across blocks, which manual retain/release would have to track by hand.
	set_source_files_properties(Source/SpeechInput_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
else()
	list(APPEND PLATFORM_SOURCES Source/SpeechInput_Stub.cpp)
endif()

# Thermal pressure state (Platform/ThermalState.h): NSProcessInfo on macOS;
# inline Unknown fallback in the header on every other platform.
if(APPLE)
	list(APPEND PLATFORM_SOURCES Source/ThermalState/ThermalState_mac.mm)
endif()

# Images on the clipboard (Platform/Clipboard.h, ReadClipboardImage): read on Windows, a stub that
# reports them not supported everywhere else.
if(WIN32)
	list(APPEND PLATFORM_SOURCES Source/Clipboard/ClipboardImage_Win32.cpp Source/Clipboard/ClipboardBitmap.cpp)
else()
	list(APPEND PLATFORM_SOURCES Source/Clipboard/ClipboardImage_Stub.cpp)
endif()

# Platform-specific sources
if(EMSCRIPTEN)
	# SystemMetrics reuses the Linux TU's constant defaults (600 ms caret
	# half-period, 400 ms double-click) until CSS-driven metrics arrive with
	# the browser UI slice.
	# Window/Display ride emscripten's JS GLFW (-s USE_GLFW=3): the canvas is
	# the one "monitor" and the window. APIs its 3.3 header declares but the
	# JS library does not implement are kept off the link: glfwGetError is
	# shimmed inside Window.cpp.
	# Native toolbar and context menu reuse the Linux no-op TUs, which the
	# editor already runs against: the engine draws its own menus, so nothing
	# is lost by having no OS chrome to install them into. Shell, clipboard
	# and WebView have no equivalent at all and get web TUs that report.
	# WebPersistentStorage's OPFS backend lives in WasmFS, so its object is
	# only pulled out of this archive by an executable that calls it — and such
	# an executable must link WebFileSystem, or the link fails naming the backend.
	list(APPEND PLATFORM_SOURCES
		Source/Window.cpp
		Source/Display/Display.cpp
		Source/Theme_Stub.cpp
		Source/HttpClient_Emscripten.cpp
		Source/SystemMetrics/SystemMetrics_Linux.cpp
		Source/SystemFonts/SystemFonts_Web.cpp
		Source/Toolbar/Toolbar_Stub.cpp
		Source/ContextMenu/ContextMenu_Stub.cpp
		Source/Clipboard/Clipboard_Web.cpp
		Source/Shell_Web.cpp
		Source/Trash_Web.cpp
		Source/WebView/WebView_Web.cpp
		Source/WebEnvironment_Web.cpp
		Source/WebPersistentStorage.cpp
		Source/SecretStore/SecretStore_Stub.cpp
	)
elseif (WIN32)
	list(APPEND PLATFORM_SOURCES
		Source/Display/DisplayChangeListener_Win32.cpp
		Source/OverlayWindow_Win32.cpp
		Source/Toolbar/Toolbar_Win32.cpp
		Source/Toolbar/WindowFrame_Win32.cpp
		Source/ContextMenu/ContextMenu_Win32.cpp
		Source/MenuIconBitmap_Win32.cpp
		Source/Program/ProcessTree_Win32.cpp
		Source/Program/ProgramLaunch_Win32.cpp
		Source/Theme_Win32.cpp
		Source/Trash_Win32.cpp
        Source/SystemFonts/SystemFonts_Win32.cpp
        Source/SystemMetrics/SystemMetrics_Win32.cpp
		Source/WebView/WebView_Win32.cpp
		Source/WideText_Win32.cpp
		Source/WebView/WebViewState.cpp
		Source/WebView/WebViewEnvironment_Win32.cpp
		Source/SecretStore/SecretStore_Win32.cpp
		Source/FileDrag/FileDropTarget_Win32.cpp
	)
elseif(APPLE)
	list(APPEND PLATFORM_SOURCES
		Source/Toolbar/Toolbar_mac.mm
		Source/ContextMenu/ContextMenu_mac.mm
		Source/Theme_Stub.cpp
        Source/SystemFonts/SystemFonts_mac.mm
        Source/SystemMetrics/SystemMetrics_mac.mm
        Source/Shell_mac.mm
        Source/Trash_mac.mm
        Source/ScreenColor_mac.mm
        Source/Window_mac.mm
        Source/Display/Display_mac.mm
        Source/Display/DisplayChangeListener_mac.mm
		Source/WebView/WebView_mac.mm
		Source/SecretStore/SecretStore_mac.cpp
	)
else()
	list(APPEND PLATFORM_SOURCES
		Source/Toolbar/Toolbar_Stub.cpp
		Source/ContextMenu/ContextMenu_Stub.cpp
		Source/Theme_Stub.cpp
        Source/SystemFonts/SystemFonts_Linux.cpp
        Source/SystemMetrics/SystemMetrics_Linux.cpp
		Source/Trash_Linux.cpp
		Source/WebView/WebView_Linux.cpp
	)
endif()

add_library(Platform OBJECT ${PLATFORM_SOURCES})

target_compile_features(Platform PUBLIC cxx_std_20)
if(APPLE)
    set_target_properties(Platform PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
endif()

# Public headers live under Engine/Modules/Platform/Include; Engine/Include
# holds Platform/Thread.h and Platform/DiscreteGpuPreference.h.
target_include_directories(Platform
    PUBLIC
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Platform/Include
        ${CMAKE_SOURCE_DIR}/Engine/Include
    PRIVATE
        Source
        # Capabilities.cpp reads the JobSystem's blocking-thread ceiling, available processors and cores.
        # Its calls to their Query functions link through Engine, which links JobSystem.
        ${CMAKE_SOURCE_DIR}/Engine/Modules/JobSystem/Include
)

# Dependencies
# Toolbar.h holds title bar bounds as Mathematics::RectInt.
target_link_libraries(Platform PUBLIC Events Logger Types Mathematics)
# MenuIconBitmap_Win32 decodes menu icons.
target_link_libraries(Platform PRIVATE Image)
if(NOT EMSCRIPTEN)
    find_package(glfw3 CONFIG REQUIRED)
    find_package(CURL REQUIRED)
    target_link_libraries(Platform PRIVATE glfw CURL::libcurl)
endif()

if(EMSCRIPTEN)
    # The rename that takes the place of WASMFS's own; it uses the private headers of WASMFS.
    add_library(WasmfsRename OBJECT Source/WebFileSystem/WasmfsRename_Web.cpp)
    target_compile_features(WasmfsRename PRIVATE cxx_std_20)
    target_include_directories(WasmfsRename SYSTEM PRIVATE ${EMSCRIPTEN_ROOT_PATH}/system/lib/wasmfs)

    # What an executable links to run on WASMFS, the file system with the browser's persistent storage
    # (Platform::Web::MountPersistentStorage); without it, it runs on emscripten's older one. No ASYNCIFY: the storage
    # has a worker of its own, and no call on this path unwinds the main thread.
    set(GE_WEB_STORAGE_ERRORS ${CMAKE_CURRENT_SOURCE_DIR}/Source/WebFileSystem/StorageErrors_Web.js)
    add_library(WebFileSystem INTERFACE)
    set_property(TARGET WebFileSystem PROPERTY INTERFACE_LINK_DEPENDS ${GE_WEB_STORAGE_ERRORS})
    target_sources(WebFileSystem INTERFACE $<TARGET_OBJECTS:WasmfsRename>)
    target_link_options(WebFileSystem INTERFACE
        "SHELL:-s WASMFS"
        "SHELL:-Wl,--wrap=__syscall_renameat"
        "SHELL:--js-library ${GE_WEB_STORAGE_ERRORS}"
        # Symbols of the JS library that the linker drops, because nothing declares that it uses them:
        #  - $stringToUTF8OnStack: libwasmfs_opfs.js of Emscripten 6.0.5 uses it to list a folder and does not name it
        #    in _wasmfs_opfs_get_entries__deps, so each listing of an OPFS folder fails with EIO.
        #  - $stringToNewUTF8: EM_ASM blocks that return a string (the host that reads its URL); the linker does not
        #    look into them.
        # One flag for all: emcc takes the last -s of a setting, so a second one on a link line cancels this one.
        [[SHELL:-s DEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$stringToUTF8OnStack,$stringToNewUTF8]])
endif()

 if (WIN32)
	    # Required for AssocQueryStringW and related shell helpers used in
	    # OpenScriptWithProject, and for DwmSetWindowAttribute used by
	    # the theme helpers. dxgi: per-monitor HDR luminance via IDXGIOutput6::GetDesc1.
	    # Advapi32: the Credential Manager calls of the secret store.
	    target_link_libraries(Platform PRIVATE Shlwapi Dwmapi dwrite ole32 uuid User32 dxgi Advapi32)

	    # WebView2: the loader's import library and <WebView2.h>, from the webview2 port vcpkg.json
	    # declares for Windows. The Windows web view has no build without them.
	    find_package(unofficial-webview2 CONFIG)
	    if (NOT TARGET unofficial::webview2::webview2)
	        message(FATAL_ERROR "The WebView2 SDK (vcpkg port 'webview2', declared in vcpkg.json) was not found. "
	                            "Configure with the vcpkg toolchain file (CMAKE_TOOLCHAIN_FILE) so the port installs.")
	    endif()
	    target_link_libraries(Platform PRIVATE unofficial::webview2::webview2)
 endif()

if (APPLE)
    target_link_libraries(Platform PRIVATE "-framework CoreText" "-framework CoreFoundation" "-framework Cocoa" "-framework WebKit"
        "-framework AVFoundation" "-framework Speech" "-framework Security")
endif()

# Emscripten sets UNIX; keep it out of the Linux desktop-integration probes.
if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    if (CMAKE_CROSSCOMPILING)
        # Do not let CMake pick a host-architecture Fontconfig library while
        # cross-compiling a Linux player from an Apple Silicon Docker host.
        target_compile_definitions(Platform PRIVATE GE_HAVE_FONTCONFIG=0)
    else()
        # Use CMake's built-in FindFontconfig instead of pkg-config to avoid
        # vcpkg debug .pc files injecting debug-suffixed library names
        # (-lfreetyped, -lbz2d, -lpng16d) that don't exist on the system.
        find_package(Fontconfig QUIET)
        if (Fontconfig_FOUND)
            target_compile_definitions(Platform PRIVATE GE_HAVE_FONTCONFIG=1)
            target_link_libraries(Platform PRIVATE Fontconfig::Fontconfig)
        else()
            target_compile_definitions(Platform PRIVATE GE_HAVE_FONTCONFIG=0)
        endif()
    endif()

    # X11 is needed for direct Xlib calls in Window.cpp (cursor, always-on-top, screen color)
    find_package(X11 QUIET)
    if (X11_FOUND)
        target_link_libraries(Platform PRIVATE X11::X11)
    endif()

    # The web view is WebKitGTK 4.1 (GTK 3) in its own module, PlatformWebViewGtk, which
    # WebView_Linux.cpp loads at run time: libEngine.so, and so the Player, never depends on
    # WebKitGTK. The module is built when the WebKitGTK development package is installed; without
    # it, CreateWebView returns nullptr.
    set(WEBKITGTK_FOUND FALSE)
    if (NOT CMAKE_CROSSCOMPILING)
        find_package(PkgConfig QUIET)
        if (PkgConfig_FOUND)
            # System packages only: vcpkg's .pc files on CMAKE_PREFIX_PATH (harfbuzz, freetype2,
            # zlib) fail the exact versions the system's GTK requires.
            pkg_check_modules(WEBKITGTK QUIET IMPORTED_TARGET NO_CMAKE_PATH NO_CMAKE_ENVIRONMENT_PATH
                webkit2gtk-4.1 gtk+-x11-3.0)
            pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET NO_CMAKE_PATH NO_CMAKE_ENVIRONMENT_PATH libsecret-1)
        endif()
    endif()

    # The secret store is libsecret, which needs a running secret service at run time. Without
    # the development package the store reports NoStore and the editor names the environment
    # variable instead.
    if (LIBSECRET_FOUND)
        target_sources(Platform PRIVATE Source/SecretStore/SecretStore_Linux.cpp)
        target_link_libraries(Platform PRIVATE PkgConfig::LIBSECRET)
        message(STATUS "libsecret ${LIBSECRET_VERSION} found: the secret store is built")
    else()
        target_sources(Platform PRIVATE Source/SecretStore/SecretStore_Stub.cpp)
        message(STATUS "libsecret not found: the secret store reports NoStore. Install libsecret-devel "
                       "(Fedora) or libsecret-1-dev (Debian, Ubuntu) to build it.")
    endif()
    if (WEBKITGTK_FOUND AND X11_FOUND)
        add_library(PlatformWebViewGtk MODULE Source/WebView/WebView_Gtk.cpp Source/WebView/WebViewState.cpp)
        target_compile_features(PlatformWebViewGtk PRIVATE cxx_std_20)
        target_include_directories(PlatformWebViewGtk PRIVATE Source)
        target_link_libraries(PlatformWebViewGtk PRIVATE Engine PkgConfig::WEBKITGTK X11::X11)
        target_compile_options(PlatformWebViewGtk PRIVATE -Wall -Wextra -Wpedantic)
        # The module records only the libraries it calls: WebKitGTK, GTK, GLib, Xlib and libEngine.
        target_link_options(PlatformWebViewGtk PRIVATE -Wl,--as-needed)
        # Xlib's macros (None, Status) would reach WebViewState.cpp in one unity TU.
        set_target_properties(PlatformWebViewGtk PROPERTIES UNITY_BUILD OFF FOLDER "Engine/Modules")
        target_compile_definitions(Platform PRIVATE GE_HAVE_WEBKITGTK=1
            GE_WEBVIEW_GTK_MODULE="$<TARGET_FILE_NAME:PlatformWebViewGtk>")
        message(STATUS "WebKitGTK ${WEBKITGTK_webkit2gtk-4.1_VERSION} found: the web view is built")
    else()
        target_compile_definitions(Platform PRIVATE GE_HAVE_WEBKITGTK=0)
        message(STATUS "WebKitGTK 4.1 not found: the web view is not built. Install webkit2gtk4.1-devel "
                       "(Fedora) or libwebkit2gtk-4.1-dev (Debian, Ubuntu) to build it.")
    endif()
endif()

if(MSVC)
    target_compile_options(Platform PRIVATE /W4)
    # Prevent parallel compilation from contending on Platform.pdb (C1041).
    target_compile_options(Platform PRIVATE /FS)
else()
    target_compile_options(Platform PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Unity builds can aggregate Platform sources into a single TU where the
# legacy GameEngine::Platform class (from Engine/Include) and the
# GameEngine::Platform namespace-based APIs (Window/Toolbar) would share the
# same identifier, which MSVC rejects. Disable unity builds for this target
# while keeping them available elsewhere.
if(CMAKE_UNITY_BUILD)
    set_target_properties(Platform PROPERTIES UNITY_BUILD OFF)
endif()

# Tests for Platform module (ContextMenuBuilder, etc.)
if(BUILD_TESTING)
    find_package(GTest REQUIRED)

    add_executable(PlatformContextMenuTests
        Tests/ContextMenuBuilderTests.cpp
        Tests/LinuxDialogPathsTests.cpp
    )

    # Modules are OBJECT libs aggregated into Engine.dll; link Engine to
    # resolve module symbols via the import lib (same pattern as Input /
    # PlatformServices). Linking Platform directly leaves Logger's objects
    # off the link line and the exe fails with unresolved Logger internals.
    target_link_libraries(PlatformContextMenuTests
        PRIVATE
            Engine
            GTest::gtest
            GTest::gtest_main
    )

    # LinuxDialogPaths.h lives in Source/ with the dialog implementation. The
    # Win32 menu-icon decode does too: both are native-shell details exercised
    # here rather than exported for the sake of a test.
    target_include_directories(PlatformContextMenuTests PRIVATE Source)

    add_executable(PlatformClientToolbarTests Tests/ClientToolbarTests.cpp Tests/KeyTextsTests.cpp)
    target_include_directories(PlatformClientToolbarTests PRIVATE Source)
    target_link_libraries(PlatformClientToolbarTests PRIVATE Engine GTest::gtest GTest::gtest_main)
    if(NOT EMSCRIPTEN)
        target_link_libraries(PlatformClientToolbarTests PRIVATE glfw)
    endif()
    target_compile_features(PlatformClientToolbarTests PRIVATE cxx_std_20)
    ge_set_output_tests(PlatformClientToolbarTests)
    ge_stage_runtime_dependencies(PlatformClientToolbarTests)
    add_test(NAME PlatformClientToolbarTests COMMAND PlatformClientToolbarTests)
    set_tests_properties(PlatformClientToolbarTests PROPERTIES RUN_SERIAL TRUE)

    # WindowDesc::FocusOnShow: a window that a tool starts shows without the focus.
    add_executable(PlatformWindowFocusTests Tests/WindowFocusOnShowTests.cpp)
    target_link_libraries(PlatformWindowFocusTests PRIVATE Engine GTest::gtest GTest::gtest_main)
    target_include_directories(PlatformWindowFocusTests PRIVATE ${CMAKE_SOURCE_DIR}/Tests) # WindowOutsideEveryMonitor.h
    if(NOT EMSCRIPTEN)
        target_link_libraries(PlatformWindowFocusTests PRIVATE glfw)
    endif()
    ge_set_output_tests(PlatformWindowFocusTests)
    ge_stage_runtime_dependencies(PlatformWindowFocusTests)
    add_test(NAME PlatformWindowFocusTests COMMAND PlatformWindowFocusTests)
    set_tests_properties(PlatformWindowFocusTests PROPERTIES RUN_SERIAL TRUE)

    if(APPLE)
        add_executable(PlatformToolbarMacTests Tests/ToolbarMacTests.mm)
        set_target_properties(PlatformToolbarMacTests PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_link_libraries(PlatformToolbarMacTests PRIVATE Engine GTest::gtest GTest::gtest_main "-framework Cocoa")
        ge_set_output_tests(PlatformToolbarMacTests)
        ge_stage_runtime_dependencies(PlatformToolbarMacTests)
        add_test(NAME PlatformToolbarMacTests COMMAND PlatformToolbarMacTests)
        set_tests_properties(PlatformToolbarMacTests PROPERTIES RUN_SERIAL TRUE)

        # Window::Initialize on macOS registers ApplePersistenceIgnoreState = YES before AppKit starts.
        add_executable(PlatformWindowMacTests Tests/WindowMacTests.mm)
        set_target_properties(PlatformWindowMacTests PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_link_libraries(PlatformWindowMacTests PRIVATE Engine GTest::gtest GTest::gtest_main "-framework Cocoa")
        ge_set_output_tests(PlatformWindowMacTests)
        ge_stage_runtime_dependencies(PlatformWindowMacTests)
        add_test(NAME PlatformWindowMacTests COMMAND PlatformWindowMacTests)
        set_tests_properties(PlatformWindowMacTests PROPERTIES RUN_SERIAL TRUE)
    endif()

    if (WIN32)
        add_executable(PlatformTitleBarTests Tests/TitleBarTests.cpp)
        target_compile_definitions(PlatformTitleBarTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(PlatformTitleBarTests PRIVATE Engine glfw User32 GTest::gtest GTest::gtest_main)
        ge_set_output_tests(PlatformTitleBarTests)
        ge_stage_runtime_dependencies(PlatformTitleBarTests)
        add_test(NAME PlatformTitleBarTests COMMAND PlatformTitleBarTests)
        set_tests_properties(PlatformTitleBarTests PROPERTIES RUN_SERIAL TRUE)

        target_sources(PlatformContextMenuTests PRIVATE Tests/MenuIconBitmapTests.cpp)

        # The clipboard's bitmap made a BMP file (Source/Clipboard/ClipboardBitmap.h) and decoded by the Image
        # module, from bytes the test builds: the system clipboard is never read or written.
        add_executable(PlatformClipboardTests Tests/ClipboardBitmapTests.cpp)
        target_include_directories(PlatformClipboardTests PRIVATE Source)
        target_link_libraries(PlatformClipboardTests PRIVATE Engine GTest::gtest GTest::gtest_main)
        ge_set_output_tests(PlatformClipboardTests)
        ge_stage_runtime_dependencies(PlatformClipboardTests)
        add_test(NAME PlatformClipboardTests COMMAND PlatformClipboardTests)

        # A PNG with partial alpha and one SVG of the editor's artwork, staged at
        # the same relative path the editor mount uses, so the test resolves
        # `editor:Icons/...` exactly as the running menu does.
        add_custom_command(TARGET PlatformContextMenuTests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:PlatformContextMenuTests>/Assets/Icons"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Fixtures/menu-icon-partial-alpha.png"
                "${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/Icons/DockLog.svg"
                "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Fixtures/menu-icon-orientation.png"
                "$<TARGET_FILE_DIR:PlatformContextMenuTests>/Assets/Icons/"
            COMMENT "Staging menu icon fixtures for PlatformContextMenuTests"
            VERBATIM)
    endif()

    # The kept monitor list: a frame does not read the OS again; a display change does.
    # Linux has no display-change listener and reads the list every frame, so no suite.
    if (WIN32 OR APPLE)
        add_executable(PlatformDisplayTests Tests/MonitorCacheTests.cpp)
        target_include_directories(PlatformDisplayTests PRIVATE Source)
        target_link_libraries(PlatformDisplayTests PRIVATE Engine GTest::gtest GTest::gtest_main)
        if (WIN32)
            target_sources(PlatformDisplayTests PRIVATE Tests/MonitorCacheTests_Win32.cpp)
            target_link_libraries(PlatformDisplayTests PRIVATE User32)
        else()
            target_sources(PlatformDisplayTests PRIVATE Tests/MonitorCacheTests_mac.mm)
            set_target_properties(PlatformDisplayTests PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
            target_link_libraries(PlatformDisplayTests PRIVATE "-framework Cocoa")
        endif()
        ge_set_output_tests(PlatformDisplayTests)
        ge_stage_runtime_dependencies(PlatformDisplayTests)
        add_test(NAME PlatformDisplayTests COMMAND PlatformDisplayTests)
        set_tests_properties(PlatformDisplayTests PROPERTIES RUN_SERIAL TRUE)
    endif()

    ge_set_output_tests(PlatformContextMenuTests)
    ge_stage_runtime_dependencies(PlatformContextMenuTests)
    add_test(NAME PlatformContextMenuTests COMMAND PlatformContextMenuTests)

    add_executable(PlatformSystemMetricsTests
        Tests/SystemMetricsTests.cpp
    )

    target_link_libraries(PlatformSystemMetricsTests
        PRIVATE
            Engine
            GTest::gtest
            GTest::gtest_main
    )

    ge_set_output_tests(PlatformSystemMetricsTests)
    ge_stage_runtime_dependencies(PlatformSystemMetricsTests)
    add_test(NAME PlatformSystemMetricsTests COMMAND PlatformSystemMetricsTests)

    # The --window launch flag's value, which the editor and the Player both read.
    add_executable(PlatformWindowGeometryTests Tests/WindowGeometryTests.cpp)
    target_link_libraries(PlatformWindowGeometryTests PRIVATE Engine GTest::gtest GTest::gtest_main)
    ge_set_output_tests(PlatformWindowGeometryTests)
    ge_stage_runtime_dependencies(PlatformWindowGeometryTests)
    add_test(NAME PlatformWindowGeometryTests COMMAND PlatformWindowGeometryTests)

    add_executable(PlatformCapabilitiesTests
        Tests/CapabilitiesTests.cpp
        Tests/SpeechInputTests.cpp
        Tests/ThermalStateTests.cpp
        Tests/ThreadNameTests.cpp
        Tests/ThreadStartWaitTests.cpp
    )

    target_include_directories(PlatformCapabilitiesTests PRIVATE Source)

    target_link_libraries(PlatformCapabilitiesTests
        PRIVATE
            Engine
            GTest::gtest
            GTest::gtest_main
    )

    ge_set_output_tests(PlatformCapabilitiesTests)
    ge_stage_runtime_dependencies(PlatformCapabilitiesTests)
    add_test(NAME PlatformCapabilitiesTests COMMAND PlatformCapabilitiesTests)

    # The loopback HTTP server (TestSupport/LoopbackServer.h) every suite that
    # drives HttpClient end to end serves its replies from, and the open-descriptor
    # count (TestSupport/OpenDescriptors.h). INTERFACE = include dir and the socket library only.
    add_library(PlatformTestSupport INTERFACE)
    target_include_directories(PlatformTestSupport INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/TestSupport)
    if (WIN32)
        target_link_libraries(PlatformTestSupport INTERFACE Ws2_32)
    endif()

    # Drives HttpClient against a loopback listener the test itself runs.
    add_executable(PlatformHttpClientTests
        Tests/HttpClientTests.cpp
    )

    target_link_libraries(PlatformHttpClientTests
        PRIVATE
            Engine
            PlatformTestSupport
            GTest::gtest
            GTest::gtest_main
    )

    # HttpHeaderRules.h lives in Source/ beside both backends that apply it.
    target_include_directories(PlatformHttpClientTests PRIVATE Source)

    ge_set_output_tests(PlatformHttpClientTests)
    ge_stage_runtime_dependencies(PlatformHttpClientTests)
    add_test(NAME PlatformHttpClientTests COMMAND PlatformHttpClientTests)

    # The environment switches, the program search over folders the tests build (never PATH's), and on macOS and
    # Linux the start of a program and the children of the detached start.
    add_executable(PlatformEnvironmentTests
        Tests/EnvironmentTests.cpp
        Tests/ProgramSearchTests.cpp
        Tests/ProgramLaunchTests.cpp
        Tests/DetachedLaunchTests.cpp
        Tests/ProgramStartTests.cpp
        Tests/WindowsNameOrderTests.cpp
        # The thread count of this process; its header includes no platform header.
        ${CMAKE_SOURCE_DIR}/Tests/ProcessThreadCount.cpp
    )

    target_link_libraries(PlatformEnvironmentTests
        PRIVATE
            Engine
            GTest::gtest
            GTest::gtest_main
    )
    target_include_directories(PlatformEnvironmentTests PRIVATE ${CMAKE_SOURCE_DIR}/Tests Source) # CaseSensitiveVolume.h, ProgramLaunch_Win32.h

    ge_set_output_tests(PlatformEnvironmentTests)
    ge_stage_runtime_dependencies(PlatformEnvironmentTests)
    add_test(NAME PlatformEnvironmentTests COMMAND PlatformEnvironmentTests)

    # The code page of the programs of the build (cmake/Utf8CodePage.cmake). This one has the manifest too, and it
    # starts itself as a child with a path as argument.
    if (MSVC)
        add_executable(PlatformUtf8CodePageTests Tests/Utf8CodePageTests.cpp)
        target_link_libraries(PlatformUtf8CodePageTests PRIVATE Engine GTest::gtest)
        target_include_directories(PlatformUtf8CodePageTests PRIVATE ${CMAKE_SOURCE_DIR}/Tests)
        ge_use_utf8_code_page(PlatformUtf8CodePageTests)
        ge_set_output_tests(PlatformUtf8CodePageTests)
        ge_stage_runtime_dependencies(PlatformUtf8CodePageTests)
        add_test(NAME PlatformUtf8CodePageTests COMMAND PlatformUtf8CodePageTests)
    endif()

    # The real secret store of this system, under names unique to the run that the tests delete.
    add_executable(PlatformSecretStoreTests
        Tests/SecretStoreTests.cpp
    )

    target_link_libraries(PlatformSecretStoreTests
        PRIVATE
            Engine
            GTest::gtest
            GTest::gtest_main
    )

    ge_set_output_tests(PlatformSecretStoreTests)
    ge_stage_runtime_dependencies(PlatformSecretStoreTests)
    add_test(NAME PlatformSecretStoreTests COMMAND PlatformSecretStoreTests)

    if(APPLE)
        add_executable(PlatformWebViewPageStyleTests Tests/WebViewPageStyleTests_mac.mm)
        target_compile_features(PlatformWebViewPageStyleTests PRIVATE cxx_std_20)
        target_compile_options(PlatformWebViewPageStyleTests PRIVATE -fobjc-arc)
        target_include_directories(PlatformWebViewPageStyleTests PRIVATE Source)
        target_link_libraries(PlatformWebViewPageStyleTests PRIVATE GTest::gtest_main "-framework Cocoa" "-framework WebKit")
        ge_set_output_tests(PlatformWebViewPageStyleTests)
        add_test(NAME PlatformWebViewPageStyleTests COMMAND PlatformWebViewPageStyleTests)
        set_tests_properties(PlatformWebViewPageStyleTests PROPERTIES TIMEOUT 30)
    endif()

    # The web view's parts that need no window and no web engine. The helpers under test live
    # in Source/WebView/ beside the backends.
    if (WIN32)
        add_executable(PlatformWebViewTests
            Tests/WideTextTests.cpp
            Tests/WebViewStateTests.cpp
        )
        target_link_libraries(PlatformWebViewTests
            PRIVATE
                Engine
                GTest::gtest
                GTest::gtest_main
        )
        target_include_directories(PlatformWebViewTests PRIVATE Source)
        ge_set_output_tests(PlatformWebViewTests)
        ge_stage_runtime_dependencies(PlatformWebViewTests)
        add_test(NAME PlatformWebViewTests COMMAND PlatformWebViewTests)
    elseif (TARGET PlatformWebViewGtk)
        # The Linux module drives the same WebViewState; it is compiled into the module, not into
        # libEngine.so, so the suite compiles it too.
        add_executable(PlatformWebViewTests
            Tests/WebViewStateTests.cpp
            Source/WebView/WebViewState.cpp
        )
        target_link_libraries(PlatformWebViewTests PRIVATE GTest::gtest GTest::gtest_main)
        target_include_directories(PlatformWebViewTests PRIVATE Source)
        ge_set_output_tests(PlatformWebViewTests)
        ge_stage_runtime_dependencies(PlatformWebViewTests)
        add_test(NAME PlatformWebViewTests COMMAND PlatformWebViewTests)
    endif()

    # Dependency regression for the Win32 patch carried by cmake/ports/glfw3
    # (active-window ownership in modifier-release polling). It links the same
    # GLFW the engine links and nothing else, so it also proves the staged
    # glfw3.dll is the patched build. MSVC only: the harness turns an access
    # violation inside glfwPollEvents into a failing exit status with SEH.
    if(WIN32 AND MSVC)
        add_executable(GlfwWindowOwnershipTests Tests/GlfwWindowOwnershipTests.cpp)
        target_compile_features(GlfwWindowOwnershipTests PRIVATE cxx_std_20)
        target_compile_definitions(GlfwWindowOwnershipTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(GlfwWindowOwnershipTests PRIVATE glfw User32)
        ge_set_output_tests(GlfwWindowOwnershipTests)
        ge_stage_runtime_dependencies(GlfwWindowOwnershipTests)
        foreach(_case local_modifiers ctrl_keyup no_active non_glfw property_sentinel borrowed_property foreign_glfw)
            add_test(NAME GlfwWindowOwnership.${_case}
                COMMAND GlfwWindowOwnershipTests --case ${_case})
            set_tests_properties(GlfwWindowOwnership.${_case} PROPERTIES
                TIMEOUT 30 RUN_SERIAL TRUE LABELS "Platform;GLFW;Win32;Dependency")
        endforeach()

        # Dependency regression for the Win32 button-coordinates patch in
        # cmake/ports/glfw3, on the same terms as the ownership one above.
        add_executable(GlfwButtonCoordinatesTests Tests/GlfwButtonCoordinatesTests.cpp)
        target_compile_features(GlfwButtonCoordinatesTests PRIVATE cxx_std_20)
        target_compile_definitions(GlfwButtonCoordinatesTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(GlfwButtonCoordinatesTests PRIVATE glfw User32)
        ge_set_output_tests(GlfwButtonCoordinatesTests)
        ge_stage_runtime_dependencies(GlfwButtonCoordinatesTests)
        foreach(_case buttons release_point repeated_position relative_modes)
            add_test(NAME GlfwButtonCoordinates.${_case}
                COMMAND GlfwButtonCoordinatesTests --case ${_case})
            set_tests_properties(GlfwButtonCoordinates.${_case} PROPERTIES
                TIMEOUT 30 RUN_SERIAL TRUE LABELS "Platform;GLFW;Win32;Dependency")
        endforeach()

        # The engine half of that contract: Window's button thunk keeps the
        # point GLFW reported for the press instead of re-querying the cursor.
        add_executable(PlatformWindowButtonTests Tests/WindowButtonPositionTests.cpp)
        target_compile_definitions(PlatformWindowButtonTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(PlatformWindowButtonTests PRIVATE Engine glfw User32 GTest::gtest GTest::gtest_main)
        ge_set_output_tests(PlatformWindowButtonTests)
        ge_stage_runtime_dependencies(PlatformWindowButtonTests)
        add_test(NAME PlatformWindowButtonTests COMMAND PlatformWindowButtonTests)
        set_tests_properties(PlatformWindowButtonTests PROPERTIES RUN_SERIAL TRUE)

        # The calls into the shell of Windows. The system drop target: a window registers it in place of
        # GLFW's drop message, and a fake data object drives its callbacks. No test starts a real system
        # drag. The trash: what becomes of a file that the Recycle Bin does not take.
        add_executable(PlatformFileDropTests Tests/FileDropTargetTests.cpp Tests/TrashTests_Win32.cpp)
        target_include_directories(PlatformFileDropTests PRIVATE Source ${CMAKE_SOURCE_DIR}/Tests) # TestTempDir.h
        target_link_libraries(PlatformFileDropTests PRIVATE Engine glfw User32 ole32 GTest::gtest GTest::gtest_main)
        ge_set_output_tests(PlatformFileDropTests)
        ge_stage_runtime_dependencies(PlatformFileDropTests)
        add_test(NAME PlatformFileDropTests COMMAND PlatformFileDropTests)
        set_tests_properties(PlatformFileDropTests PROPERTIES RUN_SERIAL TRUE)
    endif()
endif()


message(STATUS "Platform: Configured as static library")
