# GameEngine overlay of vcpkg's joltphysics port. It differs from the upstream port in four ways:
# 1. A static library only (vcpkg_check_linkage). Upstream also builds a shared library and adds
#    its defines to Core.h.
# 2. -DDOUBLE_PRECISION=ON in both variants. Body positions are doubles (RVec3 = DVec3), and the
#    exported JoltConfig.cmake defines JPH_DOUBLE_PRECISION for every consumer.
# 3. WINDOWS_USE_MSBUILD. Jolt.cmake selects /arch and exports the JPH_USE_* defines only for a
#    Visual Studio generator. The library and the engine (/arch:AVX2) must agree on JPH_USE_AVX,
#    because it selects how a DVec3 argument passes (by value or by reference).
# 4. -DFLOATING_POINT_EXCEPTIONS_ENABLED=OFF in the Release build only.
# Jolt's upstream defaults this ON for MSVC Debug+Release, which installs SSE FP exception
# traps inside Jolt's .cpp scope guards (baked into the compiled .lib). That costs per-frame
# time in physics-active scenes even in optimized builds. Only meaningful on MSVC; no-op on
# Linux/macOS where Jolt's FPE path is compiler-gated to MSVC anyway (Jolt.cmake).
#
# Scope: Release variant only (OPTIONS_RELEASE). Debug variant keeps FPE to preserve the
# strict-safety behavior of the Debug config. GameEngine's DebugFast/RelWithDebInfo/Release
# configs consume the Release variant, so they pick up FPE-free Jolt.
#
# This port can be ahead of upstream vcpkg. When upstream reaches this version, compare the two
# recipes and keep only the four differences above.

vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO jrouwe/JoltPhysics
    REF "v${VERSION}"
    SHA512 bacc3bba8b91f63c5e18c2fb1eb9e56b3d301214cf465c30ceca8995aeb016a24e8fcfc9d3f52f6458e03727707b14438b40127acb348b22b3ebd780623ec5f2
    HEAD_REF master
)

string(COMPARE EQUAL "${VCPKG_CRT_LINKAGE}" "static" USE_STATIC_CRT)

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        debugrenderer       DEBUG_RENDERER_IN_DEBUG_AND_RELEASE
        profiler            PROFILER_IN_DEBUG_AND_RELEASE
        rtti                CPP_RTTI_ENABLED
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}/Build"
    WINDOWS_USE_MSBUILD
    OPTIONS
        -DTARGET_UNIT_TESTS=OFF
        -DTARGET_HELLO_WORLD=OFF
        -DTARGET_PERFORMANCE_TEST=OFF
        -DTARGET_SAMPLES=OFF
        -DTARGET_VIEWER=OFF
        -DCROSS_PLATFORM_DETERMINISTIC=OFF
        -DINTERPROCEDURAL_OPTIMIZATION=OFF
        -DUSE_STATIC_MSVC_RUNTIME_LIBRARY=${USE_STATIC_CRT}
        -DENABLE_ALL_WARNINGS=OFF
        -DOVERRIDE_CXX_FLAGS=OFF
        -DJPH_USE_DX12=OFF
        -DJPH_USE_VK=OFF
        -DJPH_USE_MTL=OFF
        -DDOUBLE_PRECISION=ON
        ${FEATURE_OPTIONS}
    OPTIONS_RELEASE
        -DGENERATE_DEBUG_SYMBOLS=OFF
        -DFLOATING_POINT_EXCEPTIONS_ENABLED=OFF
)

vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_cmake_config_fixup(PACKAGE_NAME Jolt CONFIG_PATH "lib/cmake/Jolt")

# Re-add JPH_FLOATING_POINT_EXCEPTIONS_ENABLED for MSVC Debug consumers only.
# vcpkg_cmake_config_fixup canonicalizes the exported JoltConfig.cmake from the
# Release configure output. Because we passed FLOATING_POINT_EXCEPTIONS_ENABLED=OFF
# in OPTIONS_RELEASE, the exported config has no FPE define for any consumer, but on
# MSVC the Debug variant Jolt.lib was still built with FPE on (we only changed the
# Release variant). That mismatch trips Jolt's runtime version_id check at
# JPH::RegisterTypes. Gate the injected define on CXX_COMPILER_ID:MSVC because Jolt's
# own lib-side FPE is gated on MSVC in Jolt.cmake — on clang/gcc, neither variant
# of Jolt.a defines FPE internally, so we must not add it consumer-side either.
file(APPEND "${CURRENT_PACKAGES_DIR}/share/Jolt/JoltConfig.cmake"
"\n# Overlay-injected: per-config FPE define to match per-variant Jolt.lib FPE state.\n# MSVC-only: Jolt's lib-side FPE is gated on MSVC in Jolt.cmake.\nset_property(TARGET Jolt::Jolt APPEND PROPERTY INTERFACE_COMPILE_DEFINITIONS\n    \"$<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:MSVC>>:JPH_FLOATING_POINT_EXCEPTIONS_ENABLED>\")\n")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
