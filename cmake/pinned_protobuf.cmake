# SPDX-License-Identifier: AGPL-3.0-only
#
# Copyright (c) 2025 Oleksandr Kozlov

# The protobuf and abseil of the server, however it links its other libraries: those pinned in common/deps, static,
# with their protoc. A static build has them among its static dependencies (CMAKE_PREFIX_PATH); a dynamic one gets
# them from scripts/protobuf-deps.sh, which builds them into .cache/static-deps the first time. Installed ones are
# never used.

# Sets prefix_variable to what scripts/protobuf-deps.sh builds with the given compiler flags, cached apart for each
function(pref_build_protobuf prefix_variable flags)
    set(environment CXX=${CMAKE_CXX_COMPILER})
    if(flags)
        list(APPEND environment "CFLAGS=$ENV{CFLAGS} ${flags}" "CXXFLAGS=$ENV{CXXFLAGS} ${flags}")
    endif()
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env ${environment} ${PROJECT_SOURCE_DIR}/../scripts/protobuf-deps.sh
        OUTPUT_VARIABLE prefix
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE status)
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "Cannot build the pinned protobuf and abseil")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${prefix}/.complete)
    set(${prefix_variable} ${prefix} PARENT_SCOPE)
endfunction()

# Finds the packages and sets PREF_PROTOC to the protoc to generate with. A macro, for what the packages define to be
# the caller's.
macro(pref_find_pinned_protobuf)
    set(PREF_PROTOC protobuf::protoc)
    if(PREF_STATIC)
        set(pref_protobuf_prefixes ${CMAKE_PREFIX_PATH} ENV CMAKE_PREFIX_PATH)
    else()
        # A sanitizer changes what the headers of protobuf and abseil do and lay out, and their inline code is in both
        # the server and the libraries: build them as the server is built (see sanitizers.cmake)
        set(pref_flags "")
        if(CMAKE_BUILD_TYPE STREQUAL Debug AND ENABLE_SANITIZERS)
            set(pref_flags "-fsanitize=address -fno-omit-frame-pointer -g")
        elseif(CMAKE_BUILD_TYPE STREQUAL Debug AND ENABLE_THREAD_SANITIZER)
            set(pref_flags "-fsanitize=thread -fno-omit-frame-pointer -g")
            # a protoc built with TSan doesn't run on every kernel: generate with the plain one of the same pin
            pref_build_protobuf(pref_plain_prefix "")
            set(PREF_PROTOC ${pref_plain_prefix}/bin/protoc)
        endif()
        pref_build_protobuf(pref_protobuf_prefixes "${pref_flags}")
        # Configure again when the pin or the recipe changes (and, above, when what was built is gone)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                     ${PROJECT_SOURCE_DIR}/../scripts/protobuf-deps.sh)
        foreach(pref_source protobuf abseil-cpp)
            execute_process(
                COMMAND git -C ${PROJECT_SOURCE_DIR}/../common/deps/${pref_source} rev-parse --absolute-git-dir
                OUTPUT_VARIABLE pref_git_dir
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${pref_git_dir}/HEAD)
        endforeach()
    endif()
    # abseil and utf8_range first: found by the protobuf package, they could be installed ones
    foreach(pref_package absl utf8_range protobuf)
        unset(${pref_package}_DIR CACHE) # an earlier configure may have found another one
        find_package(${pref_package} CONFIG REQUIRED PATHS ${pref_protobuf_prefixes} NO_DEFAULT_PATH)
    endforeach()
    # CMAKE_PREFIX_PATH of a static build may hold other installations, shared ones among them
    foreach(pref_library protobuf::libprotobuf-lite absl::base utf8_range::utf8_validity)
        get_target_property(pref_type ${pref_library} TYPE)
        if(NOT pref_type STREQUAL STATIC_LIBRARY)
            message(FATAL_ERROR "${pref_library} must be the pinned static library, not ${pref_type}: "
                                "check ${protobuf_DIR} and ${absl_DIR}")
        endif()
    endforeach()
endmacro()
