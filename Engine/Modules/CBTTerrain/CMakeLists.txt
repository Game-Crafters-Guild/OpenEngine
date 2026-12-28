cmake_minimum_required(VERSION 3.20)

project(CBTTerrain LANGUAGES CXX)
ge_run_custom_commands_side_by_side()

# ---------------------------------------------------------------------------
# Library
# ---------------------------------------------------------------------------
add_library(CBTTerrain OBJECT
    Source/CBTKernelSet.cpp
    Source/CBTResources.cpp
    Source/CBTInstance.cpp
    Source/TerrainHorizonGrid.cpp
    Source/CBTUpdateNode.cpp
    Source/CBTUpdateRestGate.cpp
    Source/CBTActivityReadback.cpp
    Source/CBTTreeAudit.cpp
    Source/TerrainShadowGrid.cpp
    Source/GITerrainClipmap.cpp
    Source/GIWaterPlaneList.cpp
    Source/CBTPlanetRelief.cpp
)

target_compile_features(CBTTerrain PUBLIC cxx_std_20)

target_include_directories(CBTTerrain
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
)

target_link_libraries(CBTTerrain
    PUBLIC
        GameEngineRendering
        Logger
        Types
        Mathematics
    PRIVATE
        AssetCore
)

# ---------------------------------------------------------------------------
# Shader compilation: cbt_kernels.comp -> ${CMAKE_BINARY_DIR}/Shaders/*.spv
# ---------------------------------------------------------------------------
# int64 storage + spec constants target Vulkan 1.3 / SPIR-V 1.6 (matches the
# engine's device). spirv-val runs explicitly to catch the findMSB(u64) trap
# (plan §9) before the SPIR-V ever reaches a pipeline. GLSLC_EXECUTABLE and
# SPIRV_VAL_EXECUTABLE come from the top level (cmake/GlslcCompiler.cmake).

# The sources sit under Shaders/CBT so the repo layout MIRRORS the staged layout
# (Assets/Shaders/CBT): material documents name their surface as 'CBT/cbt_surface.glsl',
# and every resolver — runtime and offline cook alike — joins a root with that whole
# path. A flat Shaders/ resolved at runtime only because staging reshaped it.
set(CBT_SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/Shaders/CBT)
# The renderer's shared includes (Includes/frustum_tests.glsl, Ocean/ocean_seabed_cover.glsl), as the runtime and the
# web cook resolve them.
set(CBT_RENDERING_SHADER_DIR ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders)
set(CBT_SHADER_OUTPUT_DIR ${CMAKE_BINARY_DIR}/Shaders)
file(MAKE_DIRECTORY ${CBT_SHADER_OUTPUT_DIR})

if(GLSLC_EXECUTABLE)
    set(CBT_KERNELS_SRC ${CBT_SHADER_DIR}/cbt_kernels.comp)
    set(CBT_KERNELS_SPV ${CBT_SHADER_OUTPUT_DIR}/cbt_kernels.comp.spv)
    set(CBT_KERNELS_INCLUDES ${CBT_SHADER_DIR}/cbt_layout.glsl ${CBT_SHADER_DIR}/cbt_domain.glsl
        ${CBT_SHADER_DIR}/cbt_atlas.glsl ${CBT_SHADER_DIR}/cbt_deep_decode.glsl
        ${CBT_SHADER_DIR}/cbt_page.glsl ${CBT_SHADER_DIR}/cbt_height_chain.glsl
        ${CBT_SHADER_DIR}/cbt_planar_demand.glsl ${CBT_SHADER_DIR}/cbt_world_frame.glsl
        ${CBT_RENDERING_SHADER_DIR}/Includes/frustum_tests.glsl
        ${CBT_RENDERING_SHADER_DIR}/Includes/page_table_entry.glsl
        ${CBT_RENDERING_SHADER_DIR}/Ocean/ocean_seabed_cover.glsl)

    set(_CBT_COMPILE_COMMANDS
        COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 --target-spv=spv1.6
                -I ${CBT_SHADER_DIR} -I ${CBT_RENDERING_SHADER_DIR} ${CBT_KERNELS_SRC} -o ${CBT_KERNELS_SPV})
    if(SPIRV_VAL_EXECUTABLE)
        list(APPEND _CBT_COMPILE_COMMANDS
            COMMAND ${SPIRV_VAL_EXECUTABLE} --target-env vulkan1.3 ${CBT_KERNELS_SPV})
        message(STATUS "CBTTerrain: spirv-val enabled (${SPIRV_VAL_EXECUTABLE})")
    else()
        message(STATUS "CBTTerrain: spirv-val not found; relying on glslc validation")
    endif()

    add_custom_command(
        OUTPUT ${CBT_KERNELS_SPV}
        ${_CBT_COMPILE_COMMANDS}
        DEPENDS ${CBT_KERNELS_SRC} ${CBT_KERNELS_INCLUDES}
        COMMENT "Compiling + validating CBT compute kernels: cbt_kernels.comp"
        VERBATIM
    )
    # The narrow-heap arm (GE_CBT_HEAP32) as a desktop Vulkan blob, spec-constant kernel
    # select intact. CBTKernelSet loads it on a device without 64-bit integers (the Editor
    # and the Player stage it beside cbt_kernels.comp.spv), and the golden decode oracles
    # run it as the SAME arm the web cook compiles to WGSL.
    set(CBT_KERNELS_HEAP32_SPV ${CBT_SHADER_OUTPUT_DIR}/cbt_kernels_heap32.comp.spv)
    set(_CBT_COMPILE_HEAP32_COMMANDS
        COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 --target-spv=spv1.6
                -DGE_CBT_HEAP32 -I ${CBT_SHADER_DIR} -I ${CBT_RENDERING_SHADER_DIR} ${CBT_KERNELS_SRC}
                -o ${CBT_KERNELS_HEAP32_SPV})
    if(SPIRV_VAL_EXECUTABLE)
        list(APPEND _CBT_COMPILE_HEAP32_COMMANDS
            COMMAND ${SPIRV_VAL_EXECUTABLE} --target-env vulkan1.3 ${CBT_KERNELS_HEAP32_SPV})
    endif()
    add_custom_command(
        OUTPUT ${CBT_KERNELS_HEAP32_SPV}
        ${_CBT_COMPILE_HEAP32_COMMANDS}
        DEPENDS ${CBT_KERNELS_SRC} ${CBT_KERNELS_INCLUDES}
        COMMENT "Compiling + validating CBT compute kernels (heap32 arm): cbt_kernels.comp"
        VERBATIM
    )
    add_custom_target(CBTCompileShaders ALL DEPENDS ${CBT_KERNELS_SPV} ${CBT_KERNELS_HEAP32_SPV})
    add_dependencies(CBTTerrain CBTCompileShaders)
    # The CBT terrain declare and GI reference tests stage these kernels next to their executables.
    if(TARGET RenderPipelineDeclareTests)
        add_dependencies(RenderPipelineDeclareTests CBTCompileShaders)
    endif()
    if(TARGET EngineRenderServicesTests)
        add_dependencies(EngineRenderServicesTests CBTCompileShaders)
    endif()
else()
    message(WARNING "CBTTerrain: glslc not found - CBT kernels will not be compiled")
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(BUILD_TESTING)
    find_package(GTest CONFIG QUIET)
    if(NOT GTest_FOUND AND TARGET GTest::gtest)
        set(GTest_FOUND TRUE)
    endif()
    if(GTest_FOUND OR TARGET GTest::gtest)
        # The test executables below compile marked blocks of the shipped terrain shaders
        # as C++ (Tests/GlslShim.h). A missing or reordered marker fails extraction so a
        # test cannot pass without exercising the shipped shader code.
        # Extracted from the SHARED albedo include rather than from cbt_surface.glsl: the ground
        # surface and the grass surface both include it, so this is the one copy either of them
        # executes — the same reason the blend selection below is extracted from its include.
        set(TERRAIN_MATERIAL_ALBEDO_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/terrain_material_albedo.glsl)
        set(CBT_HEX_LATTICE_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTHexLatticeExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_HEX_LATTICE_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${TERRAIN_MATERIAL_ALBEDO_GLSL}
                                     -DOUT=${CBT_HEX_LATTICE_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_HEX_LATTICE_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_HEX_LATTICE_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${TERRAIN_MATERIAL_ALBEDO_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the shared hex lattice from terrain_material_albedo.glsl"
            VERBATIM)
        set(CBT_VARIATION_CELL_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTVariationCellExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_VARIATION_CELL_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${TERRAIN_MATERIAL_ALBEDO_GLSL}
                                     -DOUT=${CBT_VARIATION_CELL_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_VARIATION_CELL_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_VARIATION_CELL_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${TERRAIN_MATERIAL_ALBEDO_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the shared variation cell from terrain_material_albedo.glsl"
            VERBATIM)

        # The per-fragment material selection: the weight floor, the duplicate-role fold and the
        # top-K rank + renormalize. Pure weight arithmetic with no samplers, so it runs on the host.
        #
        # Extracted from the SHARED include rather than from cbt_surface.glsl: the ground surface and
        # the grass surface both include it, so this is the one copy either of them executes.
        set(TERRAIN_BLEND_RESOLVE_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/terrain_blend_resolve.glsl)
        set(CBT_BLEND_SELECTION_HEADER
            ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTBlendSelectionExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_BLEND_SELECTION_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${TERRAIN_BLEND_RESOLVE_GLSL}
                                     -DOUT=${CBT_BLEND_SELECTION_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_BLEND_SELECTION_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_BLEND_SELECTION_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${TERRAIN_BLEND_RESOLVE_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the blend selection from terrain_blend_resolve.glsl"
            VERBATIM)

        # The tangent-normal decode and the per-projection strength application — the two halves of
        # the terrain normal SIGN, which nothing but a runtime A/B could check before this. The
        # texture tap deliberately stays outside both blocks, which is what leaves them pure enough
        # to run on the host.
        set(SURFACE_IO_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/surface_io.glsl)
        set(CBT_TANGENT_DECODE_HEADER
            ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTTangentNormalDecodeExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_TANGENT_DECODE_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${SURFACE_IO_GLSL}
                                     -DOUT=${CBT_TANGENT_DECODE_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_DECODE_TANGENT_NORMAL_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_DECODE_TANGENT_NORMAL_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${SURFACE_IO_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the tangent normal decode from surface_io.glsl"
            VERBATIM)

        set(CBT_PROJ_NORMAL_HEADER
            ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTProjNormalFromSampleExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_PROJ_NORMAL_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_surface.glsl
                                     -DOUT=${CBT_PROJ_NORMAL_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_PROJ_NORMAL_FROM_SAMPLE_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_PROJ_NORMAL_FROM_SAMPLE_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_surface.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the projection normal decode from cbt_surface.glsl"
            VERBATIM)

        # The shading normal of a steep face: the map normal against the height normal.
        set(CBT_STEEP_FACE_NORMAL_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTSteepFaceNormalExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_STEEP_FACE_NORMAL_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_surface.glsl
                                     -DOUT=${CBT_STEEP_FACE_NORMAL_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_STEEP_FACE_NORMAL_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_STEEP_FACE_NORMAL_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_surface.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the steep-face normal from cbt_surface.glsl"
            VERBATIM)

        # The texel of the level-0 terrain normal maps and the normal a filtered read of it gives (cbt_atlas.glsl).
        set(CBT_TERRAIN_NORMAL_TEXEL_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTTerrainNormalTexelExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_TERRAIN_NORMAL_TEXEL_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_atlas.glsl
                                     -DOUT=${CBT_TERRAIN_NORMAL_TEXEL_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_TERRAIN_NORMAL_TEXEL_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_TERRAIN_NORMAL_TEXEL_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_atlas.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the terrain normal texel from cbt_atlas.glsl"
            VERBATIM)

        # The instance flags the terrain draw hands the fragment's receive-shadows gate.
        set(CBT_INSTANCE_FLAGS_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTInstanceFlagsExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_INSTANCE_FLAGS_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_vertex_modifier.glsl
                                     -DOUT=${CBT_INSTANCE_FLAGS_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_CBT_INSTANCE_FLAGS_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_CBT_INSTANCE_FLAGS_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_vertex_modifier.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the instance flags from cbt_vertex_modifier.glsl"
            VERBATIM)

        # The corner order the terrain draw takes from each facet, which sets the facing the rasterizer sees.
        set(CBT_DRAWN_CORNER_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTDrawnCornerExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_DRAWN_CORNER_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_vertex_modifier.glsl
                                     -DOUT=${CBT_DRAWN_CORNER_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_CBT_DRAWN_CORNER_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_CBT_DRAWN_CORNER_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_vertex_modifier.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the drawn corner order from cbt_vertex_modifier.glsl"
            VERBATIM)

        # The terrain's sun-space clearance map: the shared block the bake kernel and both shading
        # callers compile (the scan step, the per-sample caster, the receiver's lookup).
        set(TERRAIN_SHADOW_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/terrain_shadow.glsl)
        set(CBT_TERRAIN_SHADOW_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/TerrainShadowExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_TERRAIN_SHADOW_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${TERRAIN_SHADOW_GLSL}
                                     -DOUT=${CBT_TERRAIN_SHADOW_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_TERRAIN_SHADOW_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_TERRAIN_SHADOW_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${TERRAIN_SHADOW_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the terrain shadow block from terrain_shadow.glsl"
            VERBATIM)

        # Nested terrain horizon sky-visibility block shared by CPU tests and GPU shaders.
        set(TERRAIN_SKY_VIS_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/terrain_sky_visibility.glsl)
        set(CBT_TERRAIN_SKY_VIS_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/TerrainSkyVisibilityExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_TERRAIN_SKY_VIS_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${TERRAIN_SKY_VIS_GLSL}
                                     -DOUT=${CBT_TERRAIN_SKY_VIS_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_TERRAIN_SKY_VIS_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_TERRAIN_SKY_VIS_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${TERRAIN_SKY_VIS_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the terrain sky visibility block from terrain_sky_visibility.glsl"
            VERBATIM)

        # The draw's prefiltered height chain: its addressing, the level rule and the drawn height of a
        # vertex (cbt_height_chain.glsl), the block the vertex modifier and the chain build both run.
        set(CBT_HEIGHT_CHAIN_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTHeightChainExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_HEIGHT_CHAIN_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_height_chain.glsl
                                     -DOUT=${CBT_HEIGHT_CHAIN_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_HEIGHT_CHAIN_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_HEIGHT_CHAIN_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_height_chain.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the height chain block from cbt_height_chain.glsl"
            VERBATIM)

        # The terrain shadow's receiver of a far terrain fragment (cbt_surface.glsl): the block both far arms
        # of the planar surface call.
        set(CBT_SHADOW_RECEIVER_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTShadowReceiverExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_SHADOW_RECEIVER_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_surface.glsl
                                     -DOUT=${CBT_SHADOW_RECEIVER_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_SHADOW_RECEIVER_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_SHADOW_RECEIVER_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_surface.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the terrain shadow receiver from cbt_surface.glsl"
            VERBATIM)

        # The planar split demand (cbt_planar_demand.glsl): the box's depth bound, the demand and the flat
        # veto Kernel_Classify asks of a facet, its parent and its parent's twin.
        set(CBT_PLANAR_DEMAND_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/CBTPlanarDemandExtracted.h)
        add_custom_command(
            OUTPUT ${CBT_PLANAR_DEMAND_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${CBT_SHADER_DIR}/cbt_planar_demand.glsl
                                     -DOUT=${CBT_PLANAR_DEMAND_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_PLANAR_DEMAND_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_PLANAR_DEMAND_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${CBT_SHADER_DIR}/cbt_planar_demand.glsl
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the planar split demand block from cbt_planar_demand.glsl"
            VERBATIM)

        # Form 1 GI terrain clipmap hierarchical height march (Includes/gi_terrain_march.glsl).
        set(GI_TERRAIN_MARCH_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/gi_terrain_march.glsl)
        set(GI_TERRAIN_MARCH_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/GITerrainMarchExtracted.h)
        add_custom_command(
            OUTPUT ${GI_TERRAIN_MARCH_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${GI_TERRAIN_MARCH_GLSL}
                                     -DOUT=${GI_TERRAIN_MARCH_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_GI_TERRAIN_MARCH_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_GI_TERRAIN_MARCH_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${GI_TERRAIN_MARCH_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the GI terrain march block from gi_terrain_march.glsl"
            VERBATIM)

        # Analytic GI water plane trace (Includes/gi_water_trace.glsl).
        set(GI_WATER_TRACE_GLSL
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/gi_water_trace.glsl)
        set(GI_WATER_TRACE_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/GIWaterTraceExtracted.h)
        add_custom_command(
            OUTPUT ${GI_WATER_TRACE_HEADER}
            COMMAND ${CMAKE_COMMAND} -DSRC=${GI_WATER_TRACE_GLSL}
                                     -DOUT=${GI_WATER_TRACE_HEADER}
                                     "-DBEGIN_MARKER=// GE_SHARED_GI_WATER_TRACE_BEGIN"
                                     "-DEND_MARKER=// GE_SHARED_GI_WATER_TRACE_END"
                                     -P ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            DEPENDS ${GI_WATER_TRACE_GLSL}
                    ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake
            COMMENT "Extracting the GI water trace block from gi_water_trace.glsl"
            VERBATIM)

        add_executable(CBTTerrainTests
            ${GI_TERRAIN_MARCH_HEADER}
            ${GI_WATER_TRACE_HEADER}
            ${CBT_PLANAR_DEMAND_HEADER}
            ${CBT_HEIGHT_CHAIN_HEADER}
            ${CBT_SHADOW_RECEIVER_HEADER}
            ${CBT_TERRAIN_SHADOW_HEADER}
            ${CBT_STEEP_FACE_NORMAL_HEADER}
            ${CBT_TERRAIN_NORMAL_TEXEL_HEADER}
            ${CBT_INSTANCE_FLAGS_HEADER}
            ${CBT_DRAWN_CORNER_HEADER}
            ${CBT_TERRAIN_SKY_VIS_HEADER}
            Tests/CBTDrawFacingTests.cpp
            Tests/CBTSteepFaceNormalTests.cpp
            Tests/CBTInstanceFlagsTests.cpp
            Tests/TerrainSkyVisibilityTests.cpp
            Tests/CBTPushConstantsMirrorTests.cpp
            Tests/CBTNearBiasTests.cpp
            Tests/CBTScreenTargetTests.cpp
            Tests/CBTResourceTests.cpp
            Tests/CBTKernelSetTests.cpp
            Tests/CBTTestLogEnvironment.cpp
            Tests/CBTKernelWideVectorTests.cpp
            Tests/CBTInstanceTests.cpp
            Tests/CBTUpdateNodeTests.cpp
            Tests/CBTUpdateRestGateTests.cpp
            Tests/CBTRestSettleTests.cpp
            Tests/CBTScreenSpaceTests.cpp
            Tests/CBTDecodeGoldenTests.cpp
            Tests/CBTDeepDecodeTests.cpp
            Tests/CBTSphereRootsTests.cpp
            Tests/CBTSphereDomainTests.cpp
            Tests/CBTScaleAuditTests.cpp
            Tests/CBTDemandAuditTests.cpp
            Tests/CBTSphereFaceMapTests.cpp
            Tests/CBTPlanetShadingTests.cpp
            Tests/CBTFarFieldDrainProbeTests.cpp
            Tests/CBTFarFieldReseedTests.cpp
            Tests/CBTPlanarDemandGateTests.cpp
            Tests/CBTBringUpDrainTests.cpp
            Tests/CBTRestartRefineTests.cpp
            Tests/CBTPoolHealthTests.cpp
            Tests/CBTPlanarScaleAuditTests.cpp
            Tests/CBTNearFieldMergeTests.cpp
            Tests/CBTParentMergeMetricTests.cpp
            Tests/CBTEditDrivenRetessTests.cpp
            Tests/CBTWatertightnessTests.cpp
            Tests/CBTContentAwareSplitTests.cpp
            Tests/CBTHeightChainTests.cpp
            Tests/CBTPlanarDemandTests.cpp
            Tests/TerrainShadowMapTests.cpp
            Tests/GITerrainClipmapTests.cpp
            Tests/GIWaterTraceTests.cpp
        )
        target_link_libraries(CBTTerrainTests PRIVATE
            CBTTerrain
            GameEngineRendering
            # HeightfieldData: the CPU height field the rendered corners are held to.
            Terrain
            FileSystemObjects
            AssetCore
            RenderGraphTestSupport
            GTest::gtest
            GTest::gtest_main
        )
        # OBJECT->OBJECT object files are not spliced transitively on the VS
        # generator: splice Logger, Memory and Image (whose decode SkyRenderer calls)
        # in directly, as the Rendering tests do.
        target_sources(CBTTerrainTests PRIVATE $<TARGET_OBJECTS:Logger> $<TARGET_OBJECTS:Memory>
            $<TARGET_OBJECTS:Image>)
        # Source, layout and material math checks use headers and the extracted GLSL.
        # Keep them independent of the device and mesh simulation.
        add_executable(CBTLayoutTests
            ${CBT_HEX_LATTICE_HEADER}
            ${CBT_VARIATION_CELL_HEADER}
            ${CBT_BLEND_SELECTION_HEADER}
            ${CBT_TANGENT_DECODE_HEADER}
            ${CBT_PROJ_NORMAL_HEADER}
            Tests/CBTMaterialBlendTests.cpp
            Tests/CBTProjNormalSignTests.cpp
            Tests/CBTHexTilingTests.cpp
            Tests/CBTVariationCellTests.cpp
            Tests/CBTLayoutTests.cpp
            Tests/CBTTerrainNormalReaderContractTests.cpp
        )
        target_link_libraries(CBTLayoutTests PRIVATE GTest::gtest GTest::gtest_main)
        target_include_directories(CBTLayoutTests PRIVATE
            ${CMAKE_CURRENT_BINARY_DIR}/generated
            $<TARGET_PROPERTY:CBTTerrain,INTERFACE_INCLUDE_DIRECTORIES>
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Terrain/Include)
        target_compile_definitions(CBTLayoutTests PRIVATE
            TERRAIN_GRASS_SHADER_SOURCE_DIR="${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainGrass/Shaders/TerrainGrass"
            # Discover new shader mirrors even when they live outside the terrain modules.
            GE_ENGINE_MODULES_DIR="${CMAKE_SOURCE_DIR}/Engine/Modules")
        foreach(suite IN ITEMS CBTTerrainTests CBTLayoutTests)
            set_target_properties(${suite} PROPERTIES FOLDER "CBTTerrain/Tests")
            if(MSVC)
                # GTest compares literal expectations in both suites.
                target_compile_options(${suite} PRIVATE /wd6326)
            endif()
            target_compile_definitions(${suite} PRIVATE
                CBT_SHADER_SOURCE_DIR="${CBT_SHADER_DIR}"
                RENDERING_SHADER_INCLUDES_DIR="${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes")
        endforeach()
        target_compile_definitions(CBTTerrainTests PRIVATE CBT_SHADER_OUTPUT_DIR="${CBT_SHADER_OUTPUT_DIR}")
        target_include_directories(CBTTerrainTests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_BINARY_DIR}/generated
            # The SPIR-V reader (Source/Materials/Shader/SpirvInstructions.h, private to Rendering) by module path.
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering
            # TerrainGPUParams — the C++ twin those GLSL mirrors describe.
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Terrain/Include
            # Shared TestLog::ScopedLogCapture helper (Engine/Tests/LogCapture.h).
            ${CMAKE_SOURCE_DIR}/Engine/Tests)
        ge_set_output_tests(CBTLayoutTests)
        ge_stage_runtime_dependencies(CBTLayoutTests)
        add_test(NAME CBTLayoutTests COMMAND CBTLayoutTests)
        ge_set_output_tests(CBTTerrainTests)
        ge_stage_runtime_dependencies(CBTTerrainTests)
        if(TARGET CBTCompileShaders)
            add_dependencies(CBTTerrainTests CBTCompileShaders)
        endif()
        if(TARGET CompileShaderPkgs)
            add_dependencies(CBTTerrainTests CompileShaderPkgs)
        endif()
        add_test(NAME CBTTerrainTests COMMAND CBTTerrainTests)
    endif()
endif()
