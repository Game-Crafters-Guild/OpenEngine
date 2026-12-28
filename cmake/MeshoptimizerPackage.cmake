# The mesh simplifier that builds the levels of detail.
#
# The level-of-detail caches hold the library's version in their key, because another version builds other levels
# from the same settings. That version is the installed package's. The vcpkg checkout in dependencies/vcpkg holds a
# copy of the port too, at the version of the checkout's own commit, and no build installs from it.

set(GE_MESHOPTIMIZER_MINIMUM_VERSION "1.3")

# ge_require_meshoptimizer(<version_var>)
#
# Finds the package and returns its version. Stops the configure when the package is missing or older than the
# minimum. The minimum is compared here: the package's version file accepts only an equal version, so
# find_package(meshoptimizer 1.3) refuses every newer release.
function(ge_require_meshoptimizer version_var)
    find_package(meshoptimizer CONFIG REQUIRED)
    if("${meshoptimizer_VERSION}" VERSION_LESS "${GE_MESHOPTIMIZER_MINIMUM_VERSION}")
        message(FATAL_ERROR
            "meshoptimizer ${meshoptimizer_VERSION} is installed, and the levels of detail need "
            "${GE_MESHOPTIMIZER_MINIMUM_VERSION} or later. Set the registry baseline in vcpkg-configuration.json to a "
            "vcpkg commit whose meshoptimizer port is ${GE_MESHOPTIMIZER_MINIMUM_VERSION} or later, then configure "
            "again.")
    endif()
    set(${version_var} "${meshoptimizer_VERSION}" PARENT_SCOPE)
endfunction()
