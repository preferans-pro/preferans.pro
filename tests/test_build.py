# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2026 Oleksandr Kozlov

import re
from pathlib import Path

import pytest

GENERATED = '${CMAKE_CURRENT_BINARY_DIR}/generated'
SOURCE_ROOT = '${PROJECT_SOURCE_DIR}/..'


def include_directories(cmake_lists, target):
    """The include directories of the target that aren't of a dependency (SYSTEM), in the order of the file."""
    text = Path(cmake_lists).read_text(encoding='utf-8')
    result = []
    for arguments in re.findall(r'target_include_directories\(\s*' + re.escape(target) + r'\s+([^)]*)\)', text):
        words = arguments.split()
        if 'SYSTEM' in words:
            continue
        result += [word for word in words if word not in ('PUBLIC', 'PRIVATE', 'INTERFACE')]
    return result


@pytest.mark.parametrize('cmake_lists, target', [('client/CMakeLists.txt', 'client'), ('server/CMakeLists.txt', 'serverlib')])
def test_generated_protobuf_code_goes_before_the_source_tree(project_dir, cmake_lists, target):
    """`common/proto.hpp` includes "proto/pref.pb.h", which every build generates into its own directory. Older
    builds generated it into `proto/` of the source tree, where a copy of theirs may be left (git ignores it): with
    the source tree first, a build compiled against that header and its own `pref.pb.cc`."""
    directories = include_directories(Path(project_dir) / cmake_lists, target)
    assert GENERATED in directories and SOURCE_ROOT in directories
    assert directories.index(GENERATED) < directories.index(SOURCE_ROOT)
