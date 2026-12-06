cmake_minimum_required(VERSION 3.20)

project(BlockCompression LANGUAGES CXX)

# BlockCompression: the engine's own block codecs, device-free: the BC7 encode (bc7e), decode and
# transparent endpoint repair, and the exact-endpoint BC4. Only Engine and PageStreaming link it.
add_library(BlockCompression OBJECT
    Source/BC4.cpp
    Source/BC7/BC7Decode.cpp
    Source/BC7/BC7Encode.cpp
    Source/BC7/BC7TransparentEndpointRepair.cpp
)

target_compile_features(BlockCompression PUBLIC cxx_std_20)
set_target_properties(BlockCompression PROPERTIES FOLDER "Engine/Modules")

target_include_directories(BlockCompression
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
)

target_link_libraries(BlockCompression PUBLIC Types)

# bc7e (cmake/ports/bc7e, ISPC-compiled), on the hosts the manifest installs it for. The texture
# cook reads GE_BC7_ENCODER to know whether it can encode BC7.
find_package(unofficial-bc7e CONFIG QUIET)
if(TARGET unofficial::bc7e::bc7e)
    target_link_libraries(BlockCompression PRIVATE unofficial::bc7e::bc7e)
    target_compile_definitions(BlockCompression PRIVATE GE_HAVE_BC7E)
    set_target_properties(BlockCompression PROPERTIES GE_BC7_ENCODER ON)
else()
    message(STATUS "bc7e not found: BlockCompression has no BC7 encoder")
endif()

if(MSVC)
    target_compile_options(BlockCompression PRIVATE /W4)
else()
    target_compile_options(BlockCompression PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(BlockCompressionTests
        Tests/BC4Tests.cpp
        Tests/BC7EncodeTests.cpp
        Tests/BC7TransparentEndpointRepairTests.cpp
    )
    target_link_libraries(BlockCompressionTests PRIVATE BlockCompression Types GTest::gtest GTest::gtest_main)
    set_target_properties(BlockCompressionTests PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        FOLDER "Engine/Tests/BlockCompression"
    )
    ge_set_output_tests(BlockCompressionTests)
    ge_stage_runtime_dependencies(BlockCompressionTests)
    add_test(NAME BlockCompressionTests COMMAND BlockCompressionTests)
endif()
