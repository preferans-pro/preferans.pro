# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

from pathlib import Path
from websockets import connect
import asyncio
import contextlib
import os
import re
import pytest
import socket
import subprocess
import sys
import time


def _load_pref_pb2():
    # Generate the stubs of pref.proto and of cpp_features.proto it imports: the
    # protobuf Python package doesn't ship cpp_features_pb2.
    root = Path(__file__).resolve().parents[1]
    gen_dir = Path(__file__).with_name('_generated')
    gen_dir.mkdir(exist_ok=True)
    protobuf_src = root / 'common' / 'deps' / 'protobuf' / 'src'
    subprocess.run(
        ['protoc', f'--python_out={gen_dir}', f'--proto_path={root / "proto"}',
         f'--proto_path={protobuf_src}', str(root / 'proto' / 'pref.proto'),
         str(protobuf_src / 'google' / 'protobuf' / 'cpp_features.proto')],
        check=True)
    sys.path.insert(0, str(gen_dir))
    import google.protobuf
    extra = gen_dir / 'google' / 'protobuf'
    if str(extra) not in google.protobuf.__path__:
        google.protobuf.__path__.append(str(extra))
    import pref_pb2
    return pref_pb2


pref_pb2 = _load_pref_pb2()


def pytest_addoption(parser):
    parser.addoption('--project-dir', action='store',
                     help='Path to the project')
    parser.addoption('--server-build-dir', type=Path, default=Path('build-dbg-server'),
                     help='Server build directory (absolute or relative to --project-dir)')


@pytest.fixture(scope='class')
def service_fixture(request):
    request.cls.project_dir = request.config.getoption('--project-dir')


@pytest.fixture(scope='session')
def project_dir(request):
    return request.config.getoption('--project-dir')


@pytest.fixture(scope='session')
def server_bin_dir(project_dir, request):
    return Path(project_dir) / request.config.getoption('--server-build-dir') / 'bin'


@pytest.fixture
def server_path(server_bin_dir):
    return server_bin_dir / 'server'


@pytest.fixture
def cli_path(server_bin_dir):
    return server_bin_dir / 'pref-cli'


def free_port():
    with contextlib.closing(socket.socket(socket.AF_INET, socket.SOCK_STREAM)) as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def wait_for_port(host, port, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        with contextlib.closing(socket.socket(socket.AF_INET, socket.SOCK_STREAM)) as sock:
            sock.settimeout(0.2)
            try:
                if sock.connect_ex((host, port)) == 0:
                    return
            except OSError:
                pass
        time.sleep(0.05)
    raise TimeoutError(f'Port {host}:{port} did not open within {timeout}s')


PASSWORD = 'password'


def make_database(cli, path, names):
    """A database with a user per name, all friends of each other (they can invite each other to a party)."""
    def run(*args):
        return subprocess.run([str(cli), str(path), *args], check=True,
                               capture_output=True, text=True)
    ids = []
    for name in names:
        out = run('add', '--user', name, PASSWORD)
        ids.append(re.search(r'profileId: (\S+)', out.stdout + out.stderr).group(1))
    for i, a in enumerate(ids):
        for b in ids[i + 1:]:
            run('add', '--friend', a, b)
    return ids


async def send_message(websocket, method, payload):
    msg = pref_pb2.Message()
    msg.method = method
    msg.payload = payload.SerializeToString()
    await websocket.send(msg.SerializeToString())


async def send_join(websocket, name):
    jr = pref_pb2.LoginRequest()
    jr.player_name = name
    jr.password = PASSWORD
    jr.accept_terms = True  # the users made with pref-cli haven't accepted the terms of use yet
    await send_message(websocket, 'LoginRequest', jr)


async def recv_message(websocket, timeout=5.0):
    data = await asyncio.wait_for(websocket.recv(), timeout=timeout)
    msg = pref_pb2.Message()
    msg.ParseFromString(data)
    return msg


async def recv_until(websocket, predicate, timeout=5.0):
    deadline = asyncio.get_event_loop().time() + timeout
    while True:
        remaining = deadline - asyncio.get_event_loop().time()
        if remaining <= 0:
            raise asyncio.TimeoutError('recv_until timed out')
        msg = await recv_message(websocket, remaining)
        if predicate(msg):
            return msg


async def open_client(port, name):
    ws = await connect(f'ws://127.0.0.1:{port}')
    await send_join(ws, name)
    return ws


@pytest.fixture
def server_proc(server_path, cli_path, tmp_path):
    host = '127.0.0.1'
    port = free_port()
    make_database(cli_path, tmp_path / 'game.db', ['Player0', 'Player1', 'Player2'])
    proc = subprocess.Popen(
        [str(server_path), host, str(port), str(tmp_path / 'game.db')],
        env={**os.environ},
    )
    try:
        wait_for_port(host, port, timeout=10.0)
    except Exception:
        proc.kill()
        proc.wait(timeout=2)
        raise
    yield port
    proc.terminate()
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
