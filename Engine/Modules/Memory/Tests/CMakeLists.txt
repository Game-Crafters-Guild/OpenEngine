# The Memory module's own suites. Both receive the allocation hook and the Testing headers
# as test executables (cmake/AllocationHook.cmake).

find_package(GTest REQUIRED)

# The counter and its windows, the stats registry, the arena, the object pool, the range allocator,
# scratch scopes, the frame-joined bit and frame memory,
# over the Memory module's own copy of each. JobSystem gives the Process window a real worker to
# fork onto, and scratch scopes the pool's ways of nesting bodies on one thread.
add_executable(MemoryTests
    AllocationCountScopeTests.cpp
    AllocationSiteTagTests.cpp
    ArenaImagePinTests.cpp
    ArenaTests.cpp
    ArenaUseTests.cpp
    FrameJoinedScopeTests.cpp
    FrameMemoryTests.cpp
    ObjectPoolTests.cpp
    ObjectPoolUseTests.cpp
    ProcessLifetimeNameTests.cpp
    RangeAllocatorTests.cpp
    ScopedAllocationFaultTests.cpp
    ScopedAllocationRecordTests.cpp
    ScratchScopeTests.cpp
    TrackedBytesTests.cpp
)
target_compile_features(MemoryTests PRIVATE cxx_std_20)
target_link_libraries(MemoryTests PRIVATE Memory JobSystem Logger GTest::gtest GTest::gtest_main)
if(APPLE)
    # Unhooked external shared library modeling a GPU driver or third-party dylib on macOS.
    add_library(MemoryExternalAllocProbe SHARED AllocationCounterExternalProbe.cpp)
    target_compile_features(MemoryExternalAllocProbe PRIVATE cxx_std_20)
    target_link_libraries(MemoryTests PRIVATE MemoryExternalAllocProbe)
    target_sources(MemoryTests PRIVATE AllocationCounterCallerImageTests.cpp)
endif()
ge_set_output_tests(MemoryTests)
ge_stage_runtime_dependencies(MemoryTests)
add_test(NAME MemoryTests COMMAND $<TARGET_FILE:MemoryTests>)

# Engine's allocations, counted from a test executable, against Memory::Testing::kEngineAllocationsCounted.
# Registered in every configuration: where Engine.dll has no hook (Windows Release), the test checks
# that the count reads 0 and that the shared constant says so.
add_executable(EngineAllocationHookTests EngineAllocationHookTests.cpp)
target_compile_features(EngineAllocationHookTests PRIVATE cxx_std_20)
target_link_libraries(EngineAllocationHookTests PRIVATE Engine GTest::gtest GTest::gtest_main)
ge_set_output_tests(EngineAllocationHookTests)
ge_stage_runtime_dependencies(EngineAllocationHookTests)
add_test(NAME EngineAllocationHookTests COMMAND $<TARGET_FILE:EngineAllocationHookTests>)

# cmake/EngineModuleDuplicationCheck.cmake, run by configuring a scratch project with this
# build's generator and compiler: an executable linking Engine that also links a module Engine
# contains, splices its objects, or links an INTERFACE library that splices them is refused
# with the fix, and one linking Engine alone configures.
set(_ge_probe_source "${CMAKE_CURRENT_SOURCE_DIR}/EngineModuleDuplicationProbe")
set(_ge_probe_arguments
    -S "${_ge_probe_source}"
    -G "${CMAKE_GENERATOR}"
    "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DGE_SOURCE_DIR=${CMAKE_SOURCE_DIR}")
if(CMAKE_GENERATOR_PLATFORM)
    list(APPEND _ge_probe_arguments -A "${CMAKE_GENERATOR_PLATFORM}")
endif()
if(CMAKE_MAKE_PROGRAM)
    list(APPEND _ge_probe_arguments "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}")
endif()
add_test(NAME EngineModuleDuplicationCheck.RefusesAnExecutableLinkingEngineAndUI
    COMMAND ${CMAKE_COMMAND} ${_ge_probe_arguments}
        -B "${CMAKE_CURRENT_BINARY_DIR}/EngineModuleDuplicationProbe-UIBesideEngine"
        -DPROBE_CARRY_UI=Link)
set_tests_properties(EngineModuleDuplicationCheck.RefusesAnExecutableLinkingEngineAndUI PROPERTIES
    PASS_REGULAR_EXPRESSION "Probe links Engine and UI.*Link Engine alone")
add_test(NAME EngineModuleDuplicationCheck.RefusesAnExecutableSplicingUIObjects
    COMMAND ${CMAKE_COMMAND} ${_ge_probe_arguments}
        -B "${CMAKE_CURRENT_BINARY_DIR}/EngineModuleDuplicationProbe-UISplicedBesideEngine"
        -DPROBE_CARRY_UI=Splice)
set_tests_properties(EngineModuleDuplicationCheck.RefusesAnExecutableSplicingUIObjects PROPERTIES
    PASS_REGULAR_EXPRESSION "Probe links Engine and UI.*Link Engine alone")
add_test(NAME EngineModuleDuplicationCheck.RefusesAnInterfaceLibraryCarryingUIObjects
    COMMAND ${CMAKE_COMMAND} ${_ge_probe_arguments}
        -B "${CMAKE_CURRENT_BINARY_DIR}/EngineModuleDuplicationProbe-UIObjectsBesideEngine"
        -DPROBE_CARRY_UI=InterfaceSplice)
set_tests_properties(EngineModuleDuplicationCheck.RefusesAnInterfaceLibraryCarryingUIObjects PROPERTIES
    PASS_REGULAR_EXPRESSION "Probe links Engine and UI.*Link Engine alone")
add_test(NAME EngineModuleDuplicationCheck.AcceptsAnExecutableLinkingEngineAlone
    COMMAND ${CMAKE_COMMAND} ${_ge_probe_arguments}
        -B "${CMAKE_CURRENT_BINARY_DIR}/EngineModuleDuplicationProbe-EngineAlone"
        -DPROBE_CARRY_UI=None)
