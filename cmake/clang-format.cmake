# SPDX-License-Identifier: AGPL-3.0-only
#
# Copyright (c) 2025 Oleksandr Kozlov

find_program(CLANG_FORMAT_PROGRAM clang-format)

if(NOT CLANG_FORMAT_PROGRAM)
    message(FATAL_ERROR "No program 'clang-format' found")
endif()

set(FIND_SOURCES
    "find . -type f \\( -iname \\*.cpp -o -iname \\*.hpp -o -iname \\*.h \\) -not -path '*build*' -not -path '*deps*' -not -path '*proto*' -not -path '*/.[!.]*' -print0"
)

add_custom_target(clang-format
    VERBATIM
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/.."
    COMMAND bash -c "${FIND_SOURCES} | xargs -0 -r \"${CLANG_FORMAT_PROGRAM}\" -i")
