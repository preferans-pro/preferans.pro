# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefadmin, the admin web tool, with a game server that runs its admin API: who may use it, what it shows of the
database and of the server, the actions it passes on, and what it does when the server is down."""

import json
import os
import re
import sqlite3
import subprocess
import sys
import time
import urllib.error
import urllib.request
from http.cookies import SimpleCookie
from pathlib import Path

import pytest

from conftest import free_port, wait_for_port

ADMIN_PASSWORD = 'admin password'
SESSION_IDLE = 4  # seconds: short, for the expiry to be seen


def run_cli(cli_path, db, *args):
    out = subprocess.run([str(cli_path), str(db), *args], capture_output=True, text=True, check=True)
    return out.stdout + out.stderr


def make_user(cli_path, db, name, password):
    return re.search(r'profileId: (\S+)', run_cli(cli_path, db, 'add', '--user', name, password)).group(1)


class Client:
    """A browser of the page: its cookie, the header of the page, the origin of the page"""

    def __init__(self, port, origin=None):
        self.base = f'http://127.0.0.1:{port}'
        self.origin = origin or self.base
        self.cookie = ''

    def request(self, method, path, payload=None, headers=None, csrf=True):
        data = json.dumps(payload).encode() if payload is not None else None
        request = urllib.request.Request(f'{self.base}/{path}', data=data, method=method)
        if data is not None:
            request.add_header('Content-Type', 'application/json')
        if csrf and method == 'POST':
            request.add_header('X-Prefadmin', '1')
            request.add_header('Origin', self.origin)
        if self.cookie:
            request.add_header('Cookie', self.cookie)
        for name, value in (headers or {}).items():
            request.add_header(name, value)
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                status, body, response_headers = response.status, response.read(), response.headers
        except urllib.error.HTTPError as error:
            status, body, response_headers = error.code, error.read(), error.headers
        if set_cookie := response_headers.get('Set-Cookie'):
            jar = SimpleCookie()
            jar.load(set_cookie)
            morsel = jar['prefadmin_session']
            self.cookie = f'prefadmin_session={morsel.value}' if morsel.value else ''
            self.set_cookie = set_cookie
        is_json = response_headers.get('Content-Type', '').startswith('application/json')
        return status, json.loads(body) if is_json else body, response_headers

    def get(self, path, **kwargs):
        return self.request('GET', path, **kwargs)

    def post(self, path, payload=None, **kwargs):
        return self.request('POST', path, payload if payload is not None else {}, **kwargs)

    def login(self, name='Admin', password=ADMIN_PASSWORD):
        return self.post('api/login', {'player_name': name, 'password': password})

    def act(self, action, **params):
        return self.post('api/action', {'action': action, 'params': params})


def wait_for(predicate, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return True
        time.sleep(0.1)
    return False


@pytest.fixture
def setup(project_dir, server_path, cli_path, tmp_path):
    db = tmp_path / 'game.db'
    admin = make_user(cli_path, db, 'Admin', ADMIN_PASSWORD)
    boris = make_user(cli_path, db, 'Boris', 'boris password')
    clara = make_user(cli_path, db, 'Clara', 'clara password')
    run_cli(cli_path, db, 'add', '--admin', admin)
    run_cli(cli_path, db, 'add', '--friend', admin, boris)
    game_port, admin_port, port = free_port(), free_port(), free_port()
    procs = {}

    def start_game_server():
        procs['game'] = subprocess.Popen(
            [str(server_path), '127.0.0.1', str(game_port), str(db), f'--admin-port={admin_port}'],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_for_port('127.0.0.1', admin_port, timeout=10.0)

    def stop_game_server():
        procs['game'].terminate()
        procs['game'].wait(timeout=10)

    start_game_server()
    env = {key: value for key, value in os.environ.items() if key != 'ANTHROPIC_API_KEY'}
    procs['admin'] = subprocess.Popen(
        [sys.executable, str(Path(project_dir) / 'tools' / 'prefadmin' / 'server.py'), str(db),
         '--port', str(port), '--game-server', f'127.0.0.1:{admin_port}', '--backup-dir', str(tmp_path / 'backups'),
         '--session-idle', str(SESSION_IDLE), '--login-failures', '3', '--login-window', '60'],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_for_port('127.0.0.1', port, timeout=10.0)

    class Setup:
        pass

    result = Setup()
    result.db, result.port, result.ids = db, port, {'admin': admin, 'boris': boris, 'clara': clara}
    result.start_game_server, result.stop_game_server = start_game_server, stop_game_server
    result.client = lambda **kwargs: Client(port, **kwargs)
    yield result
    for proc in procs.values():
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)


def query(db, sql, *params):
    with sqlite3.connect(db) as conn:
        return conn.execute(sql, params).fetchall()


def test_page_title_and_shared_logo(setup, project_dir):
    client = setup.client()
    page = client.get('')[1]
    assert '<title>PREFADMIN · Administration | Preferans Pro</title>' in page.decode()
    assert b'class="preferans-logo' in page
    assert b'class="preferans-logo-title">PREFERANS<' in page
    stylesheet = Path(project_dir) / 'client' / 'web' / 'preferans-logo.css'
    assert stylesheet.read_bytes() in page
    status, body, headers = client.get('preferans-logo.woff2')
    font = stylesheet.with_suffix('.woff2')
    assert (status, headers['Content-Type'], body) == (200, 'font/woff2', font.read_bytes())


def test_sidebar_destinations(setup):
    status, page, _ = setup.client().get('')
    assert status == 200
    assert b'href="/prefbuff/"' in page
    assert b'href="/"' in page


def test_login_and_what_is_shown(setup):
    client = setup.client()
    assert client.get('api/health')[0] == 200
    assert client.get('api/me')[0] == 401
    # not of the page: without its header, or from another origin
    assert client.post('api/login', {'player_name': 'Admin', 'password': ADMIN_PASSWORD}, csrf=False)[0] == 403
    assert setup.client(origin='https://evil.example').login()[0] == 403
    assert client.login(password='wrong')[0] == 401
    assert client.login(name='Boris', password='boris password')[0] == 401  # not an administrator
    status, body, _ = client.login()
    assert status == 200 and body['player_name'] == 'Admin'
    assert 'HttpOnly' in client.set_cookie and 'SameSite=Strict' in client.set_cookie
    assert client.get('api/me')[1]['player_id'] == setup.ids['admin']

    status, live, headers = client.get('api/live')
    assert status == 200 and live['error'] is None
    stats = live['result']
    assert stats['users'] == 3 and stats['max_tables'] > 0
    assert stats['process']['rss_bytes'] > 0 and stats['configuration']
    assert headers['Cache-Control'] == 'no-store'

    overview = client.get('api/overview')[1]
    assert overview['users'] == 3 and overview['admins'] == 1
    players = client.get('api/players')[1]
    assert [p['player_name'] for p in players] == ['Admin', 'Boris', 'Clara']
    assert players[0]['admin'] and players[0]['friends'] == 1
    player = client.get(f'api/players/{setup.ids["boris"]}')[1]
    assert player['profile']['player_name'] == 'Boris'
    assert player['relations']['friends'] == [{'player_id': setup.ids['admin'], 'player_name': 'Admin'}]
    assert client.get('api/players/nobody')[0] == 404
    assert 'days' in client.get('api/analytics')[1]
    assert client.get('api/seasons')[1][0]['current']
    assert client.get('api/moderation')[1]['bans'] == []
    # the events are written a second later, as everything the server changes
    assert wait_for(lambda: any(e['kind'] == 'admin-login' for e in client.get('api/moderation')[1]['audit']))
    assert client.get('api/database')[1]['version'] == 10
    log = client.get('api/log?max_lines=50')[1]['result']
    assert any('admin login' in line['text'] for line in log['lines'])

    assert client.post('api/logout')[0] == 200
    assert client.get('api/me')[0] == 401
    # the token of the session is revoked in the server, and so in the database a moment later
    assert wait_for(lambda: query(setup.db, 'SELECT count(*) FROM auth_tokens WHERE player_id = ?',
                                  setup.ids['admin']) == [(0,)])


def test_practice_games_are_not_games_of_the_season(setup):
    """Count each game once, including practice with one or two humans, but rank only competitive results."""
    boris, clara = setup.ids['boris'], setup.ids['clara']
    now = int(time.time())
    with sqlite3.connect(setup.db) as conn:
        for player_id, game_id, game_type, mmr in (
            (boris, 1, 1, 5), (clara, 1, 1, -5), (boris, 2, 2, 99), (clara, 2, 2, -99), (boris, 3, 2, 42)
        ):
            conn.execute('INSERT INTO user_games VALUES (?, ?, ?, ?, ?, 0, 0, 0, ?)',
                         (player_id, game_id, game_type, now, game_id * 600, mmr))
    client = setup.client()
    assert client.login()[0] == 200
    by_name = {p['player_name']: p for p in client.get('api/players')[1]}
    profile = by_name['Boris']
    assert (profile['games'], profile['practice_games'], profile['season_games'], profile['season_mmr']) == (1, 2, 1, 5)
    overview = client.get('api/overview')[1]
    assert (overview['games']['day'], overview['practice_games']['day']) == (1, 2)
    day = next(d for d in client.get('api/analytics')[1]['days'] if d['games'])
    assert (day['games'], day['practice_games'], day['game_minutes'], day['practice_game_minutes']) == (1, 2, 10, 25)
    player = client.get(f'api/players/{boris}')[1]
    assert [(g['id'], g['practice'], g['season'], g['mmr']) for g in player['games']] == [
        (3, True, None, 42), (2, True, None, 99), (1, False, player['season'], 5)]
    assert player['mmr_series'] == {str(player['season']): [[1, 5, now]]}
    assert player['practice_mmr_series'] == [[2, 99, now], [3, 141, now]]
    activity = player['calendar'][day['day']]
    assert (activity['games'], activity['practice_games']) == (1, 2)
    other, = player['co_players']
    assert (other['player_id'], other['games'], other['practice_games'], other['their_mmr']) == (clara, 1, 1, -5)
    season = client.get('api/seasons')[1][0]
    assert season['games'] == 1 and [row['mmr'] for row in season['standings']] == [5, -5]


def test_the_page_and_its_headers(setup):
    status, body, headers = setup.client().get('')
    assert status == 200
    csp = headers['Content-Security-Policy']
    nonce = re.search(r"script-src 'nonce-([^']+)'", csp).group(1)
    assert f'nonce="{nonce}"'.encode() in body and b'{{NONCE}}' not in body
    assert "frame-ancestors 'none'" in csp and "default-src 'none'" in csp
    assert headers['X-Frame-Options'] == 'DENY' and headers['X-Content-Type-Options'] == 'nosniff'
    # another nonce for every page
    assert setup.client().get('')[2]['Content-Security-Policy'] != csp


def test_failed_logins_are_limited(setup):
    client = setup.client()
    for _ in range(3):
        assert client.login(password='wrong')[0] == 401
    assert client.login()[0] == 429  # the right password too, for a while
    # by the address of the client, as nginx tells it, and by the name
    assert setup.client().login(name='Clara', password='x')[0] == 429
    other = setup.client()
    assert other.post('api/login', {'player_name': 'Admin', 'password': ADMIN_PASSWORD},
                      headers={'X-Real-IP': '203.0.113.7'})[0] == 429


def test_a_session_ends_unused(setup):
    client = setup.client()
    assert client.login()[0] == 200
    assert client.get('api/me')[0] == 200
    time.sleep(SESSION_IDLE + 1)
    assert client.get('api/me')[0] == 401


def test_actions_go_to_the_server(setup):
    client = setup.client()
    assert client.login()[0] == 200
    boris = setup.ids['boris']
    assert client.post('api/action', {'action': 'drop_tables'})[0] == 400
    assert client.act('kick', player_id=boris, bogus=1)[0] == 400
    status, body, _ = client.act('kick', player_id=boris)
    assert status == 409 and body['error'] == 'ADMIN_NOT_ONLINE'
    assert client.act('ban', player_id=setup.ids['admin'], hours=1)[1]['error'] == 'ADMIN_SELF'
    assert client.act('ban', player_id=boris, hours=2, reason='spam')[0] == 200
    assert wait_for(lambda: query(setup.db, 'SELECT banned, ban_reason FROM users WHERE player_id = ?', boris)
                    == [(1, 'spam')])
    bans = client.get('api/moderation')[1]['bans']
    assert [ban['player_name'] for ban in bans] == ['Boris'] and bans[0]['actor_name'] == 'Admin'
    assert client.act('unban', player_id=boris)[0] == 200
    status, body, _ = client.act('create_user', player_name='Dmitri', password='a long password')
    assert status == 200 and body['result']['player_id']
    assert client.act('create_user', player_name='Dmitri', password='a long password')[1]['error'] == 'ADMIN_NAME_TAKEN'
    assert client.act('set_flag', player_id=boris, flag='FLAG_SUBSCRIPTION', value=True)[0] == 200
    assert client.act('set_flag', player_id=boris, flag='NO_SUCH_FLAG', value=True)[0] == 400
    hello = {'en': 'Hello', 'ua': 'Привіт', 'ru': 'Привет'}
    assert client.act('announce', text='Hello', minutes=5)[0] == 400
    assert client.act('announce', text={'en': 'Hello'}, minutes=5)[0] == 400
    assert client.act('announce', text={**hello, 'de': 'Hallo'}, minutes=5)[0] == 400
    assert client.act('announce', text=hello, minutes=5)[0] == 200
    assert client.get('api/live')[1]['result']['announcement']['localized_text'] == hello
    assert client.act('announce')[0] == 200
    assert client.get('api/live')[1]['result']['announcement'] is None
    soon = {'en': 'back soon', 'ua': 'скоро повернемося', 'ru': 'скоро вернёмся'}
    assert client.act('set_maintenance', on=True, message={'ru': 'скоро вернёмся'})[0] == 400
    assert client.act('set_maintenance', on=True, message=soon)[0] == 200
    maintenance = client.get('api/live')[1]['result']['maintenance']
    assert maintenance['on'] and maintenance['message'] == soon
    assert client.act('start_season')[1]['error'] == 'ADMIN_NO_GAMES'
    assert wait_for(lambda: query(setup.db, "SELECT count(*) FROM users WHERE player_name = 'Dmitri'") == [(1,)])
    kinds = [event['kind'] for event in client.get('api/moderation')[1]['audit']]
    for kind in ('ban', 'unban', 'user-created', 'subscription', 'announcement', 'maintenance'):
        assert kind in kinds


def test_an_administrator_who_loses_the_flag_loses_the_session(setup):
    admin = setup.client()
    assert admin.login()[0] == 200
    boris = setup.ids['boris']
    assert admin.act('set_flag', player_id=boris, flag='FLAG_ADMIN', value=True)[0] == 200
    other = setup.client()
    assert other.login(name='Boris', password='boris password')[0] == 200
    assert other.get('api/players')[0] == 200
    assert admin.act('set_flag', player_id=boris, flag='FLAG_ADMIN', value=False)[0] == 200
    # once the change is in the database
    assert wait_for(lambda: other.get('api/me')[0] == 401)
    assert admin.act('set_flag', player_id=setup.ids['admin'], flag='FLAG_ADMIN', value=False)[1]['error'] \
        == 'ADMIN_LAST_ADMIN'


def test_without_the_game_server_the_history_is_shown(setup):
    client = setup.client()
    assert client.login()[0] == 200
    setup.stop_game_server()
    assert client.get('api/players')[0] == 200
    status, body, _ = client.get('api/live')
    assert status == 503 and body['offline']
    assert client.act('kick', player_id=setup.ids['boris'])[0] == 503
    assert setup.client().login()[0] == 503
    # the session ended by the stop of the server: its sessions are in the database
    assert query(setup.db, "SELECT count(*) FROM events WHERE kind = 'server-stop'") == [(1,)]


def test_a_backup_is_a_database(setup):
    client = setup.client()
    assert client.login()[0] == 200
    status, body, _ = client.post('api/backup')
    assert status == 200
    backup = Path(setup.db).parent / 'backups' / body['name']
    assert query(backup, 'SELECT count(*) FROM users') == [(3,)]
    assert body['backups'][0]['name'] == body['name']
    assert client.get('api/database')[1]['backups'][0]['name'] == body['name']
