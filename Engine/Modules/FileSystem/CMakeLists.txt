cmake_minimum_required(VERSION 3.20)

project(FileSystem LANGUAGES CXX)

# File copying, publication, the advisory file lock, the shared-mode reader, a file's identity and facts
# and the content archive, on the standard library, Logger, Types and the header-only Platform process
# identity and sleep. Native copies keep permissions through the platform's copy_file; the browser
# streams and publishes without a rename.
set(FILESYSTEM_CORE_SOURCES
    Source/ContentArchive/ContentArchive.cpp
    Source/ContentArchive/ContentArchiveWriter.cpp
    Source/Content/ContentSources.cpp
    Source/FileIdentity.cpp
    Source/FileOpenRecorder.cpp
    Source/FileSystem.cpp
    Source/RenameWithRetry.cpp
    Source/NoFileIoScope.cpp
    Source/SharedFileRead.cpp
)
if(EMSCRIPTEN)
    list(APPEND FILESYSTEM_CORE_SOURCES Source/FileSystemCore_Web.cpp Source/ScopedFileLock_Web.cpp)
else()
    list(APPEND FILESYSTEM_CORE_SOURCES Source/FileSystemCore_Native.cpp Source/ScopedFileLock_Native.cpp)
endif()

add_library(FileSystemCore OBJECT ${FILESYSTEM_CORE_SOURCES})
target_compile_features(FileSystemCore PUBLIC cxx_std_20)
# Engine/Include for Platform/Thread.h: SharedFileRead waits between open retries with
# Platform::SleepPrecise. PRIVATE: no FileSystem header includes it.
target_include_directories(FileSystemCore
    PUBLIC ${CMAKE_SOURCE_DIR}/Engine/Modules/FileSystem/Include
    PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Modules/Platform/Include ${CMAKE_SOURCE_DIR}/Engine/Include)
# Types: SharedFileRead.h takes a ByteBuffer and the engine's integer aliases.
target_link_libraries(FileSystemCore PUBLIC Logger Types)

# Tree removal and the project-library root differ by platform: the browser
# build deletes OPFS entries with the browser's own API and confines projects
# to the persistent mount; native removes on a JobSystem channel's blocking
# thread (TreeRemoval) and lets the user choose where projects live.
if(EMSCRIPTEN)
    set(FILESYSTEM_SOURCES Source/FileSystem_Web.cpp Source/OrphanedTemporaryFiles.cpp Source/TreeRemoval_Web.cpp)
else()
    set(FILESYSTEM_SOURCES Source/FileSystem_Native.cpp Source/OrphanedTemporaryFiles.cpp Source/TreeRemoval_Native.cpp)
endif()
# The read queue: file reads on the "File reads" channel's blocking threads, on every platform.
list(APPEND FILESYSTEM_SOURCES Source/FileReadQueue.cpp)

add_library(FileSystem OBJECT ${FILESYSTEM_SOURCES})

# OBJECT libraries pass no objects through a link: an executable that links AssetCore, Rendering,
# Pathfinding or a platform provider without the engine links this target for the core objects and
# their include directory. Core only: the rest needs JobSystem and Platform. Engine.dll must not link it.
add_library(FileSystemObjects INTERFACE)
target_link_libraries(FileSystemObjects INTERFACE FileSystemCore)
target_sources(FileSystemObjects INTERFACE $<TARGET_OBJECTS:FileSystemCore>)

target_compile_features(FileSystem PUBLIC cxx_std_20)

target_include_directories(FileSystem
    PUBLIC
        ${CMAKE_SOURCE_DIR}/Engine/Modules/FileSystem/Include
    PRIVATE
        Source
)

target_link_libraries(FileSystem
    PUBLIC Logger FileSystemCore
    PRIVATE JobSystem Platform
)

if(MSVC)
    target_compile_options(FileSystem PRIVATE /W4)
else()
    target_compile_options(FileSystem PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(BUILD_TESTING)
    find_package(GTest REQUIRED)

    add_executable(FileSystemTests
        Tests/ContentArchiveTests.cpp
        Tests/ContentSourcesTests.cpp
        Tests/FileSystemTests.cpp
        Tests/FileOpenRecorderTests.cpp
        Tests/FileReadQueueTests.cpp
        Tests/ScopedFileLockHeaderTests.cpp
        Tests/NoFileIoScopeTests.cpp
        ${CMAKE_SOURCE_DIR}/Tests/ScopedFileRangeHold.cpp
    )
    target_include_directories(FileSystemTests PRIVATE ${CMAKE_SOURCE_DIR}/Tests) # ScopedFileRangeHold.h, TestTempDir.h
    # The header check compiles alone: in a unity batch, a file before it can include <windows.h>.
    set_source_files_properties(Tests/ScopedFileLockHeaderTests.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)

    # Modules are OBJECT libs aggregated into Engine.dll; link Engine to
    # resolve module symbols via the import lib (same pattern as Platform).
    target_link_libraries(FileSystemTests
        PRIVATE
            Engine
            PlatformTestSupport
            GTest::gtest
            GTest::gtest_main
    )

    ge_set_output_tests(FileSystemTests)
    ge_stage_runtime_dependencies(FileSystemTests)
    add_test(NAME FileSystemTests COMMAND FileSystemTests)
endif()

message(STATUS "FileSystem: Configured as static library")
