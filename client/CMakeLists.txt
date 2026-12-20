# SPDX-License-Identifier: AGPL-3.0-only
#
# Copyright (c) 2025 Oleksandr Kozlov

cmake_minimum_required(VERSION 3.16.3)
project(client VERSION 0.7.0 LANGUAGES C CXX)

list(PREPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/../cmake)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

unset(CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
include_directories(SYSTEM ${CMAKE_INSTALL_PREFIX}/include/c++/v1)

include(build)

set(CMAKE_CXX_STANDARD 20)
set(SHARED_DEPS ${PROJECT_SOURCE_DIR}/../common/deps)
add_subdirectory(${SHARED_DEPS}/docopt.cpp deps/docopt.cpp)
foreach(docopt_target docopt_o docopt docopt_s)
    if(TARGET ${docopt_target})
        target_compile_options(${docopt_target} PRIVATE -include algorithm)
    endif()
endforeach()
set(CMAKE_CXX_STANDARD 26)

# range-v3 is header-only; its include directory is added below. Its CMake
# configuration warns about Emscripten and provides no targets used here.
add_subdirectory(${SHARED_DEPS}/fmt deps/fmt)
add_subdirectory(deps/raylib)
add_subdirectory(deps/raylib-cpp)
set(FETCHCONTENT_SOURCE_DIR_ABSL "${SHARED_DEPS}/abseil-cpp")
add_subdirectory(${SHARED_DEPS}/protobuf deps/protobuf)
add_subdirectory(${SHARED_DEPS}/spdlog deps/spdlog)
add_subdirectory(${SHARED_DEPS}/gsl deps/gsl)
add_subdirectory(${SHARED_DEPS}/date deps/date)
# FreeType rasterizes the glyphs of the fonts (`rasterizeGlyphs`), with none of the libraries it can use, the options
# of freetype/freetype-options.h (for the client too: they shape its headers) and the modules of
# freetype/freetype-modules.h
foreach(dependency ZLIB BZIP2 PNG HARFBUZZ BROTLI HVF)
    set(FT_DISABLE_${dependency} TRUE CACHE BOOL "" FORCE)
endforeach()
add_subdirectory(deps/freetype EXCLUDE_FROM_ALL)
target_compile_definitions(freetype PUBLIC "FT_CONFIG_OPTIONS_H=<freetype-options.h>")
target_compile_definitions(freetype PRIVATE "FT_CONFIG_MODULES_H=<freetype-modules.h>")
target_include_directories(freetype PUBLIC $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/freetype>)
target_compile_options(freetype PRIVATE -Wno-unsequenced-volatile)

target_compile_options(fmt PRIVATE -Wno-unused-result)
target_compile_options(raylib PRIVATE -Wno-deprecated-pragma -Wno-tautological-compare)

# Suppress warnings from Abseil's use of deprecated Emscripten version macros
# and Clang attributes, as well as its C++98 warnings about extra semicolons.
# Append these flags after the protobuf subtree sets its target compile options.
function(suppress_protobuf_deprecated_pragma directory)
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|OBJECT_LIBRARY|EXECUTABLE)$")
            target_compile_options(${target} PRIVATE -Wno-deprecated-pragma -Wno-deprecated-attributes -Wno-c++98-compat-extra-semi)
        endif()
    endforeach()
    get_property(subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(subdirectory IN LISTS subdirectories)
        suppress_protobuf_deprecated_pragma("${subdirectory}")
    endforeach()
endfunction()
suppress_protobuf_deprecated_pragma(${SHARED_DEPS}/protobuf)

include(flags)

# The version of the client names the commit it is built of: written at configure time and again at every build
set(PREF_CLIENT_VERSION_ARGS
    -DSOURCE_DIR=${PROJECT_SOURCE_DIR}/..
    -DVERSION=${PROJECT_VERSION}
    -DINPUT=${PROJECT_SOURCE_DIR}/src/version.hpp.in
    -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp)
execute_process(COMMAND ${CMAKE_COMMAND} ${PREF_CLIENT_VERSION_ARGS} -P ${PROJECT_SOURCE_DIR}/../cmake/git_version.cmake)
add_custom_target(client_version
    COMMAND ${CMAKE_COMMAND} ${PREF_CLIENT_VERSION_ARGS} -P ${PROJECT_SOURCE_DIR}/../cmake/git_version.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp
    COMMENT "Checking the version of the client")

set(PREF_PROTO_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated/proto)
file(MAKE_DIRECTORY ${PREF_PROTO_OUT_DIR})
set(PREF_PROTOC "" CACHE FILEPATH "Host protoc matching common/deps/protobuf (auto-detected via scripts/host-protoc.sh when empty)")
if(PREF_PROTOC)
    set(PREF_CLIENT_PROTOC "${PREF_PROTOC}")
else()
    execute_process(
        COMMAND env -u CC -u CXX -u AR -u RANLIB -u CFLAGS -u CXXFLAGS -u LDFLAGS -u CMAKE_TOOLCHAIN_FILE
                ${PROJECT_SOURCE_DIR}/../scripts/host-protoc.sh
        OUTPUT_VARIABLE PREF_CLIENT_PROTOC
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE PREF_PROTOC_RESULT
    )
    if(NOT PREF_PROTOC_RESULT EQUAL 0 OR NOT EXISTS "${PREF_CLIENT_PROTOC}")
        message(FATAL_ERROR "Failed to locate or build host protoc matching common/deps/protobuf")
    endif()
endif()
set(PREF_PROTO_SRCS ${PREF_PROTO_OUT_DIR}/pref.pb.cc)
set(PREF_PROTO_HDRS ${PREF_PROTO_OUT_DIR}/pref.pb.h)
add_custom_command(
    OUTPUT ${PREF_PROTO_SRCS} ${PREF_PROTO_HDRS}
    COMMAND "${PREF_CLIENT_PROTOC}"
            --cpp_out=${PREF_PROTO_OUT_DIR}
            -I${PROJECT_SOURCE_DIR}/../proto
            -I${SHARED_DEPS}/protobuf/src
            ${PROJECT_SOURCE_DIR}/../proto/pref.proto
    DEPENDS ${PROJECT_SOURCE_DIR}/../proto/pref.proto "${PREF_CLIENT_PROTOC}"
    COMMENT "Generating C++ protobuf code for client"
    VERBATIM
)

add_executable(client src/client.cpp ${PREF_PROTO_SRCS} ${PREF_PROTO_HDRS})
# The generated code isn't ours to fix: build it without warnings.
set_source_files_properties(${PREF_PROTO_SRCS} PROPERTIES COMPILE_OPTIONS -w)

set_property(TARGET client PROPERTY VS_DEBUGGER_WORKING_DIRECTORY $<TARGET_FILE_DIR:client>)

add_custom_command(
    TARGET client PRE_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources
                                    $<TARGET_FILE_DIR:client>/../resources
)

target_link_libraries(client raylib fmt docopt_s freetype)
if(CMAKE_BUILD_TYPE STREQUAL Debug)
    target_link_libraries(client ${CMAKE_BINARY_DIR}/lib/libprotobuf-lited.a)
else()
    target_link_libraries(client ${CMAKE_BINARY_DIR}/lib/libprotobuf-lite.a)
endif()

target_link_libraries(
    client
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_check_op.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_message.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_nullguard.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_examine_stack.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_format.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_log_sink_set.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_sink.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_proto.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_internal_globals.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_log_globals.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_raw_hash_set.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_status.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_cord.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_cordz_info.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_cord_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_hash.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_city.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_cordz_handle.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_crc_cord_state.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_crc32c.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_crc_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_leak_check.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_strerror.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_str_format_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_synchronization.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_stacktrace.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_symbolize.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_graphcycles_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_kernel_timeout_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_malloc_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_time.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_time_zone.a
    ${CMAKE_BINARY_DIR}/lib/libutf8_validity.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_strings.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_strings_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_base.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_spinlock_wait.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_throw_delegate.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_raw_logging_internal.a
    ${CMAKE_BINARY_DIR}/lib/libabsl_int128.a
)

target_include_directories(client SYSTEM PUBLIC ${CMAKE_BINARY_DIR}/_deps/raylib-build/raylib/include)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/abseil-cpp)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/fmt/include/)
target_include_directories(client SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/deps/raylib-cpp/include)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/range-v3/include)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/protobuf/src)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/protobuf/third_party/utf8_range)
target_include_directories(client SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/deps/raygui/src)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/spdlog/include)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/gsl/include)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/docopt.cpp)
target_include_directories(client SYSTEM PUBLIC ${SHARED_DEPS}/date/include)
# The code generated for this build goes before the source tree: older builds generated `proto/pref.pb.h` there, and
# a copy they left isn't the header that this build's `pref.pb.cc` is compiled with (tests/test_build.py).
target_include_directories(client PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated ${PROJECT_SOURCE_DIR}/..)
add_dependencies(client client_version)

set_target_properties(client PROPERTIES SUFFIX ".html")
set_target_properties(client PROPERTIES OUTPUT_NAME "index")
set(PREF_INDEX_HTML resources/html/index.html)

if(NOT DEFINED CMAKE_PREF_HOST)
    set(CMAKE_PREF_HOST "0.0.0.0")
endif()
if(NOT DEFINED CMAKE_WEBSOCKET_URL)
    set(CMAKE_WEBSOCKET_URL "ws://0.0.0.0:8080")
endif()
if(NOT DEFINED CMAKE_PREFBUFF_URL)
    if(CMAKE_WEBSOCKET_URL MATCHES "^wss://")
        set(CMAKE_PREFBUFF_URL "https://${CMAKE_PREF_HOST}/prefbuff/")
    else()
        set(CMAKE_PREFBUFF_URL "")
    endif()
endif()
target_compile_options(client PRIVATE -DPREFBUFF_URL="${CMAKE_PREFBUFF_URL}")
configure_file(${PREF_INDEX_HTML}.in ${PREF_INDEX_HTML} @ONLY)
configure_file(resources/cards/favicon.png ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/favicon.ico COPYONLY)
# The pages around the game (the landing pages, the rules, robots.txt, the sitemap), served next to it; not under
# resources/, which is packed into index.data. Copied at every build, not after a link of the client: a change of the
# pages alone links nothing
add_custom_target(
    web ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/web ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
    COMMENT "Copying the web pages"
)
add_dependencies(client web)

# The selected deck is fetched after the first frame. Resize the original art to the gameplay texture size;
# list each pack input explicitly so files left in the build tree after a deletion cannot enter a pack.
find_program(PREF_IMAGEMAGICK NAMES magick convert REQUIRED)
# `simple` is not a deck of its own: the small cards of the last trick, which come with the selected deck
foreach(deck atlas poker simple)
    file(GLOB_RECURSE deck_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/cards/${deck}/*")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${deck}-cards-inputs.txt" CONTENT "${deck_files}")
    set(deck_pack_inputs)
    set(deck_dependencies)
    foreach(deck_file IN LISTS deck_files)
        file(RELATIVE_PATH deck_path "${CMAKE_CURRENT_SOURCE_DIR}/resources/cards/${deck}" "${deck_file}")
        if(deck_file MATCHES "\\.png$")
            set(staged_file "${CMAKE_CURRENT_BINARY_DIR}/resized-cards/${deck}/${deck_path}")
            get_filename_component(staged_dir "${staged_file}" DIRECTORY)
            add_custom_command(
                OUTPUT "${staged_file}"
                COMMAND ${CMAKE_COMMAND} -E make_directory "${staged_dir}"
                COMMAND "${PREF_IMAGEMAGICK}" "${deck_file}" -filter Lanczos -resize "198x288!" -strip "${staged_file}"
                DEPENDS "${deck_file}"
                VERBATIM
            )
            list(APPEND deck_dependencies "${staged_file}")
            list(APPEND deck_pack_inputs "${staged_file}@/resources/cards/${deck}/${deck_path}")
        else()
            list(APPEND deck_dependencies "${deck_file}")
            list(APPEND deck_pack_inputs "${deck_file}@/resources/cards/${deck}/${deck_path}")
        endif()
    endforeach()
    add_custom_command(
        OUTPUT "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${deck}-cards.data"
               "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${deck}-cards.js"
        COMMAND python3 "${EMSCRIPTEN_ROOT_PATH}/tools/file_packager.py"
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${deck}-cards.data"
                --preload ${deck_pack_inputs}
                "--js-output=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${deck}-cards.js" --export-es6 --no-node --quiet
        DEPENDS ${deck_dependencies} "${CMAKE_CURRENT_BINARY_DIR}/${deck}-cards-inputs.txt"
        VERBATIM
    )
    add_custom_target(${deck}_cards DEPENDS "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${deck}-cards.data"
                                            "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${deck}-cards.js")
    add_dependencies(client ${deck}_cards)
endforeach()

# index.data gets subsets of the fonts with only the glyphs the client loads: the lists of src/glyphs/ (client.cpp
# doesn't compile when they differ from what it loads; subset_font.py checks the subsets). The originals stay in
# resources/fonts/, which Prefbuff and Prefadmin serve as they are.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import fontTools" RESULT_VARIABLE fonttools_status
                OUTPUT_QUIET ERROR_QUIET)
if(NOT fonttools_status EQUAL 0)
    message(FATAL_ERROR "The client build requires fontTools (python-fonttools) to subset the fonts")
endif()
set(PREF_FONT_SUBSETS)
function(pref_font_subset font glyphs packed) # [family: the new name of a font whose license reserves its name]
    set(subset "${CMAKE_CURRENT_BINARY_DIR}/font-subsets/${packed}") # not under */fonts: excluded below
    add_custom_command(
        OUTPUT "${subset}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/font-subsets"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/subset_font.py"
                "${PROJECT_SOURCE_DIR}/resources/fonts/${font}" "${PROJECT_SOURCE_DIR}/src/glyphs/${glyphs}"
                "${subset}" ${ARGN}
        DEPENDS "${PROJECT_SOURCE_DIR}/subset_font.py" "${PROJECT_SOURCE_DIR}/resources/fonts/${font}"
                "${PROJECT_SOURCE_DIR}/src/glyphs/${glyphs}"
        COMMENT "Subsetting ${font}"
        VERBATIM
    )
    target_link_options(client PRIVATE "SHELL:--preload-file '${subset}@/resources/fonts/${packed}'")
    set_property(TARGET client APPEND PROPERTY LINK_DEPENDS "${subset}") # a new subset packs index.data again
    set(PREF_FONT_SUBSETS ${PREF_FONT_SUBSETS} "${subset}" PARENT_SCOPE)
endfunction()
pref_font_subset(DejaVuSans.ttf text.txt DejaVuSans.ttf)
pref_font_subset(Font-Awesome-7-Free-Solid-900.otf icons.txt icons.ttf "Preferans Icons")
add_custom_target(font_subsets DEPENDS ${PREF_FONT_SUBSETS})
add_dependencies(client font_subsets)

# The sounds of the game (not those of the lobby), fetched after the deck. Some aren't in git: the ones that are there
# (the glob configures again when one is added or removed)
set(PREF_GAME_SOUNDS game_about_to_start.mp3 game_started.mp3 deal_cards.wav place_card.mp3 collect_trick.mp3
                     discard_cards.mp3)
file(GLOB sound_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/sounds/*")
set(game_sound_inputs)
set(game_sound_dependencies)
set(game_sound_excludes)
foreach(sound IN LISTS PREF_GAME_SOUNDS)
    set(sound_file "${CMAKE_CURRENT_SOURCE_DIR}/resources/sounds/${sound}")
    if(NOT sound_file IN_LIST sound_files)
        continue()
    endif()
    list(APPEND game_sound_dependencies "${sound_file}")
    list(APPEND game_sound_inputs "${sound_file}@/resources/sounds/${sound}")
    list(APPEND game_sound_excludes "SHELL:--exclude-file '*/sounds/${sound}'")
endforeach()
add_custom_command(
    OUTPUT "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/game-sounds.data" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/game-sounds.js"
    COMMAND python3 "${EMSCRIPTEN_ROOT_PATH}/tools/file_packager.py" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/game-sounds.data"
            --preload ${game_sound_inputs}
            "--js-output=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/game-sounds.js" --export-es6 --no-node --quiet
    DEPENDS ${game_sound_dependencies}
    VERBATIM
)
add_custom_target(game_sounds DEPENDS "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/game-sounds.data"
                                      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/game-sounds.js")
add_dependencies(client game_sounds)

if(CMAKE_BUILD_TYPE STREQUAL Debug)
    target_link_options(client PRIVATE -sDISABLE_EXCEPTION_CATCHING=0)
else()
    target_link_options(client PRIVATE -sDISABLE_EXCEPTION_CATCHING=1)
    target_compile_options(client PRIVATE -fno-exceptions)
endif()

target_link_options(
    client
    PRIVATE
    -sSTACK_SIZE=1048576
    -sINITIAL_MEMORY=128MB
    -sALLOW_MEMORY_GROWTH=0
    -sFORCE_FILESYSTEM=1 # the separately loaded deck packs write to the virtual filesystem
    -sEXPORTED_RUNTIME_METHODS=requestFullscreen,HEAPF32,ccall,FS_createPath,FS_createDataFile
    --shell-file
    ${PREF_INDEX_HTML}
    --preload-file
    resources
    "SHELL:--exclude-file '*/cards/atlas'"
    "SHELL:--exclude-file '*/cards/poker'"
    "SHELL:--exclude-file '*/cards/simple'"
    "SHELL:--exclude-file '*/cards/favicon.png'" # favicon.ico, next to the game
    "SHELL:--exclude-file '*/images'" # the README's
    "SHELL:--exclude-file '*/fonts/*.ttf'" # the subsets instead (pref_font_subset)
    "SHELL:--exclude-file '*/fonts/*.otf'"
    ${game_sound_excludes}
    -lwebsocket.js
)

file(GLOB_RECURSE PREF_CLIENT_RESOURCE_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/resources/*)

add_custom_command(
    OUTPUT ${CMAKE_SOURCE_DIR}/src/client.cpp COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_SOURCE_DIR}/src/client.cpp
    DEPENDS ${PREF_INDEX_HTML}.in ${PREF_CLIENT_RESOURCE_FILES}
)
