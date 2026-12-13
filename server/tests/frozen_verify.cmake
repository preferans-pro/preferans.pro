# SPDX-License-Identifier: AGPL-3.0-only
#
# Checks the frozen control of the arena (see frozen_bot.cmake). Run as a script at configure time and again at every
# build (the target `pref_frozen_check` that test_server depends on), so that a snapshot, a pinned commit or a shared
# file that changed after the configure stops the build instead of silently measuring something else:
#
#   cmake -DGIT=<git> -DROOT=<repository> -DREV=<full hash or empty> -DALLOW_DRIFT=<ON|OFF> -DSNAPSHOT=<dir>
#         -DSOURCE_DIR=<external snapshot or empty> -DFILES=<a,b,...> -DBUNDLE=<hash> -P frozen_verify.cmake
#
# It checks that the snapshot has every file, with the hash it was pinned with; that an external snapshot it was copied
# from still holds the same files; that, for a commit, the files are the commit's; and that the files the frozen bot
# shares with the current code (`common/`, `proto/pref.proto`) are those of the commit.

foreach(name GIT ROOT SNAPSHOT FILES BUNDLE)
    if(NOT DEFINED ${name})
        message(FATAL_ERROR "frozen_verify.cmake: ${name} is not given")
    endif()
endforeach()
string(REPLACE "," ";" files "${FILES}")
set(hint "Run cmake again to take a new snapshot (or remove PREF_ARENA_FROZEN_*).")

set(manifest "")
foreach(file ${files})
    if(NOT EXISTS ${SNAPSHOT}/${file})
        message(FATAL_ERROR "Frozen control: ${SNAPSHOT}/${file} is gone. ${hint}")
    endif()
    file(SHA256 ${SNAPSHOT}/${file} hash)
    string(APPEND manifest "${file} ${hash}\n")
endforeach()
string(SHA256 bundle "${manifest}")
if(NOT bundle STREQUAL BUNDLE)
    message(FATAL_ERROR "Frozen control: the snapshot has hash ${bundle}, not the pinned ${BUNDLE}. ${hint}")
endif()

if(SOURCE_DIR)
    foreach(file ${files})
        if(NOT EXISTS ${SOURCE_DIR}/${file})
            message(FATAL_ERROR "Frozen control: ${SOURCE_DIR}/${file} is gone, the snapshot was copied from it. ${hint}")
        endif()
        file(SHA256 ${SOURCE_DIR}/${file} outer)
        file(SHA256 ${SNAPSHOT}/${file} inner)
        if(NOT outer STREQUAL inner)
            message(FATAL_ERROR "Frozen control: ${SOURCE_DIR}/${file} changed since it was copied. ${hint}")
        endif()
    endforeach()
endif()

if(REV)
    get_filename_component(scratch ${SNAPSHOT} DIRECTORY)
    execute_process(
        COMMAND ${GIT} -C ${ROOT} cat-file -e "${REV}^{commit}"
        RESULT_VARIABLE status
        ERROR_QUIET)
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "Frozen control: commit ${REV} is not in ${ROOT}")
    endif()
    # the snapshot is the commit's files
    foreach(file ${files})
        execute_process(
            COMMAND ${GIT} -C ${ROOT} show ${REV}:server/src/${file}
            OUTPUT_FILE ${scratch}/verify.tmp
            RESULT_VARIABLE status)
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "Frozen control: ${REV} has no server/src/${file}")
        endif()
        file(SHA256 ${scratch}/verify.tmp expected)
        file(SHA256 ${SNAPSHOT}/${file} actual)
        if(NOT expected STREQUAL actual)
            message(FATAL_ERROR "Frozen control: ${file} of the snapshot is not that of ${REV}. ${hint}")
        endif()
    endforeach()
    file(REMOVE ${scratch}/verify.tmp)
    # what it shares with the current code: changed or new files of `common/` and the protocol
    execute_process(
        COMMAND ${GIT} -C ${ROOT} diff --name-only ${REV} -- common ":(exclude)common/deps" proto/pref.proto
        OUTPUT_VARIABLE drift
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE status)
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "Frozen control: git diff against ${REV} failed")
    endif()
    execute_process(
        COMMAND ${GIT} -C ${ROOT} ls-files --others --exclude-standard -- common ":(exclude)common/deps"
        OUTPUT_VARIABLE untracked
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    string(STRIP "${drift}\n${untracked}" drift)
    if(drift)
        string(REPLACE "\n" " " drift "${drift}")
        if(NOT ALLOW_DRIFT)
            message(
                FATAL_ERROR
                    "Frozen control ${REV} is not genuine: files it includes differ now: ${drift}. "
                    "Set -DPREF_ARENA_FROZEN_ALLOW_SHARED_DRIFT=ON to take them as they are.")
        endif()
    endif()
endif()
