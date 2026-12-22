set(_R2R_SDK_CMAKE_DIR "${CMAKE_CURRENT_LIST_DIR}")
include(CMakeFindDependencyMacro)
find_dependency(Threads)
get_filename_component(_r2r_sdk_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
if(NOT TARGET R2R::PrimitiveSDK)
    add_library(R2R::PrimitiveSDK INTERFACE IMPORTED)
    set_target_properties(R2R::PrimitiveSDK PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_r2r_sdk_root}/include"
        INTERFACE_COMPILE_FEATURES cxx_std_17
        INTERFACE_LINK_LIBRARIES "Threads::Threads;${CMAKE_DL_LIBS}")
endif()
function(r2r_add_primitive target)
    cmake_parse_arguments(P "" "MANIFEST" "SOURCES;LIBRARIES;RUNTIME_LIBRARIES" ${ARGN})
    if(NOT P_MANIFEST OR NOT P_SOURCES)
        message(FATAL_ERROR "r2r_add_primitive requires MANIFEST and SOURCES")
    endif()
    get_filename_component(manifest "${P_MANIFEST}" ABSOLUTE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest}")
    file(STRINGS "${manifest}" id_line REGEX "^id:[ ]*")
    string(REGEX REPLACE "^id:[ ]*[\"']?([A-Za-z0-9_.]+)[\"']?[ ]*$" "\\1" id "${id_line}")
    if(NOT id MATCHES "^R2R([.][A-Za-z][A-Za-z0-9]*)+(__[A-Za-z0-9]+)?$")
        message(FATAL_ERROR "Invalid or missing primitive id in ${manifest}")
    endif()
    add_library(${target} MODULE ${P_SOURCES})
    target_link_libraries(${target} PRIVATE R2R::PrimitiveSDK ${P_LIBRARIES})
    target_compile_definitions(${target} PRIVATE R2R_PRIMITIVE_ID="${id}")
    target_link_options(${target} PRIVATE "LINKER:-z,defs")
    set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME primitive
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/package/lib"
        BUILD_RPATH_USE_ORIGIN YES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/package")
    configure_file("${manifest}" "${CMAKE_BINARY_DIR}/package/r2r_package.yaml" COPYONLY)
    file(WRITE "${CMAKE_BINARY_DIR}/package/native-build.json"
        "{\"sdk_abi\":1,\"id\":\"${id}\",\"architecture\":\"${CMAKE_SYSTEM_PROCESSOR}\",\"system\":\"${CMAKE_SYSTEM_NAME}\"}\n")
    # Stage explicitly declared runtime libraries, including SONAME aliases as
    # regular files (archives deliberately reject symlinks). Dependencies are
    # explicit: do not redistribute arbitrary system/driver libraries.
    set(bundle_script "cmake_minimum_required(VERSION 3.16)\nset(destination [==[${CMAKE_BINARY_DIR}/package/lib]==])\nset(sources)\nset(names)\n")
    set(bundle_dependencies ${target})
    foreach(runtime IN LISTS P_RUNTIME_LIBRARIES)
        if(NOT TARGET "${runtime}")
            message(FATAL_ERROR "RUNTIME_LIBRARIES requires CMake shared-library targets: ${runtime}. Use an IMPORTED target for a vendor .so.")
        endif()
        get_target_property(runtime_alias "${runtime}" ALIASED_TARGET)
        if(runtime_alias)
            set(runtime "${runtime_alias}")
        endif()
        get_target_property(runtime_type "${runtime}" TYPE)
        if(NOT runtime_type STREQUAL "SHARED_LIBRARY")
            message(FATAL_ERROR "RUNTIME_LIBRARIES target must be SHARED: ${runtime}")
        endif()
        get_target_property(runtime_imported "${runtime}" IMPORTED)
        if(NOT runtime_imported)
            # Each library in a dependency chain must find its own neighbours.
            # Use the package-ready RPATH even in the build output.
            set_property(TARGET "${runtime}" APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
            set_target_properties("${runtime}" PROPERTIES BUILD_WITH_INSTALL_RPATH YES)
        endif()
        list(APPEND bundle_dependencies "${runtime}")
        foreach(filename "$<TARGET_FILE_NAME:${runtime}>" "$<TARGET_SONAME_FILE_NAME:${runtime}>")
            string(APPEND bundle_script
                "list(APPEND sources [==[$<TARGET_FILE:${runtime}>]==])\nlist(APPEND names [==[${filename}]==])\n")
        endforeach()
    endforeach()
    string(APPEND bundle_script "include([==[${_R2R_SDK_CMAKE_DIR}/R2RBundleRuntime.cmake]==])\n")
    set(bundle_file "${CMAKE_CURRENT_BINARY_DIR}/${target}-runtime-$<CONFIG>.cmake")
    file(GENERATE OUTPUT "${bundle_file}" CONTENT "${bundle_script}")
    # Run even when only an imported library changed, or a staged file was
    # deleted. The script also removes files managed by the previous bundle.
    add_custom_target(${target}_runtime ALL
        COMMAND "${CMAKE_COMMAND}" -P "${bundle_file}"
        DEPENDS ${bundle_dependencies}
        VERBATIM)

endfunction()
