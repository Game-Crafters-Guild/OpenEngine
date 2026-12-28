# EngineInterface.cmake
#
# engine-interface/EngineInterface.h, the numbers of the public headers that the SDK stages (WriteEngineInterface.cmake).
# The engine, the editor and each native module compile it, and the SDK holds it, so a module or a program that was
# built for another engine version is refused before it uses this engine.
include("${CMAKE_CURRENT_LIST_DIR}/GameEngineSDK.cmake")

# Call it after every engine module is defined, from the directory of the Engine target.
function(ge_add_engine_interface_header)
    set(_header "${_GE_SDK_ENGINE_INTERFACE_DIR}/EngineInterface.h")
    set(_work "${_GE_SDK_ENGINE_INTERFACE_DIR}/build")
    set(_script "${CMAKE_SOURCE_DIR}/cmake/WriteEngineInterface.cmake")

    _ge_sdk_public_header_roots(_engine_roots)
    set(_editor_roots "${CMAKE_SOURCE_DIR}/Apps/Editor/Include")

    # The entry file holds what the host calls, and the vcpkg files decide which library headers the SDK gets.
    file(GLOB_RECURSE _vcpkg_overlays CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${CMAKE_SOURCE_DIR}/cmake/ports/*" "${CMAKE_SOURCE_DIR}/cmake/triplets/*")
    set(_files "${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Source/UserModuleEntry.cpp"
        "${CMAKE_SOURCE_DIR}/vcpkg.json" "${CMAKE_SOURCE_DIR}/vcpkg-configuration.json" ${_vcpkg_overlays})

    file(GLOB _scanner_files CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${CMAKE_SOURCE_DIR}/Tools/ComponentScanner/*.cpp" "${CMAKE_SOURCE_DIR}/Tools/ComponentScanner/*.h")

    # As text: a generator expression stays unevaluated, so each configuration has the same number. The one setting
    # that differs between configurations stands in the mark of a module itself (GE_DEBUG_INSTRUMENTATION).
    set(_settings ${GE_SHARED_COMPILE_DEFINITIONS})
    foreach(_target IN LISTS _GE_SDK_MODULE_TARGETS)
        if(TARGET ${_target})
            get_property(_definitions TARGET ${_target} PROPERTY INTERFACE_COMPILE_DEFINITIONS)
            get_property(_options TARGET ${_target} PROPERTY INTERFACE_COMPILE_OPTIONS)
            list(APPEND _settings "${_target}" ${_definitions} ${_options})
        endif()
    endforeach()
    string(REPLACE ";" "\n" _settings "${_settings}")
    file(CONFIGURE OUTPUT "${_work}/settings.txt" CONTENT "${_settings}\n" @ONLY)
    file(CONFIGURE OUTPUT "${_work}/inputs.cmake" @ONLY CONTENT
"set(ENGINE_HEADER_ROOTS \"${_engine_roots}\")
set(EDITOR_HEADER_ROOTS \"${_editor_roots}\")
set(INTERFACE_FILES \"${_files}\")
set(SCANNER_FILES \"${_scanner_files}\")
set(SETTINGS_FILE \"${_work}/settings.txt\")
")

    set(_headers "")
    foreach(_root IN LISTS _engine_roots _editor_roots)
        file(GLOB_RECURSE _root_headers CONFIGURE_DEPENDS LIST_DIRECTORIES false "${_root}/*")
        list(APPEND _headers ${_root_headers})
    endforeach()
    # A deleted header leaves every other input as old as it was, and this list changes.
    file(CONFIGURE OUTPUT "${_work}/headers.txt" CONTENT "${_headers}" @ONLY)

    set(_command "${CMAKE_COMMAND}" "-DINPUTS=${_work}/inputs.cmake" "-DHEADER=${_header}" -P "${_script}")
    # started.stamp is older than each read of a header: the staging finds a header that was saved since then by its time.
    add_custom_command(OUTPUT "${_work}/header.stamp"
        BYPRODUCTS "${_header}" "${_work}/started.stamp"
        COMMAND "${CMAKE_COMMAND}" -E touch "${_work}/started.stamp"
        COMMAND ${_command}
        COMMAND "${CMAKE_COMMAND}" -E touch "${_work}/header.stamp"
        DEPENDS ${_headers} ${_files} ${_scanner_files} "${_work}/inputs.cmake" "${_work}/settings.txt" "${_work}/headers.txt" "${_script}"
        COMMENT "Numbering the engine's public interface"
        VERBATIM)
    add_custom_target(EngineInterfaceHeader DEPENDS "${_work}/header.stamp")
    set_target_properties(EngineInterfaceHeader PROPERTIES FOLDER "Engine")
    # Each target that compiles the header links Engine, so it is built after this one.
    add_dependencies(Engine EngineInterfaceHeader)
    add_dependencies(NativeScripting EngineInterfaceHeader)
    target_include_directories(Engine PUBLIC "${_GE_SDK_ENGINE_INTERFACE_DIR}")
endfunction()
