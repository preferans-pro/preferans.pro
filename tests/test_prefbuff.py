# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefbuff, the viewer of the stats: who may see what, read of a database the way the server writes it."""

import hashlib
import datetime as dt
import json
import os
import re
import sqlite3
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path
from zoneinfo import ZoneInfo

import pytest

from conftest import PASSWORD, free_port, pref_pb2, wait_for_port


def make_users(cli_path, db, names):
    ids = []
    for name in names:
        out = subprocess.run([str(cli_path), str(db), 'add', '--user', name, PASSWORD], capture_output=True, text=True)
        ids.append(re.search(r'profileId: (\S+)', out.stdout + out.stderr).group(1))
    return ids


def add_token(db, player_id, token):
    token_hash = hashlib.blake2b(bytes.fromhex(token), digest_size=32).hexdigest()
    with sqlite3.connect(db) as conn:
        conn.execute('INSERT INTO auth_tokens VALUES (?, ?)', (player_id, token_hash))


@pytest.fixture
def prefbuff(project_dir, cli_path, tmp_path, request):
    db = tmp_path / 'game.db'
    alice, bob, carol = make_users(cli_path, db, ['Alice', 'Bob', 'Carol'])
    subprocess.run([str(cli_path), str(db), 'add', '--friend', alice, bob], check=True, capture_output=True)
    subprocess.run([str(cli_path), str(db), 'add', '--subscription', alice], check=True, capture_output=True)
    tokens = {alice: 'aa' * 32, bob: 'bb' * 32}
    for player_id, token in tokens.items():
        add_token(db, player_id, token)
    deal = pref_pb2.Deal()
    deal.id = 1
    deal.declarer_id = alice
    deal.contract = '6S'
    deal.scores[alice].mmr = 4
    with sqlite3.connect(db) as conn:
        for game_id, mmr in ((1, 4), (2, -2)):
            for player_id, sign in ((alice, 1), (bob, -1)):
                conn.execute('INSERT INTO user_games VALUES (?, ?, 1, ?, 600, 0, 0, 0, ?)',
                             (player_id, game_id, 1_700_000_000 + game_id, sign * mmr))
        conn.execute('INSERT INTO games VALUES (1)')
        conn.execute('INSERT INTO deals VALUES (1, 1, ?)', (deal.SerializeToString(),))
    port = free_port()
    env = {key: value for key, value in os.environ.items() if key != 'ANTHROPIC_API_KEY'}
    env['TZ'] = getattr(request, 'param', 'UTC')
    proc = subprocess.Popen(
        [sys.executable, str(Path(project_dir) / 'tools' / 'prefbuff' / 'server.py'), str(db),
         '--host', '127.0.0.1', '--port', str(port)],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_for_port('127.0.0.1', port, timeout=10.0)
    except Exception:
        proc.kill()
        raise

    def request(path, as_player=None, data=None):
        headers = {}
        body_bytes = None
        if data is not None:
            body_bytes = json.dumps(data).encode('utf-8')
            headers['Content-Type'] = 'application/json'
        req = urllib.request.Request(f'http://127.0.0.1:{port}/{path}', data=body_bytes, headers=headers)
        if as_player:
            req.add_header('Cookie', f'preferans_player_id={as_player}; preferans_auth_token={tokens[as_player]}')
        try:
            with urllib.request.urlopen(req, timeout=10) as response:
                body = response.read()
                return response.status, body
        except urllib.error.HTTPError as error:
            return error.code, error.read()

    request.ids = (alice, bob, carol)
    request.db = db
    request.tz = env['TZ']
    yield request
    proc.terminate()
    proc.wait(timeout=5)


def test_shared_logo(prefbuff, project_dir):
    page = prefbuff('')[1]
    assert b'href="preferans-logo.css"' in page
    assert b'class="preferans-logo' in page
    assert b'class="preferans-logo-title">PREFERANS<' in page
    stylesheet = Path(project_dir) / 'client' / 'web' / 'preferans-logo.css'
    assert prefbuff('preferans-logo.css') == (200, stylesheet.read_bytes())
    font = stylesheet.with_suffix('.woff2')
    assert prefbuff('preferans-logo.woff2') == (200, font.read_bytes())


def test_deployment_loads_prebuilt_protos(project_dir, tmp_path):
    bundle = tmp_path / 'protobuf'
    bundle.mkdir()
    (bundle / 'pref_pb2.py').write_text('marker = "prebuilt"\n')
    generated = tmp_path / 'generated'
    result = subprocess.run(
        [sys.executable, '-c',
         'from pathlib import Path; from prefdata import load_protos; '
         'print(load_protos(Path("generated"), ["pref.proto"])[0].marker)'],
        cwd=tmp_path,
        env={**os.environ, 'PYTHONPATH': str(Path(project_dir) / 'tools'),
             'PREFERANS_PROTOBUF_BUNDLE': str(bundle), 'PATH': ''},
        check=True, capture_output=True, text=True,
    )
    assert result.stdout.strip() == 'prebuilt'
    assert not generated.exists()


def test_who_may_see_what(prefbuff):
    alice, bob, carol = prefbuff.ids
    assert prefbuff('api/health') == (200, b'{"ok": true}')
    assert json.loads(prefbuff('api/version')[1])['version'] > 0
    status, body = prefbuff('')
    assert status == 200 and b'PREFBUFF' in body
    assert b'AI analysis requires a subscription.' in body
    assert b'The stats are for the players with a subscription.' not in body
    assert prefbuff('api/me')[0] == 401
    assert prefbuff('api/users')[0] == 401

    status, body = prefbuff('api/me', as_player=bob)
    assert status == 200 and json.loads(body) == {'player_id': bob, 'subscription': False, 'practice': False}
    status, body = prefbuff('api/me', as_player=alice)
    assert status == 200 and json.loads(body) == {'player_id': alice, 'subscription': True, 'practice': False}

    status, body = prefbuff('api/users', as_player=bob)
    assert status == 200
    assert [user['player_name'] for user in json.loads(body)] == ['Alice', 'Bob']
    assert json.loads(prefbuff('api/seasons', as_player=bob)[1])[0]['current']
    assert prefbuff(f'api/users/{alice}/games', as_player=bob)[0] == 200
    assert prefbuff(f'api/users/{carol}/games', as_player=bob)[0] == 403
    assert prefbuff('api/games/1', as_player=bob)[0] == 200

    assert prefbuff('api/analysis', data={'player_id': bob, 'stats': {}})[0] == 401
    status, body = prefbuff('api/analysis', as_player=bob, data={'player_id': bob, 'stats': {}})
    assert status == 403 and json.loads(body)['subscription_required'] is True
    assert prefbuff('api/analysis', as_player=alice, data={'player_id': alice})[0] == 400
    status, body = prefbuff('api/analysis', as_player=alice, data={'player_id': carol, 'stats': {}})
    assert status == 403 and not json.loads(body).get('subscription_required')
    status, body = prefbuff('api/analysis', as_player=alice, data={'player_id': alice, 'stats': {}})
    assert status == 500 and 'ANTHROPIC_API_KEY' in json.loads(body)['error']

    status, body = prefbuff('api/users', as_player=alice)
    assert status == 200
    users = json.loads(body)
    assert [user['player_name'] for user in users] == ['Alice', 'Bob']
    assert users[0]['total_mmr'] == 2 and users[0]['games_count'] == 2
    # no season is finished: nobody has a league
    assert users[0]['league'] is None and users[0]['champion_titles'] == 0 and users[0]['awards'] == []
    assert json.loads(prefbuff('api/seasons', as_player=alice)[1])[0]['current']
    assert prefbuff('api/users?season=7', as_player=alice)[0] == 400

    games = json.loads(prefbuff(f'api/users/{bob}/games', as_player=alice)[1])
    assert [game['id'] for game in games] == [2, 1]
    assert prefbuff(f'api/users/{carol}/games', as_player=alice)[0] == 403
    game = json.loads(prefbuff('api/games/1', as_player=alice)[1])
    assert game['deals'][0]['contract'] == '6S'
    assert game['player_names'][alice] == 'Alice'


def test_practice_games_are_shown_apart(prefbuff):
    """Games against bots (user_games.game_type 2) are kept for Prefbuff only: the seasons, the standings, the totals
    and the games of a player don't have them, and a view of their own (`?season=practice`) has nothing else."""
    alice, bob, carol = prefbuff.ids
    deal = pref_pb2.Deal()
    deal.id = 1
    deal.declarer_id = 'bot-1'
    deal.contract = '7H'
    for player_id in (alice, 'bot-1', 'bot-2'):
        deal.hands[player_id].cards.extend(['7S', '8S'])
        deal.scores[player_id].mmr = 5
    with sqlite3.connect(prefbuff.db) as conn:
        # early and big, in the range of the season: Alice and Bob (with a bot), Carol on her own
        for player_id, game_id, mmr in ((alice, 3, 500), (bob, 3, -500), (carol, 4, 900)):
            conn.execute('INSERT INTO user_games VALUES (?, ?, 2, ?, 600, 3, 2, 1, ?)',
                         (player_id, game_id, 1_000 + game_id, mmr))
        conn.execute('INSERT INTO games VALUES (3)')
        conn.execute('INSERT INTO deals VALUES (3, 1, ?)', (deal.SerializeToString(),))

    assert json.loads(prefbuff('api/me', as_player=alice)[1])['practice'] is True
    assert json.loads(prefbuff('api/me', as_player=bob)[1])['practice'] is True
    # the seasons: nothing of them changes
    seasons = json.loads(prefbuff('api/seasons', as_player=alice)[1])
    assert [(season['started'], season['ended']) for season in seasons] == [(1_700_000_001, 1_700_000_002)]
    users = json.loads(prefbuff('api/users', as_player=alice)[1])
    assert [(user['player_name'], user['games_count'], user['total_mmr']) for user in users] == [
        ('Alice', 2, 2), ('Bob', 2, -2)]
    games = json.loads(prefbuff(f'api/users/{alice}/games', as_player=alice)[1])
    assert [game['id'] for game in games] == [2, 1]
    assert {game['game_type'] for game in games} == {'RANKED_GAME'}
    users = json.loads(prefbuff('api/users?season=all', as_player=alice)[1])
    assert [(user['games_count'], user['total_mmr']) for user in users] == [(2, 2), (2, -2)]

    # the practice view: the practice games only, of the viewer and the friends, never of anyone else
    users = json.loads(prefbuff('api/users?season=practice', as_player=alice)[1])
    assert [(user['player_name'], user['games_count'], user['total_mmr']) for user in users] == [
        ('Alice', 1, 500), ('Bob', 1, -500)]
    games = json.loads(prefbuff(f'api/users/{alice}/games?season=practice', as_player=alice)[1])
    assert [(game['id'], game['game_type'], game['mmr'], game['pool'], game['dump'], game['whists'])
            for game in games] == [(3, 'PRACTICE_GAME', 500, 3, 2, 1)]
    assert json.loads(prefbuff(f'api/users/{bob}/games?season=practice', as_player=alice)[1])[0]['id'] == 3
    assert prefbuff(f'api/users/{carol}/games?season=practice', as_player=alice)[0] == 403
    assert prefbuff('api/games/4', as_player=alice)[0] == 403

    # the game of the viewer, with the bots, whom the page names
    game = json.loads(prefbuff('api/games/3', as_player=bob)[1])
    assert game['deals'][0]['contract'] == '7H'
    assert game['deals'][0]['declarer_name'] == 'Dealina'
    assert game['player_names'] == {alice: 'Alice', bob: 'Bob', 'bot-1': 'Dealina', 'bot-2': 'Vistera'}

    # a player who has none is not told of any
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('DELETE FROM user_games WHERE game_type = 2')
    assert json.loads(prefbuff('api/me', as_player=alice)[1])['practice'] is False


def test_admin_sees_every_player_and_game(prefbuff):
    """Administrators (users.admin = 1, not banned, database version >= 6) see every non-excluded player and every
    recorded game, including practice games and games whose players deleted their accounts."""
    alice, bob, carol = prefbuff.ids
    deleted_id = 'deleted-player-id'

    ranked_deal = pref_pb2.Deal()
    ranked_deal.id = 1
    ranked_deal.declarer_id = carol
    ranked_deal.contract = '7S'
    ranked_deal.scores[carol].mmr = 6

    practice_deal = pref_pb2.Deal()
    practice_deal.id = 1
    practice_deal.declarer_id = 'bot-1'
    practice_deal.contract = '8H'
    for pid in (carol, 'bot-1', 'bot-2'):
        practice_deal.hands[pid].cards.extend(['7S', '8S'])
        practice_deal.scores[pid].mmr = 3

    orphaned_deal = pref_pb2.Deal()
    orphaned_deal.id = 1
    orphaned_deal.declarer_id = deleted_id
    orphaned_deal.contract = '6D'
    orphaned_deal.hands[deleted_id].cards.extend(['9C', '10C'])
    orphaned_deal.scores[deleted_id].mmr = 2

    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('INSERT INTO user_games VALUES (?, 3, 1, 1700000003, 600, 1, 2, 3, 6)', (carol,))
        conn.execute('INSERT INTO games VALUES (3)')
        conn.execute('INSERT INTO deals VALUES (3, 1, ?)', (ranked_deal.SerializeToString(),))
        conn.execute('INSERT INTO user_games VALUES (?, 4, 2, 1700000004, 500, 2, 1, 0, 9)', (carol,))
        conn.execute('INSERT INTO games VALUES (4)')
        conn.execute('INSERT INTO deals VALUES (4, 1, ?)', (practice_deal.SerializeToString(),))
        conn.execute('INSERT INTO games VALUES (5)')
        conn.execute('INSERT INTO deals VALUES (5, 1, ?)', (orphaned_deal.SerializeToString(),))

    # Before admin is granted, neither Bob nor Alice can see Carol or her games or the orphaned game.
    assert json.loads(prefbuff('api/me', as_player=bob)[1]) == {
        'player_id': bob, 'subscription': False, 'practice': False}
    assert [u['player_name'] for u in json.loads(prefbuff('api/users', as_player=bob)[1])] == ['Alice', 'Bob']
    for game_id in (3, 4, 5):
        assert prefbuff(f'api/games/{game_id}', as_player=bob)[0] == 403
        assert prefbuff(f'api/games/{game_id}', as_player=alice)[0] == 403
    assert prefbuff(f'api/users/{carol}/games', as_player=bob)[0] == 403
    assert prefbuff(f'api/users/{carol}/games?season=practice', as_player=bob)[0] == 403

    # Grant admin to Bob (no subscription).
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET admin = 1 WHERE player_id = ?', (bob,))

    assert json.loads(prefbuff('api/me', as_player=bob)[1]) == {
        'player_id': bob, 'subscription': False, 'practice': True}
    users = json.loads(prefbuff('api/users', as_player=bob)[1])
    assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in users] == [
        ('Carol', 1, 6), ('Alice', 2, 2), ('Bob', 2, -2)]
    practice_users = json.loads(prefbuff('api/users?season=practice', as_player=bob)[1])
    assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in practice_users] == [
        ('Carol', 1, 9), ('Alice', 0, 0), ('Bob', 0, 0)]

    assert [g['id'] for g in json.loads(prefbuff(f'api/users/{carol}/games', as_player=bob)[1])] == [3]
    assert [g['id'] for g in json.loads(prefbuff(f'api/users/{carol}/games?season=practice', as_player=bob)[1])] == [4]
    assert prefbuff('api/users/no-such-user/games', as_player=bob)[0] == 404

    game3 = json.loads(prefbuff('api/games/3', as_player=bob)[1])
    assert game3['deals'][0]['contract'] == '7S' and game3['player_names'][carol] == 'Carol'
    game4 = json.loads(prefbuff('api/games/4', as_player=bob)[1])
    assert game4['deals'][0]['declarer_name'] == 'Dealina'
    assert game4['player_names'] == {carol: 'Carol', 'bot-1': 'Dealina', 'bot-2': 'Vistera'}
    game5 = json.loads(prefbuff('api/games/5', as_player=bob)[1])
    assert game5['deals'][0]['contract'] == '6D' and game5['player_names'] == {deleted_id: deleted_id}
    assert json.loads(prefbuff('api/games/2', as_player=bob)[1]) is None
    assert json.loads(prefbuff('api/games/999', as_player=bob)[1]) is None

    # AI analysis still requires a subscription even for an admin.
    status, body = prefbuff('api/analysis', as_player=bob, data={'player_id': carol, 'stats': {}})
    assert status == 403 and json.loads(body)['subscription_required'] is True

    # Grant admin to Alice (has subscription): analysis passes authorization for Carol, 404 for unknown user.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET admin = 1 WHERE player_id = ?', (alice,))
    status, body = prefbuff('api/analysis', as_player=alice, data={'player_id': carol, 'stats': {}})
    assert status == 500 and 'ANTHROPIC_API_KEY' in json.loads(body)['error']
    assert prefbuff('api/analysis', as_player=alice, data={'player_id': 'no-such-user', 'stats': {}})[0] == 404

    # Banned admin is locked out.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET banned = 1, banned_until = 0 WHERE player_id = ?', (bob,))
    assert prefbuff('api/users', as_player=bob)[0] == 401
    assert prefbuff('api/games/3', as_player=bob)[0] == 401

    # Revoking admin restores friend-only visibility immediately.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET banned = 0, admin = 0 WHERE player_id = ?', (bob,))
    assert json.loads(prefbuff('api/me', as_player=bob)[1]) == {
        'player_id': bob, 'subscription': False, 'practice': False}
    assert [u['player_name'] for u in json.loads(prefbuff('api/users', as_player=bob)[1])] == ['Alice', 'Bob']
    assert prefbuff(f'api/users/{carol}/games', as_player=bob)[0] == 403
    assert prefbuff('api/games/3', as_player=bob)[0] == 403

    # Before database version 6, nobody is treated as an admin even if users.admin = 1.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('PRAGMA user_version = 5')
    assert [u['player_name'] for u in json.loads(prefbuff('api/users', as_player=alice)[1])] == ['Alice', 'Bob']
    assert prefbuff(f'api/users/{carol}/games', as_player=alice)[0] == 403
    assert prefbuff('api/games/3', as_player=alice)[0] == 403


def test_suspension_and_subscription_changes(prefbuff):
    alice, bob, _ = prefbuff.ids
    analysis = {'player_id': alice, 'stats': {}}

    def update(sql, values):
        with sqlite3.connect(prefbuff.db) as conn:
            conn.execute(sql, values)

    # Populate the finished-season cache before changing authorization.
    assert prefbuff('api/users', as_player=alice)[0] == 200
    now = int(time.time()) + int(dt.datetime.now(ZoneInfo(prefbuff.tz)).utcoffset().total_seconds())
    for until in (0, now + 3600):
        update('UPDATE users SET banned = 1, banned_until = ? WHERE player_id = ?', (until, alice))
        for path in ('api/me', 'api/users', 'api/seasons', f'api/users/{alice}/games', 'api/games/1'):
            assert prefbuff(path, as_player=alice)[0] == 401
        assert prefbuff('api/analysis', as_player=alice, data=analysis)[0] == 401
        assert prefbuff('api/users', as_player=bob)[0] == 200

    update('UPDATE users SET banned_until = ? WHERE player_id = ?', (now - 60, alice))
    assert prefbuff('api/me', as_player=alice)[0] == 200
    assert prefbuff('api/analysis', as_player=alice, data=analysis)[0] == 500
    assert prefbuff('api/analysis', as_player=alice, data={'padding': 'x' * (1024 * 1024)})[0] == 413
    update('UPDATE users SET subscription = 0 WHERE player_id = ?', (alice,))
    assert prefbuff('api/users', as_player=alice)[0] == 200
    status, body = prefbuff('api/analysis', as_player=alice, data=analysis)
    assert status == 403 and json.loads(body)['subscription_required']
    update('UPDATE users SET subscription = 1 WHERE player_id = ?', (alice,))
    assert prefbuff('api/analysis', as_player=alice, data=analysis)[0] == 500

    # Before version 6 the server treats everyone as not banned.
    update('UPDATE users SET banned_until = 0 WHERE player_id = ?', (alice,))
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('PRAGMA user_version = 5')
    assert prefbuff('api/me', as_player=alice)[0] == 200


@pytest.mark.parametrize('prefbuff', ['Etc/GMT-8', 'Etc/GMT+8'], indirect=True)
def test_temporary_suspension_uses_data_clock(prefbuff):
    alice, _, _ = prefbuff.ids
    # Measure the wall clock in the server's explicit zone independently of its helper.
    wall = dt.datetime.now(ZoneInfo(prefbuff.tz)).replace(tzinfo=dt.UTC)
    now = int(wall.timestamp())
    for delta, expected in ((600, 401), (-600, 200)):
        with sqlite3.connect(prefbuff.db) as conn:
            conn.execute('UPDATE users SET banned = 1, banned_until = ? WHERE player_id = ?',
                         (now + delta, alice))
        assert prefbuff('api/me', as_player=alice)[0] == expected
        status, _ = prefbuff('api/analysis', as_player=alice, data={'player_id': alice, 'stats': {}})
        assert status == (401 if expected == 401 else 500)


def test_the_leagues_are_the_ones_of_the_game_server(project_dir, cli_path, tmp_path):
    """prefdata mirrors the rules of game_data.hpp: the leagues of pref-cli are the ones of the tools."""
    sys.path.insert(0, str(Path(project_dir) / 'tools'))
    import prefdata

    db = tmp_path / 'game.db'
    names = [f'p{i:02}' for i in range(40)]
    ids = dict(zip(names, make_users(cli_path, db, names)))
    # season 1: games 1-12, MMR with ties, some players with fewer games (ranked all the same); season 2: all level
    seasons = {
        1: {name: ((i * 37) % 23 - 8, 12 if i % 7 else 9) for i, name in enumerate(names)},
        2: {name: (0, 10) for name in names[:5]},
    }
    with sqlite3.connect(db) as conn:
        conn.execute('INSERT INTO seasons VALUES (1, 1700000000, 1)')
        conn.execute('INSERT INTO seasons VALUES (2, 1700100000, 13)')
        conn.execute('INSERT INTO seasons VALUES (3, 1700200000, 30)')
        for season, rows in seasons.items():
            first = 1 if season == 1 else 13
            for name, (mmr, games) in rows.items():
                for game in range(first, first + games):
                    conn.execute('INSERT INTO user_games VALUES (?, ?, 1, ?, 600, 0, 0, 0, ?)',
                                 (ids[name], game, 1_700_000_000 + game, mmr if game == first else 0))
        # practice games count for no season: the players with only these are ranked in none (here in season 2)
        for name in names[20:25]:
            conn.execute('INSERT INTO user_games VALUES (?, 25, 2, 1700000025, 600, 0, 0, 0, 999)', (ids[name],))
        conn.execute('INSERT INTO user_games VALUES (?, 26, 2, 1700000026, 600, 0, 0, 0, 999)', (ids['p00'],))
    out = subprocess.run([str(cli_path), str(db), 'show', '--seasons'], capture_output=True, text=True, check=True)
    by_cli = {}
    season = None
    for line in out.stdout.splitlines():
        if match := re.match(r'Season (\d+)', line):
            season = int(match.group(1))
        elif match := re.match(r'\s*(\d+)\. (\S+)\s*\|.*\|\s*(\w+)$', line):
            by_cli[(season, match.group(2))] = match.group(3).lower()
    for season, rows in seasons.items():
        standings = [{'player_id': ids[name], 'player_name': name, 'mmr': mmr, 'games': games}
                     for name, (mmr, games) in rows.items()]
        leagues = prefdata.season_leagues(standings)
        for name in rows:
            award = leagues.get(ids[name])
            assert by_cli[(season, name)] == (award['league'] if award else 'unranked'), (season, name)
    assert {by_cli[(2, name)] for name in names[:5]} == {'bronze'}
    assert {name for season, name in by_cli if season == 2} == set(names[:5])
    view = prefdata.DataView(prefdata.open_database(db))
    try:
        assert {row['player_id'] for row in view.season_standings(view.seasons()[1])} == {ids[n] for n in names[:5]}
        assert {row['mmr'] for row in view.season_standings(view.seasons()[1])} == {0}
        assert view.season_dates(view.seasons()[1]) == (1_700_000_013, 1_700_000_022)
    finally:
        view.close()
    # whoever has played in a season is ranked, however few their games
    assert sorted(set(by_cli.values())) == ['bronze', 'champion', 'gold', 'platinum', 'silver']
    assert by_cli[(1, names[0])] != 'unranked' and seasons[1][names[0]][1] == 9
