cmake_minimum_required(VERSION 3.20)

project(NativeScripting LANGUAGES CXX)

# Native C++ scripting / hot-reload module: the manager, the file watcher, the RAII
# module handle and the user ABI header.
set(NATIVE_SCRIPTING_SOURCES
    Source/BuildCacheRecord.cpp
    Source/EngineBuildIdentity.cpp
    Source/NativeScriptManager.cpp
    Source/NativeSourceTree.cpp
    Source/ToolchainFingerprint.cpp
    Source/PrebuiltModuleBinaries.cpp
    Source/UserModuleHandle.cpp
    Source/UserProjectGenerator.cpp
    Source/CMakeInvoker.cpp
    Source/SdkManifest.cpp
    Source/MsvcToolchain.cpp
    Source/UserSystemRegistry.cpp
    Source/IdeWorkspaceFiles.cpp
)
# NOTE: GameSDK/Source/UserModuleEntry.cpp is deliberately NOT compiled into the
# engine — it defines the user-module ABI EXPORTS and is compiled into each user
# DLL by the generated user-project build (UserProjectGenerator adds it as a source).

add_library(NativeScripting OBJECT ${NATIVE_SCRIPTING_SOURCES})

target_compile_features(NativeScripting PUBLIC cxx_std_20)

target_include_directories(NativeScripting
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        Source
)

# GE_BUILD_CONFIG is the one source of the engine's configuration name. The engine and the
# editor read it through EngineBuildConfiguration(); _DEBUG and NDEBUG cannot name a configuration.
target_compile_definitions(NativeScripting PRIVATE GE_BUILD_CONFIG="$<CONFIG>")

if(MSVC)
    target_compile_options(NativeScripting PRIVATE /W4)
else()
    target_compile_options(NativeScripting PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Events: header-only multicast event (Events/Event.h) in NativeScriptManager.h.
# Types: UniquePtr/String in the public header.
# Logger: diagnostics (cpp only).
# FileWatcher: exports its own FileWatcher/FileWatcher.h and re-exports
#   Engine/Include, so the manager cpp resolves Assets/FileWatchingService.h
#   and the Engine/Build headers. The FileWatchingService
#   symbols themselves live in the AssetRuntime objects already inside Engine.dll.
# AssetCore: AssetIgnoreRules — the directories a source walk and the generated
#   user project both skip (cpp only; the objects reach the binary via the splice).
# CMAKE_DL_LIBS: dlopen/dlsym on POSIX (empty on Windows).
find_package(nlohmann_json CONFIG REQUIRED)
target_link_libraries(NativeScripting
    PUBLIC
        Events
        Types
    PRIVATE
        AssetCore
        Logger
        FileWatcher
        JobSystem      # WorkStealingThreadPool.h — async build dispatch (cpp only)
        # C12 reload protocol, include-path only (objects reach the binary via
        # the Engine module splice): ECS for the per-load registration stamp,
        # PluginAPI for the registration hold + load-abort purge.
        ECS
        PluginAPI
        # Include-path only, as above: the build lock (FileSystem/ScopedFileLock.h) around the
        # editor's configure.
        FileSystemCore
        # Header-only: the IDE presets (IdeWorkspaceFiles).
        nlohmann_json::nlohmann_json
        ${CMAKE_DL_LIBS}
)
# Platform's process pieces (EnvironmentEdit, PathFolders, FindPrograms) for the cmake launches and the tool
# lookups; the Platform objects link once into Engine.
target_include_directories(NativeScripting PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Modules/Platform/Include)

message(STATUS "NativeScripting: Configured as OBJECT library")

# GePrebuiltStamp — engine-build helper that stamps prebuilt engine-package
# module binaries (Packages.cmake): prints the host toolchain's prebuilt
# platform dir name, the module file name the loader probes in it, and a staged
# SDK's engine-ABI digest. Compiled from the standalone NativeScripting TUs —
# never the whole OBJECT module, whose manager objects need Engine.dll-resident
# symbols — and with the engine's global flags, so its HostToolchainFingerprint
# matches the editor's.
add_executable(GePrebuiltStamp
    Tools/GePrebuiltStampMain.cpp
    Source/BuildCacheRecord.cpp
    Source/EngineBuildIdentity.cpp
    Source/PrebuiltModuleBinaries.cpp
    Source/SdkManifest.cpp
    Source/ToolchainFingerprint.cpp
    # FindPrograms and PathFolders, for the PATH lookups of SdkManifest.cpp.
    ${CMAKE_SOURCE_DIR}/Engine/Modules/Platform/Source/Process.cpp)
set_target_properties(GePrebuiltStamp PROPERTIES UNITY_BUILD OFF FOLDER "Tools")
target_include_directories(GePrebuiltStamp PRIVATE Include Source ${CMAKE_SOURCE_DIR}/Engine/Modules/Platform/Include)
target_compile_definitions(GePrebuiltStamp PRIVATE GE_BUILD_CONFIG="$<CONFIG>")
target_link_libraries(GePrebuiltStamp PRIVATE Types Logger ${CMAKE_DL_LIBS})

# NativeBuildLock: the make program of the generated module projects, staged into SDK/nativescripting.
# It runs Ninja under the module's build lock; the engine's file lock and the standard library only,
# because it runs from the SDK folder, beside no engine DLL.
add_executable(NativeBuildLock Tools/NativeBuildLockMain.cpp)
set_target_properties(NativeBuildLock PROPERTIES UNITY_BUILD OFF FOLDER "Tools")
target_include_directories(NativeBuildLock PRIVATE Include)
target_link_libraries(NativeBuildLock PRIVATE FileSystemObjects Logger Types)
