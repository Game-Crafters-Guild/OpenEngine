find_package(GTest QUIET)
if(NOT GTest_FOUND)
    message(STATUS "GTest not found, skipping Mathematics tests")
    return()
endif()

add_executable(MathematicsTests
    AngleTests.cpp
    BezierCurveTests.cpp
    CubeFacesTests.cpp
    CurveEvaluationTests.cpp
    Float8Tests.cpp
    GeometryTests.cpp
    MathInterpolationTests.cpp
    QuaternionTests.cpp
    RayTests.cpp
    RectTests.cpp
    RectIntTests.cpp
    TriangulationTests.cpp
    Matrix3x3AffineTests.cpp
    Matrix3x3LinearTests.cpp
    Matrix4x4Tests.cpp
    MulAddTests.cpp
    TranscendentalTests.cpp
    Uint32x8Tests.cpp
    Vector3IntTests.cpp
    Vector3Tests.cpp
    Vector3F64Tests.cpp
    VectorComponentTests.cpp
    WorldBoundsTests.cpp
    WorldPositionTests.cpp
    YawRotationTests.cpp
)

target_link_libraries(MathematicsTests
    PRIVATE
        Mathematics
        Types
        GTest::gtest
        GTest::gtest_main
)

set_target_properties(MathematicsTests PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    FOLDER "Mathematics/Tests"
)

ge_set_output_tests(MathematicsTests)
ge_stage_runtime_dependencies(MathematicsTests)

add_test(NAME MathematicsTests COMMAND MathematicsTests)
set_tests_properties(MathematicsTests PROPERTIES
    TIMEOUT 30
    LABELS "Mathematics;Unit"
)
