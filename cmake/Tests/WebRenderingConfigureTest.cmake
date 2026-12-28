# Configure-time regression test for Engine/Modules/Rendering/CMakeLists.txt under
# Emscripten (threaded and single-threaded, with and without GE_SHADERREFLECT_EXECUTABLE)
# and desktop cross-compile / missing-glslc packaging guards.
foreach(_required REPO_ROOT WORK GENERATOR)
    if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
        message(FATAL_ERROR "WebRenderingConfigureTest: REPO_ROOT, WORK and GENERATOR are required")
    endif()
endforeach()

set(_makeProgramArg "")
if(DEFINED MAKE_PROGRAM AND NOT MAKE_PROGRAM STREQUAL "")
    set(_makeProgramArg "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()

set(_platformArg "")
if(DEFINED GENERATOR_PLATFORM AND NOT GENERATOR_PLATFORM STREQUAL "")
    set(_platformArg "-A" "${GENERATOR_PLATFORM}")
endif()

file(REMOVE_RECURSE "${WORK}")
set(_prefix "${WORK}/prefix")
set(_source "${WORK}/source")
file(MAKE_DIRECTORY
    "${_prefix}/include"
    "${_prefix}/nlohmann_json"
    "${_prefix}/GTest"
    "${_prefix}/glfw3"
    "${_prefix}/unofficial-shaderc"
    "${_prefix}/unofficial-spirv-reflect"
    "${_source}")

file(WRITE "${_prefix}/include/renderdoc_app.h" "/* stub */\n")
file(WRITE "${_prefix}/nlohmann_json/nlohmann_jsonConfig.cmake"
    "if(NOT TARGET nlohmann_json::nlohmann_json)\n"
    "    add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)\n"
    "endif()\n"
    "set(nlohmann_json_FOUND TRUE)\n")
file(WRITE "${_prefix}/GTest/GTestConfig.cmake"
    "if(NOT TARGET GTest::gtest)\n"
    "    add_library(GTest::gtest INTERFACE IMPORTED)\n"
    "endif()\n"
    "if(NOT TARGET GTest::gtest_main)\n"
    "    add_library(GTest::gtest_main INTERFACE IMPORTED)\n"
    "endif()\n"
    "set(GTest_FOUND TRUE)\n")
file(WRITE "${_prefix}/glfw3/glfw3Config.cmake"
    "if(NOT TARGET glfw)\n"
    "    add_library(glfw INTERFACE IMPORTED)\n"
    "endif()\n"
    "set(glfw3_FOUND TRUE)\n")
file(WRITE "${_prefix}/unofficial-shaderc/unofficial-shadercConfig.cmake"
    "if(NOT TARGET unofficial::shaderc::shaderc)\n"
    "    add_library(unofficial::shaderc::shaderc INTERFACE IMPORTED)\n"
    "endif()\n"
    "set(unofficial-shaderc_FOUND TRUE)\n")
file(WRITE "${_prefix}/unofficial-spirv-reflect/unofficial-spirv-reflectConfig.cmake"
    "if(NOT TARGET unofficial::spirv-reflect)\n"
    "    add_library(unofficial::spirv-reflect INTERFACE IMPORTED)\n"
    "endif()\n"
    "set(unofficial-spirv-reflect_FOUND TRUE)\n")

set(_hostShaderReflect "${WORK}/host-shader-reflect")
set(_fakeGlslc "${WORK}/fake-glslc")
file(WRITE "${_hostShaderReflect}" "stub\n")
file(WRITE "${_fakeGlslc}" "stub\n")
file(WRITE "${_source}/stub.cpp" "int geWebRenderingConfigureStub = 0;\n")

file(WRITE "${_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(WebRenderingConfigureCase LANGUAGES CXX)

if(TEST_SIMULATE_EMSCRIPTEN)
    set(EMSCRIPTEN TRUE)
endif()

include("${TEST_REPO_ROOT}/cmake/TestDiscovery.cmake")
include("${TEST_REPO_ROOT}/cmake/OutputLayout.cmake")
include("${TEST_REPO_ROOT}/cmake/GlslcCompiler.cmake")
include("${TEST_REPO_ROOT}/cmake/ParallelCustomCommands.cmake")

if(TEST_SIMULATE_EMSCRIPTEN)
    ge_find_glslc()
    if(NOT GLSLC_EXECUTABLE STREQUAL "")
        message(FATAL_ERROR "ge_find_glslc must leave GLSLC_EXECUTABLE empty under Emscripten")
    endif()
else()
    set(GLSLC_EXECUTABLE "${TEST_GLSLC_EXECUTABLE}")
endif()

foreach(_objTarget Logger Memory Image)
    add_library(${_objTarget} OBJECT "${CMAKE_CURRENT_SOURCE_DIR}/stub.cpp")
endforeach()
foreach(_ifaceTarget Types Mathematics FileSystem FileSystemObjects AssetCore GenerationalVector)
    add_library(${_ifaceTarget} INTERFACE)
endforeach()

add_subdirectory("${TEST_REPO_ROOT}/Engine/Modules/Rendering" rendering)

if(NOT TARGET CompileShaders)
    message(FATAL_ERROR "CompileShaders target must always be defined")
endif()

if(TEST_EXPECT_PACKAGING)
    if(NOT TARGET CompileShaderPkgs)
        message(FATAL_ERROR "Expected CompileShaderPkgs target when glslc and ShaderReflect are available")
    endif()
    get_property(_spvOutputs GLOBAL PROPERTY GE_SHADER_SPV_OUTPUTS)
    foreach(_variant
        markup_glow_ms.frag.spv
        sky_render_fog.frag.spv
        sky_stars_billboard_fog.vert.spv
        ocean_underwater_shadowed.frag.spv
        taa_resolve_upscale_tile.comp.spv
        taa_motion_vectors_skinned8.vert.spv
        shadow_depth_shared_skinned8.vert.spv)
        set(_expectedPath "${CMAKE_BINARY_DIR}/Shaders/${_variant}")
        if(NOT _expectedPath IN_LIST _spvOutputs)
            message(FATAL_ERROR "Missing '${_expectedPath}' from GE_SHADER_SPV_OUTPUTS")
        endif()
    endforeach()
else()
    if(TARGET CompileShaderPkgs)
        message(FATAL_ERROR "CompileShaderPkgs must not be defined without glslc")
    endif()
endif()

if(TEST_EXPECT_NO_SHADERREFLECT_TARGET AND TARGET ShaderReflect)
    message(FATAL_ERROR "ShaderReflect target must not be defined in this configuration")
endif()
]=])

function(run_configure_case caseName)
    set(_buildDir "${WORK}/build-${caseName}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_source}" -B "${_buildDir}"
            -G "${GENERATOR}" ${_platformArg} ${_makeProgramArg}
            "-DCMAKE_PREFIX_PATH=${_prefix}"
            "-DCMAKE_INCLUDE_PATH=${_prefix}/include"
            "-DCMAKE_FIND_PACKAGE_PREFER_CONFIG=ON"
            "-DTEST_REPO_ROOT=${REPO_ROOT}"
            ${ARGN}
        RESULT_VARIABLE _exitCode
        OUTPUT_VARIABLE _stdout
        ERROR_VARIABLE _stderr)
    if(NOT _exitCode EQUAL 0)
        message(FATAL_ERROR "WebRenderingConfigureTest (${caseName}) failed (${_exitCode}):\n${_stdout}\n${_stderr}")
    endif()
endfunction()

# Emscripten threaded, tests on, host ShaderReflect set.
run_configure_case("web-threaded-tests-host-sr"
    -DTEST_SIMULATE_EMSCRIPTEN=ON
    -DGE_WASM_SINGLE_THREAD=OFF
    -DBUILD_TESTING=ON
    "-DGE_SHADERREFLECT_EXECUTABLE=${_hostShaderReflect}"
    -DTEST_EXPECT_PACKAGING=OFF
    -DTEST_EXPECT_NO_SHADERREFLECT_TARGET=ON)

# Emscripten threaded, tests on, no host ShaderReflect.
run_configure_case("web-threaded-tests-no-sr"
    -DTEST_SIMULATE_EMSCRIPTEN=ON
    -DGE_WASM_SINGLE_THREAD=OFF
    -DBUILD_TESTING=ON
    -DTEST_EXPECT_PACKAGING=OFF
    -DTEST_EXPECT_NO_SHADERREFLECT_TARGET=ON)

# Emscripten single-threaded, tests on, host ShaderReflect set.
run_configure_case("web-singlethread-tests-host-sr"
    -DTEST_SIMULATE_EMSCRIPTEN=ON
    -DGE_WASM_SINGLE_THREAD=ON
    -DBUILD_TESTING=ON
    "-DGE_SHADERREFLECT_EXECUTABLE=${_hostShaderReflect}"
    -DTEST_EXPECT_PACKAGING=OFF
    -DTEST_EXPECT_NO_SHADERREFLECT_TARGET=ON)

# Emscripten threaded, tests off, host ShaderReflect set.
run_configure_case("web-threaded-notests-host-sr"
    -DTEST_SIMULATE_EMSCRIPTEN=ON
    -DGE_WASM_SINGLE_THREAD=OFF
    -DBUILD_TESTING=OFF
    "-DGE_SHADERREFLECT_EXECUTABLE=${_hostShaderReflect}"
    -DTEST_EXPECT_PACKAGING=OFF
    -DTEST_EXPECT_NO_SHADERREFLECT_TARGET=ON)

# Desktop cross-compile: glslc plus host ShaderReflect must package and compile all variants.
run_configure_case("desktop-cross-host-sr"
    -DTEST_SIMULATE_EMSCRIPTEN=OFF
    -DBUILD_TESTING=ON
    -DRENDERING_BUILD_VULKAN=OFF
    -DRENDERING_BUILD_METAL=OFF
    -DRENDERING_BUILD_WEBGPU=OFF
    "-DTEST_GLSLC_EXECUTABLE=${_fakeGlslc}"
    "-DGE_SHADERREFLECT_EXECUTABLE=${_hostShaderReflect}"
    -DTEST_EXPECT_PACKAGING=ON
    -DTEST_EXPECT_NO_SHADERREFLECT_TARGET=ON)

# Desktop without glslc: host ShaderReflect must not enter packaging or call ge_compile_shader.
run_configure_case("desktop-no-glslc-host-sr"
    -DTEST_SIMULATE_EMSCRIPTEN=OFF
    -DBUILD_TESTING=ON
    -DRENDERING_BUILD_VULKAN=OFF
    -DRENDERING_BUILD_METAL=OFF
    -DRENDERING_BUILD_WEBGPU=OFF
    "-DTEST_GLSLC_EXECUTABLE="
    "-DGE_SHADERREFLECT_EXECUTABLE=${_hostShaderReflect}"
    -DTEST_EXPECT_PACKAGING=OFF
    -DTEST_EXPECT_NO_SHADERREFLECT_TARGET=ON)

file(REMOVE_RECURSE "${WORK}")
message(STATUS "WebRenderingConfigureTest: passed (6 cases)")
