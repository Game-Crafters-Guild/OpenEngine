# TestDiscovery.cmake
#
# ge_discover_tests(<target> [<gtest_discover_tests options>...])
#
# Registers the tests of a GoogleTest program with CTest under the engine's listing limit. CMake has no variable
# for the default of DISCOVERY_TIMEOUT, so each test program calls this function, not gtest_discover_tests.
# The build does not start the program to list its tests. ctest starts it, once after each build. A list that fails
# ends the whole ctest run.

include(GoogleTest)

# A loaded machine can take far more than CMake's default of 5 s to start a test program and list its tests.
set(GE_TEST_LISTING_TIMEOUT_SECONDS 120)
set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)

function(ge_discover_tests target)
    gtest_discover_tests(${target} ${ARGN} DISCOVERY_TIMEOUT ${GE_TEST_LISTING_TIMEOUT_SECONDS})
endfunction()
