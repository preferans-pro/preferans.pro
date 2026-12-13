# SPDX-License-Identifier: AGPL-3.0-only
#
# The frozen control of the arena (opt-in): the decision code of an older commit, built into test_server beside the
# current one, so that the arena can play "the bot as it was" against "the bot as it is".
#
#   -DPREF_ARENA_FROZEN_REV=aa70b16      pin a commit: its bot headers are taken with `git archive` into the build
#                                        directory (nothing of it is checked in)
#   -DPREF_ARENA_FROZEN_DIR=<dir>        or use a directory that holds those headers already (a snapshot kept elsewhere)
#   -DPREF_ARENA_FROZEN_SHA256=<hash>    optional: the hash of the snapshot, printed at configure time, which it must have
#   -DPREF_ARENA_FROZEN_ALLOW_SHARED_DRIFT=ON   allow `common/` or `proto/pref.proto` to differ from the pinned commit
#
# The snapshot that is compiled is always a copy in the build directory, named by its hash (`snapshot-<hash>`): a
# commit given by name is resolved once (a name that moves to another commit later stops the configure: give the full
# hash, or remove _PREF_FROZEN_PIN from the cache), and an external directory is copied. Every input is checked at
# configure time and again at every build (`frozen_verify.cmake`, the target pref_frozen_check), and the files whose
# change must run the configure again are registered for it: the external snapshot, `common/`, `proto/pref.proto`.
#
# How it stays apart from the current bot: the snapshot is compiled in its own translation unit
# (`tests/frozen_bot.cpp`) with `bot` renamed to `bot_frozen` by the preprocessor while the snapshot's headers are
# included, so every function, type and variable of the old bot is `pref::bot_frozen::...` (no ODR clash with
# `pref::bot::...`, no copy of the code in git). Everything else the old bot includes (`common/`, the generated protobuf,
# the standard library) is the one of the current tree, which is why `common/` and `proto/pref.proto` must not differ
# from the pinned commit (checked here; the arena's rules, scoring and the messages are shared by both arms anyway).

set(PREF_ARENA_FROZEN_REV "" CACHE STRING "Commit whose bot headers are the frozen control of the arena (opt-in)")
set(PREF_ARENA_FROZEN_DIR "" CACHE PATH "Directory with the frozen bot headers, instead of PREF_ARENA_FROZEN_REV")
set(PREF_ARENA_FROZEN_SHA256 "" CACHE STRING "Expected hash of the frozen snapshot")
option(PREF_ARENA_FROZEN_ALLOW_SHARED_DRIFT "Allow common/ to differ from the frozen commit" OFF)

function(pref_add_frozen_bot TARGET)
    set(root ${PROJECT_SOURCE_DIR}/..)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/frozen)
    set(verify ${PROJECT_SOURCE_DIR}/tests/frozen_verify.cmake)
    set(rev "")
    set(source_dir "")

    if(PREF_ARENA_FROZEN_REV AND PREF_ARENA_FROZEN_DIR)
        message(FATAL_ERROR "Give PREF_ARENA_FROZEN_REV or PREF_ARENA_FROZEN_DIR, not both")
    endif()
    find_package(Git REQUIRED)
    if(PREF_ARENA_FROZEN_REV)
        execute_process(
            COMMAND ${GIT_EXECUTABLE} -C ${root} rev-parse --verify --quiet "${PREF_ARENA_FROZEN_REV}^{commit}"
            OUTPUT_VARIABLE rev
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE status)
        if(NOT status EQUAL 0 OR NOT rev)
            message(FATAL_ERROR "PREF_ARENA_FROZEN_REV=${PREF_ARENA_FROZEN_REV} is not a commit of this repository")
        endif()
        # a name resolves to one commit for as long as the cache lives
        if(DEFINED CACHE{_PREF_FROZEN_PIN})
            string(REGEX MATCH "^([^=]*)=(.*)$" unused "$CACHE{_PREF_FROZEN_PIN}")
            if(CMAKE_MATCH_1 STREQUAL PREF_ARENA_FROZEN_REV AND NOT CMAKE_MATCH_2 STREQUAL rev)
                message(
                    FATAL_ERROR
                        "PREF_ARENA_FROZEN_REV=${PREF_ARENA_FROZEN_REV} was ${CMAKE_MATCH_2} and is ${rev} now. "
                        "Give the full hash of the one you mean, or remove _PREF_FROZEN_PIN from the cache.")
            endif()
        endif()
        set(_PREF_FROZEN_PIN "${PREF_ARENA_FROZEN_REV}=${rev}" CACHE INTERNAL "The commit the frozen control is")
        # Snapshot all bot headers of this revision, not the current tree's list. New split headers
        # must never fall through to server/src under the frozen namespace.
        execute_process(
            COMMAND ${GIT_EXECUTABLE} -C ${root} ls-tree --name-only ${rev} server/src/
            OUTPUT_VARIABLE listing
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE status)
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "Cannot list bot headers of ${rev}")
        endif()
        string(REPLACE "\n" ";" listing "${listing}")
        set(PREF_FROZEN_BOT_FILES "")
        foreach(path ${listing})
            if(path MATCHES "^server/src/(bot(_[^/]*)?\\.hpp)$")
                list(APPEND PREF_FROZEN_BOT_FILES "${CMAKE_MATCH_1}")
            endif()
        endforeach()
        set(paths "")
        foreach(file ${PREF_FROZEN_BOT_FILES})
            list(APPEND paths server/src/${file})
        endforeach()
        file(REMOVE_RECURSE ${out}/extract)
        file(MAKE_DIRECTORY ${out}/extract)
        execute_process(
            COMMAND ${GIT_EXECUTABLE} -C ${root} archive --format=tar -o ${out}/extract.tar ${rev} -- ${paths}
            RESULT_VARIABLE status
            ERROR_VARIABLE error)
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "git archive ${rev} failed: ${error}")
        endif()
        execute_process(
            COMMAND ${CMAKE_COMMAND} -E tar xf ${out}/extract.tar
            WORKING_DIRECTORY ${out}/extract
            RESULT_VARIABLE status)
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "unpacking the snapshot of ${rev} failed")
        endif()
        set(stage ${out}/extract/server/src)
        set(id "${rev}")
    elseif(PREF_ARENA_FROZEN_DIR)
        set(source_dir ${PREF_ARENA_FROZEN_DIR})
        set(stage ${source_dir})
        set(id "dir")
        file(GLOB bot_headers LIST_DIRECTORIES false "${source_dir}/bot*.hpp")
        set(PREF_FROZEN_BOT_FILES "")
        foreach(path ${bot_headers})
            get_filename_component(file "${path}" NAME)
            if(file MATCHES "^bot(_.*)?\\.hpp$")
                list(APPEND PREF_FROZEN_BOT_FILES "${file}")
            endif()
        endforeach()
    else()
        message(FATAL_ERROR "pref_add_frozen_bot needs PREF_ARENA_FROZEN_REV or PREF_ARENA_FROZEN_DIR")
    endif()

    list(SORT PREF_FROZEN_BOT_FILES)
    if(NOT "bot_turn.hpp" IN_LIST PREF_FROZEN_BOT_FILES)
        message(FATAL_ERROR "The frozen snapshot has no bot_turn.hpp: ${stage}")
    endif()
    # one hash of the snapshot, to know it is the one that was meant
    set(manifest "")
    foreach(file ${PREF_FROZEN_BOT_FILES})
        if(NOT EXISTS ${stage}/${file})
            message(FATAL_ERROR "The frozen snapshot has no ${file}: ${stage}")
        endif()
        file(SHA256 ${stage}/${file} hash)
        string(APPEND manifest "${file} ${hash}\n")
    endforeach()
    string(SHA256 bundle "${manifest}")
    if(PREF_ARENA_FROZEN_SHA256 AND NOT PREF_ARENA_FROZEN_SHA256 STREQUAL bundle)
        message(FATAL_ERROR "The frozen snapshot has hash ${bundle}, not PREF_ARENA_FROZEN_SHA256")
    endif()

    # what is compiled is the copy, which changes only when the snapshot does (a rewritten file would rebuild it)
    set(snapshot ${out}/snapshot-${bundle})
    set(snapshot_files "")
    foreach(file ${PREF_FROZEN_BOT_FILES})
        set(copy TRUE)
        if(EXISTS ${snapshot}/${file})
            file(SHA256 ${snapshot}/${file} have)
            file(SHA256 ${stage}/${file} want)
            if(have STREQUAL want)
                set(copy FALSE)
            endif()
        endif()
        if(copy)
            file(COPY ${stage}/${file} DESTINATION ${snapshot})
        endif()
        list(APPEND snapshot_files ${snapshot}/${file})
    endforeach()
    string(REPLACE ";" "," files_arg "${PREF_FROZEN_BOT_FILES}")
    set(verify_command
        ${CMAKE_COMMAND}
        -DGIT=${GIT_EXECUTABLE}
        -DROOT=${root}
        -DREV=${rev}
        -DALLOW_DRIFT=${PREF_ARENA_FROZEN_ALLOW_SHARED_DRIFT}
        -DSNAPSHOT=${snapshot}
        -DSOURCE_DIR=${source_dir}
        -DFILES=${files_arg}
        -DBUNDLE=${bundle}
        -P ${verify})
    execute_process(COMMAND ${verify_command} RESULT_VARIABLE status ERROR_VARIABLE error)
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "${error}")
    endif()
    if(rev AND PREF_ARENA_FROZEN_ALLOW_SHARED_DRIFT)
        message(WARNING "Frozen control ${rev}: files of common/ or the protocol may differ from it and are used as they are")
    endif()
    message(STATUS "Frozen arena control: ${id}, snapshot ${bundle} (${snapshot})")

    # the configure runs again when an input changes: the external snapshot, the shared code (and files that appear or
    # go in `common/`). Nothing registered is written by the configure, so it doesn't run again by itself.
    set(inputs ${verify})
    if(source_dir)
        foreach(file ${PREF_FROZEN_BOT_FILES})
            list(APPEND inputs ${source_dir}/${file})
        endforeach()
        file(GLOB listing LIST_DIRECTORIES false CONFIGURE_DEPENDS ${source_dir}/*)
    endif()
    file(GLOB shared LIST_DIRECTORIES false CONFIGURE_DEPENDS ${root}/common/*)
    list(APPEND inputs ${shared} ${root}/proto/pref.proto)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs})

    # what the frozen snapshot includes that isn't in it comes first, outside of the rename: the standard library, the
    # project's `common/`, the protocol
    set(preincludes "")
    foreach(file ${PREF_FROZEN_BOT_FILES})
        file(STRINGS ${snapshot}/${file} lines REGEX "^[ \t]*#[ \t]*include")
        foreach(line ${lines})
            if(line MATCHES "<([^>]+)>")
                list(APPEND preincludes "#include <${CMAKE_MATCH_1}>")
            elseif(line MATCHES "\"([^\"]+)\"")
                set(included "${CMAKE_MATCH_1}")
                if(NOT EXISTS "${snapshot}/${included}")
                    if(included MATCHES "(^|/)bot(_[^/]*)?\\.hpp$")
                        message(FATAL_ERROR "Frozen header ${file} includes missing bot header ${included}")
                    endif()
                    list(APPEND preincludes "#include \"${included}\"")
                endif()
            endif()
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES preincludes)
    string(REPLACE ";" "\n" preincludes "${preincludes}")

    file(
        GENERATE
        OUTPUT ${out}/include/frozen_bot_include.hpp
        CONTENT
            "// Generated by frozen_bot.cmake: the frozen bot (${id}, ${bundle}) as pref::bot_frozen
#pragma once
${preincludes}

#define bot bot_frozen
#include \"${snapshot}/bot_turn.hpp\"
#undef bot
")

    # every build checks the pin again (the target has no output, so it always runs, before test_server is compiled)
    add_custom_target(
        pref_frozen_check
        COMMAND ${verify_command}
        COMMENT "Checking the frozen control of the arena"
        VERBATIM)
    add_dependencies(${TARGET} pref_frozen_check)

    target_sources(${TARGET} PRIVATE ${PROJECT_SOURCE_DIR}/tests/frozen_bot.cpp)
    target_include_directories(${TARGET} PRIVATE ${out}/include)
    target_compile_definitions(${TARGET} PRIVATE PREF_ARENA_FROZEN=1 "PREF_FROZEN_ID=\"${id} ${bundle}\"")
    set_source_files_properties(
        ${PROJECT_SOURCE_DIR}/tests/frozen_bot.cpp PROPERTIES OBJECT_DEPENDS "${snapshot_files}")
endfunction()
