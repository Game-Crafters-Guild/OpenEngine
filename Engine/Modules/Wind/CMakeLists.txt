cmake_minimum_required(VERSION 3.20)

project(Wind LANGUAGES CXX)

# The scene wind without the ECS: its settings, the gust function, the local frame on a flat world and on
# a planet, and the query every CPU reader of wind takes.
add_library(Wind OBJECT
    Source/WindFrame.cpp
    Source/WindQuery.cpp
    Source/WindSettings.cpp
)

target_compile_features(Wind PUBLIC cxx_std_20)

target_include_directories(Wind
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
)

target_link_libraries(Wind
    PUBLIC
        Types
        Mathematics
    PRIVATE
        Noise
)

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    # The gust block of the shipped shader, compiled into the suite as C++ (CBTTerrain/Tests/GlslShim.h),
    # so the equality test runs the shader's own source. A missing marker fails the extraction.
    set(WIND_GUST_GLSL ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/wind_gust.glsl)
    set(WIND_GLSL_SHIM_DIR ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Tests)
    set(WIND_GUST_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/WindGustExtracted.h)
    add_custom_command(
        OUTPUT ${WIND_GUST_HEADER}
        COMMAND ${CMAKE_COMMAND} -DSRC=${WIND_GUST_GLSL}
                                 -DOUT=${WIND_GUST_HEADER}
                                 "-DBEGIN_MARKER=// GE_SHARED_WIND_GUST_BEGIN"
                                 "-DEND_MARKER=// GE_SHARED_WIND_GUST_END"
                                 -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
        DEPENDS ${WIND_GUST_GLSL} ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
        COMMENT "Extracting the gust function from wind_gust.glsl"
        VERBATIM)

    add_executable(WindTests
        Tests/WindFrameTests.cpp
        Tests/WindGustTests.cpp
        Tests/WindQueryTests.cpp
        ${WIND_GUST_HEADER}
    )
    target_include_directories(WindTests PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/generated
        ${WIND_GLSL_SHIM_DIR}
        # WindGust.h, the gust function the equality test calls.
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
    )
    target_link_libraries(WindTests PRIVATE Wind Noise GTest::gtest GTest::gtest_main)
    set_target_properties(WindTests PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        FOLDER "Engine/Tests/Wind"
    )
    ge_set_output_tests(WindTests)
    ge_stage_runtime_dependencies(WindTests)
    add_test(NAME WindTests COMMAND WindTests)
endif()
