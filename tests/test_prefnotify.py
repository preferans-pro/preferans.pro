# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefnotify, which tells a Telegram chat what happens in the game: what it reads of a database made by pref-cli,
what it leaves out, and how it sends (to a Telegram of the test)."""

import importlib.util
import json
import os
import sqlite3
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest

from conftest import make_database

NOW = int(time.time())


@pytest.fixture(scope='module')
def prefnotify(project_dir):
    path = Path(project_dir) / 'tools' / 'prefnotify.py'
    spec = importlib.util.spec_from_file_location('prefnotify', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Data:
    """The database, written to as the server does it: every write is a new version of the data"""

    def __init__(self, cli_path, path):
        self.path = path
        self.ids = dict(zip(('alice', 'bob', 'carol'), make_database(cli_path, path, ['alice', 'bob', 'carol'])))
        self.clock = 0

    def write(self, sql, *params):
        db = sqlite3.connect(self.path)
        with db:
            db.execute(sql, params)
        db.close()
        # the versions of the data are the times of its files: make each write a later one
        self.clock += 1
        stamp = time.time_ns() + self.clock * 1_000_000_000
        os.utime(self.path, ns=(stamp, stamp))

    def event(self, kind, player='', actor='', old='', new='', number=0, when=NOW):
        self.write(
            'INSERT INTO events (time, kind, player_id, actor_id, old_value, new_value, number) '
            'VALUES (?, ?, ?, ?, ?, ?, ?)',
            when, kind, self.ids.get(player, player), self.ids.get(actor, actor), old, new, number)

    def login(self, player, kind='token', when=NOW, duration=-1):
        self.write(
            "INSERT INTO logins (player_id, started, duration, kind, client, client_version) "
            "VALUES (?, ?, ?, ?, 'web', '1')",
            self.ids[player], when, duration, kind)

    def game(self, game_id, players, game_type=1, when=NOW):
        db = sqlite3.connect(self.path)
        with db:
            for player in players:
                db.execute(
                    'INSERT INTO user_games (player_id, game_id, game_type, timestamp, duration, pool, dump, whists, '
                    'mmr) VALUES (?, ?, ?, ?, 0, 0, 0, 0, 0)',
                    (self.ids[player], game_id, game_type, when))
        db.close()
        self.write('UPDATE users SET last_seen = last_seen')


@pytest.fixture
def data(cli_path, tmp_path):
    return Data(cli_path, tmp_path / 'game.db')


def watcher(prefnotify, data, categories=None, ignored=(), quiet=300):
    return prefnotify.Watcher(data.path, set(categories or prefnotify.CATEGORIES), set(ignored), quiet)


def test_only_what_happens_later_is_told(prefnotify, data):
    data.event('sign-up', 'alice', 'alice', new='alice')
    data.login('alice')
    data.game(1, ['alice', 'bob', 'carol'])
    watch = watcher(prefnotify, data)
    assert watch.poll() == []
    data.game(2, ['alice', 'bob', 'carol'])
    assert watch.poll() == ['🃏 Game #2 started: alice, bob, carol']
    assert watch.poll() == []


def test_a_restart_with_the_server_is_told(prefnotify, data):
    """A deployment stops Prefnotify before the server, whose start may be written before Prefnotify watches again"""
    data.event('server-stop', when=NOW - prefnotify.RESTART_WINDOW - 60)  # long ago
    data.event('server-start', new='old', when=NOW - prefnotify.RESTART_WINDOW - 50)
    assert watcher(prefnotify, data).poll() == []
    data.event('server-stop', when=NOW - 100)  # of the deployment before, told then
    data.event('server-start', new='Debug', when=NOW - 90)
    data.event('server-stop', when=NOW - 10)
    watch = watcher(prefnotify, data)  # it starts before the server does
    assert watch.poll() == ['🛑 The server stopped']
    data.event('server-start', new='Release', when=NOW - 5)
    assert watch.poll() == ['🚀 The server started (Release)']
    watch = watcher(prefnotify, data)  # it starts after the server did, and nothing is written since
    assert watch.poll() == ['🛑 The server stopped', '🚀 The server started (Release)']
    assert watch.poll() == []


def test_events_sessions_and_games(prefnotify, data):
    watch = watcher(prefnotify, data)
    data.event('server-start', new='Debug', when=NOW)
    data.event('sign-up', 'alice', 'alice', new='alice', when=NOW + 1)
    data.login('alice', kind='sign-up', when=NOW + 1)
    data.login('bob', when=NOW + 2)
    data.game(1, ['alice'], game_type=prefnotify.prefdata.PRACTICE_GAME_TYPE, when=NOW + 3)
    data.event('rename', 'bob', 'bob', old='bob', new='robert', when=NOW + 4)
    data.event('password-changed', 'bob', 'bob', when=NOW + 4)
    data.event('maintenance', actor='carol', new='an update', number=1, when=NOW + 5)
    data.event('maintenance', actor='carol', when=NOW + 6)
    data.event('account-deleted', 'gone', 'gone', old='dave', when=NOW + 7)
    data.event('server-stop', when=NOW + 8)
    assert watch.poll() == [
        '🚀 The server started (Debug)',
        '🆕 alice signed up',
        '🟢 bob is online',
        '🤖 Practice game #1 started: alice',
        '✏️ bob is now robert',
        '🔧 Maintenance: an update',
        '🔧 Maintenance is over',
        '❌ dave deleted the account',
        '🛑 The server stopped',
    ]


def test_a_player_who_connects_again_is_not_online_again(prefnotify, data):
    data.login('carol', when=NOW - 7200)  # online already when the tool starts, for two hours
    watch = watcher(prefnotify, data)
    data.login('carol', when=NOW)  # another tab, or a lost connection the server hasn't noticed
    data.login('alice', when=NOW, duration=3600)
    assert watch.poll() == ['🟢 alice is online']
    data.login('alice', when=NOW + 3602, duration=10)  # a reload after an hour
    assert watch.poll() == []
    data.login('alice', when=NOW + 3612 + 299, duration=10)
    assert watch.poll() == []
    data.login('alice', when=NOW + 3921 + 300)  # gone for 5 minutes
    assert watch.poll() == ['⚪ alice is offline (was online for 1 h 5 min)', '🟢 alice is online']
    # the sessions that were on ended with the server
    data.event('server-stop', when=NOW + 9000)
    data.event('server-start', when=NOW + 9030)
    watch.poll()
    data.login('alice', when=NOW + 9040)
    data.login('carol', when=NOW + 9300)
    assert watch.poll() == ['⚪ carol is offline (was online for 4 h 30 min)', '🟢 carol is online']


def test_a_player_who_has_left_is_offline(prefnotify, data):
    gone = 300 + prefnotify.WRITE_DELAY
    watch = watcher(prefnotify, data)
    data.login('alice', when=NOW)
    data.login('bob', when=NOW)
    assert watch.poll(NOW + 9000) == ['🟢 alice is online', '🟢 bob is online']  # and they still are
    data.write('UPDATE logins SET duration = 600 WHERE id = 1')
    assert watch.poll(NOW + 600 + gone - 1) == []
    data.login('alice', when=NOW + 890, duration=10)  # back in time: the same visit goes on
    assert watch.poll(NOW + 600 + gone) == []
    # nothing is written when the time is over; it is told once
    assert watch.poll(NOW + 900 + gone) == ['⚪ alice is offline (was online for 15 min)']
    assert watch.poll(NOW + 900 + gone) == []
    data.event('server-stop', when=NOW + 3600)  # and nobody comes back
    assert watch.poll(NOW + 3600 + gone) == ['🛑 The server stopped', '⚪ bob is offline (was online for 1 h)']


def test_who_left_around_a_start_of_the_tool_is_offline(prefnotify, data):
    data.login('alice', when=NOW - 7200, duration=100)  # gone long ago, told then
    data.login('bob', when=NOW - 600, duration=580)
    data.login('carol', when=NOW - 600)
    watch = watcher(prefnotify, data)
    assert watch.poll(NOW + 9000) == ['⚪ bob is offline (was online for 9 min)']
    data.write('UPDATE logins SET duration = 630 WHERE player_id = ?', data.ids['carol'])
    watch = watcher(prefnotify, data, categories=['online'])
    assert watch.poll(NOW + 9000) == []  # not asked for
    watch = watcher(prefnotify, data, ignored=['carol'])
    assert watch.poll(NOW + 9000) == ['⚪ bob is offline (was online for 9 min)']


def test_every_session_is_told_without_a_quiet_time(prefnotify, data):
    watch = watcher(prefnotify, data, quiet=0)
    data.login('alice', when=NOW)
    data.login('alice', when=NOW)
    assert watch.poll() == ['🟢 alice is online'] * 2


def test_categories_and_ignored_players(prefnotify, data):
    watch = watcher(prefnotify, data, categories=['game', 'online'], ignored=['Alice'])
    data.event('sign-up', 'bob', 'bob', new='bob')
    data.login('bob', kind='sign-up')  # told as a session: sign-ups aren't asked for
    data.login('alice')
    data.event('server-start')
    data.game(1, ['alice'], game_type=prefnotify.prefdata.PRACTICE_GAME_TYPE)
    data.game(2, ['alice', 'bob', 'carol'], when=NOW + 1)
    assert watch.poll() == ['🟢 bob is online', '🃏 Game #2 started: alice, bob, carol']


def test_players_ignored_by_id(prefnotify, data):
    """An ID stays when the name changes: the whole of it or its beginning, in any case"""
    alice = data.ids['alice']
    for ignored in (alice, alice[:4].upper()):
        watch = prefnotify.Watcher(data.path, set(prefnotify.CATEGORIES), set(), 0, {ignored})
        data.event('rename', 'alice', 'alice', old='alice', new='alicia')
        data.write('UPDATE users SET player_name = ? WHERE player_id = ?', 'alicia', alice)
        data.login('alice')
        data.login('bob')
        data.game(watch.game_id + 1, ['alice'], game_type=prefnotify.prefdata.PRACTICE_GAME_TYPE)
        data.game(watch.game_id + 2, ['alice', 'bob', 'carol'], when=NOW + 1)
        data.event('account-deleted', 'alice', 'alice', old='alicia', when=NOW + 2)
        assert watch.poll(NOW) == [
            '🟢 bob is online', f'🃏 Game #{watch.game_id} started: alicia, bob, carol']


def test_no_data_yet_and_data_replaced(prefnotify, data, tmp_path):
    watch = prefnotify.Watcher(tmp_path / 'none.db', set(prefnotify.CATEGORIES), set(), 300)
    assert watch.poll() == []
    data.game(5, ['alice', 'bob', 'carol'])
    watch = watcher(prefnotify, data)
    data.write('DELETE FROM user_games')  # the game is voided: the next one takes its ID
    assert watch.poll() == []
    data.game(5, ['alice', 'bob', 'carol'])
    assert watch.poll() == ['🃏 Game #5 started: alice, bob, carol']


def test_join_messages(prefnotify):
    assert prefnotify.join_messages([]) == []
    assert prefnotify.join_messages(['a', 'b']) == ['a\nb']
    long = 'x' * (prefnotify.MESSAGE_LIMIT - 1)
    assert prefnotify.join_messages([long, 'b', 'c']) == [long, 'b\nc']


class FakeTelegram:
    """A Bot API that answers each request with the next of `answers` (200 when there are no more)"""

    def __init__(self):
        self.requests = []
        self.answers = []
        fake = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                fake.requests.append((self.path, body))
                status, answer = fake.answers.pop(0) if fake.answers else (200, {'ok': True})
                payload = json.dumps(answer).encode()
                self.send_response(status)
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *args):
                pass

        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.url = f'http://127.0.0.1:{self.server.server_port}'
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


@pytest.fixture
def telegram():
    fake = FakeTelegram()
    yield fake
    fake.close()


def test_sending(prefnotify, telegram, capsys):
    sender = prefnotify.Telegram(telegram.url, 'TOKEN', '42')
    sender.add(['one', 'two'])
    assert sender.flush()
    assert telegram.requests == [
        ('/botTOKEN/sendMessage', {'chat_id': '42', 'text': 'one', 'disable_web_page_preview': True}),
        ('/botTOKEN/sendMessage', {'chat_id': '42', 'text': 'two', 'disable_web_page_preview': True}),
    ]

    # too many requests: the message waits, and goes first afterwards
    telegram.requests.clear()
    telegram.answers.append((429, {'ok': False, 'description': 'Too Many Requests', 'parameters': {'retry_after': 7}}))
    sender.add(['three', 'four'])
    assert not sender.flush()
    assert sender.delay == 7
    assert not sender.flush() and len(telegram.requests) == 1  # not before its time
    sender.retry_at = 0
    assert sender.flush()
    assert [body['text'] for _, body in telegram.requests] == ['three', 'three', 'four']

    # a message Telegram refuses is dropped, the next one is sent
    telegram.requests.clear()
    telegram.answers.append((400, {'ok': False, 'description': 'Bad Request: chat not found'}))
    sender.add(['five', 'six'])
    assert sender.flush() and sender.refused == 1
    assert [body['text'] for _, body in telegram.requests] == ['five', 'six']
    assert 'TOKEN' not in capsys.readouterr().err

    # Telegram can't be reached: the messages wait, the oldest are dropped
    telegram.close()
    sender.add([str(n) for n in range(prefnotify.QUEUE_LIMIT + 5)])
    assert not sender.flush()
    assert len(sender.queue) == prefnotify.QUEUE_LIMIT and sender.queue[0] == '5'
    assert 'TOKEN' not in capsys.readouterr().err


def run_tool(project_dir, *args, env=None):
    clean = {k: v for k, v in os.environ.items() if not k.startswith('TELEGRAM_')}
    return subprocess.run(
        [sys.executable, str(Path(project_dir) / 'tools' / 'prefnotify.py'), *map(str, args)],
        capture_output=True, text=True, env={**clean, **(env or {})}, timeout=30)


def test_command_line(project_dir, telegram, tmp_path):
    db = tmp_path / 'game.db'
    assert run_tool(project_dir, '--help').returncode == 0
    assert run_tool(project_dir, db, '--events', 'games').returncode == 2
    assert run_tool(project_dir, db, '--poll', '0').returncode == 2
    assert run_tool(project_dir, db, '--ignore-id', 'abc').returncode == 2
    out = run_tool(project_dir, db)
    assert out.returncode == 1 and 'TELEGRAM_BOT_TOKEN' in out.stderr

    env = {'TELEGRAM_BOT_TOKEN': 'TOKEN', 'TELEGRAM_CHAT_ID': '-100'}
    assert run_tool(project_dir, db, '--test', '--api-url', telegram.url, env=env).returncode == 0
    assert telegram.requests[0][1]['chat_id'] == '-100'
    telegram.answers.append((401, {'ok': False, 'description': 'Unauthorized'}))
    out = run_tool(project_dir, db, '--test', '--api-url', telegram.url, env=env)
    assert out.returncode == 1 and 'Unauthorized' in out.stderr and 'TOKEN' not in out.stderr
    assert run_tool(project_dir, db, '--test', '--dry-run').stdout.strip() == '✅ Prefnotify can write here'


def test_watching(project_dir, data, telegram):
    """The tool as it runs: it tells what is written while it watches"""
    env = {**os.environ, 'TELEGRAM_BOT_TOKEN': 'TOKEN', 'TELEGRAM_CHAT_ID': '42'}
    proc = subprocess.Popen(
        [sys.executable, str(Path(project_dir) / 'tools' / 'prefnotify.py'), str(data.path), '--poll', '0.1',
         '--api-url', telegram.url],
        stderr=subprocess.PIPE, text=True, env=env)
    try:
        assert 'watching' in proc.stderr.readline()
        data.login('alice')
        data.game(1, ['alice', 'bob', 'carol'], when=NOW + 1)
        deadline = time.monotonic() + 10
        while sum(body['text'].count('\n') + 1 for _, body in telegram.requests) < 2 and time.monotonic() < deadline:
            time.sleep(0.05)
        assert '\n'.join(body['text'] for _, body in telegram.requests) == (
            '🟢 alice is online\n🃏 Game #1 started: alice, bob, carol')
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        proc.stderr.close()


def test_deploy_unit(project_dir):
    """The unit scripts/deploy.sh installs: it runs only with its settings, which give the bot, the chat and the
    options, and it is one of the services the deployment starts and stops without root"""
    script = (
        'source "$1"; base=/srv/p data=/srv/p/data user=pref db=/srv/p/data/game.db; '
        'render_unit prefnotify; echo "services: ${SERVICES[*]}"')
    out = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', str(Path(project_dir) / 'scripts' / 'deploy.sh')],
        capture_output=True, text=True, check=True).stdout.splitlines()
    assert 'ConditionPathExists=/srv/p/prefnotify.env' in out
    assert 'EnvironmentFile=/srv/p/prefnotify.env' in out
    assert 'ExecStart=/usr/bin/python3 /srv/p/current/tools/prefnotify.py /srv/p/data/game.db $PREFNOTIFY_OPTIONS' in out
    assert 'User=pref' in out and not any('@' in line for line in out)
    assert out[-1] == 'services: server prefbuff prefadmin prefnotify'
