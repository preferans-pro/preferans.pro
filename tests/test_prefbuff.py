# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefbuff, the viewer of the stats: who may see what, read of a database the way the server writes it."""

import hashlib
import json
import os
import re
import sqlite3
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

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
def prefbuff(project_dir, cli_path, tmp_path):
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
    proc = subprocess.Popen(
        [sys.executable, str(Path(project_dir) / 'tools' / 'prefbuff' / 'server.py'), str(db),
         '--host', '127.0.0.1', '--port', str(port)],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_for_port('127.0.0.1', port, timeout=10.0)
    except Exception:
        proc.kill()
        raise

    def get(path, as_player=None):
        request = urllib.request.Request(f'http://127.0.0.1:{port}/{path}')
        if as_player:
            request.add_header('Cookie', f'preferans_player_id={as_player}; preferans_auth_token={tokens[as_player]}')
        try:
            with urllib.request.urlopen(request, timeout=10) as response:
                body = response.read()
                return response.status, body
        except urllib.error.HTTPError as error:
            return error.code, error.read()

    get.ids = (alice, bob, carol)
    yield get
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


def test_who_may_see_what(prefbuff):
    alice, bob, carol = prefbuff.ids
    assert prefbuff('api/health') == (200, b'{"ok": true}')
    assert json.loads(prefbuff('api/version')[1])['version'] > 0
    status, body = prefbuff('')
    assert status == 200 and b'PREFBUFF' in body
    assert prefbuff('api/users')[0] == 401
    status, body = prefbuff('api/users', as_player=bob)
    assert status == 403 and json.loads(body)['subscription_required']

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
    # whoever has played in a season is ranked, however few their games
    assert sorted(set(by_cli.values())) == ['bronze', 'champion', 'gold', 'platinum', 'silver']
    assert by_cli[(1, names[0])] != 'unranked' and seasons[1][names[0]][1] == 9
