# SPDX-License-Identifier: AGPL-3.0-only
#
# Copyright (c) 2026 Oleksandr Kozlov

# Writes a version (VERSION+<commit>, or the commit alone without VERSION, with -dirty for uncommitted changes) as
# @PREF_VERSION@ into OUTPUT from INPUT. Run at every build (`cmake -P`), so that the version names the commit the
# program is built of, not the one its build directory was configured at; the file is written only when the version
# changes, so that nothing is rebuilt otherwise.
set(commit "unknown")
set(PREF_BUILD "")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY ${SOURCE_DIR}
        OUTPUT_VARIABLE hash
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE hashResult)
    if(hashResult EQUAL 0 AND NOT hash STREQUAL "")
        set(commit "${hash}")
        # `git status` compares the contents of the files whose times changed, unlike `git diff-index`, which counts
        # a file written again with the same contents (by clang-format, say) as changed
        execute_process(
            COMMAND ${GIT_EXECUTABLE} status --porcelain --untracked-files=no
            WORKING_DIRECTORY ${SOURCE_DIR}
            OUTPUT_VARIABLE changes
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(NOT changes STREQUAL "")
            string(APPEND commit "-dirty")
        endif()
        set(PREF_BUILD "${commit}")
    endif()
endif()
if(VERSION)
    set(PREF_VERSION "${VERSION}+${commit}")
else()
    set(PREF_VERSION "${commit}")
endif()
configure_file(${INPUT} ${OUTPUT} @ONLY)
