# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefhttp, which serves the files of the client for a local run: the browser must ask for every file anew."""

import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

import pytest

from conftest import free_port, wait_for_port


@pytest.fixture
def site(project_dir, tmp_path):
    (tmp_path / 'index.html').write_text('the first build')
    port = free_port()
    tool = Path(project_dir) / 'tools' / 'prefhttp.py'
    process = subprocess.Popen([sys.executable, str(tool), str(tmp_path), '--port', str(port)])
    try:
        wait_for_port('127.0.0.1', port)
        yield tmp_path, f'http://127.0.0.1:{port}/'
    finally:
        process.terminate()
        process.wait(10)


def test_files_are_checked_for_changes(site):
    directory, url = site
    with urllib.request.urlopen(url, timeout=5) as answer:
        assert answer.read() == b'the first build'
        assert answer.headers['Cache-Control'] == 'no-cache'
        modified = answer.headers['Last-Modified']

    # unchanged: the browser keeps its copy, and asks again the next time
    with pytest.raises(urllib.error.HTTPError) as error:
        urllib.request.urlopen(urllib.request.Request(url, headers={'If-Modified-Since': modified}), timeout=5)
    assert error.value.code == 304
    assert error.value.headers['Cache-Control'] == 'no-cache'

    (directory / 'index.html').write_text('the next build')
    with urllib.request.urlopen(url, timeout=5) as answer:
        assert answer.read() == b'the next build'


def test_missing_directory_is_an_error(project_dir, tmp_path):
    tool = Path(project_dir) / 'tools' / 'prefhttp.py'
    result = subprocess.run([sys.executable, str(tool), str(tmp_path / 'none')], capture_output=True, text=True, timeout=10)
    assert result.returncode == 2
    assert 'no such directory' in result.stderr
