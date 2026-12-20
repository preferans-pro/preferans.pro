# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefbuff, the viewer of the stats: who may see what, read of a database the way the server writes it."""

import base64
import hashlib
import datetime as dt
import json
import os
import re
import shutil
import sqlite3
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

import pytest

from conftest import PASSWORD, free_port, pref_pb2, wait_for_port

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import prefdata  # noqa: E402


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
        conn.execute('INSERT INTO deals VALUES (1, 1, ?)', (prefdata.deal_to_row(pref_pb2, deal),))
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


def test_page_title_and_shared_logo(prefbuff, project_dir):
    page = prefbuff('')[1]
    assert '<title>PREFBUFF · Player statistics | Preferans Pro</title>' in page.decode()
    assert b'href="preferans-logo.css"' in page
    assert b'class="preferans-logo' in page
    assert b'class="preferans-logo-title">PREFERANS<' in page
    stylesheet = Path(project_dir) / 'client' / 'web' / 'preferans-logo.css'
    assert prefbuff('preferans-logo.css') == (200, stylesheet.read_bytes())
    font = stylesheet.with_suffix('.woff2')
    assert prefbuff('preferans-logo.woff2') == (200, font.read_bytes())


def test_sidebar_destinations(prefbuff):
    status, page = prefbuff('')
    assert status == 200
    assert re.search(rb'<a\b[^>]*id="game-link"[^>]*href="/"[^>]*>', page)
    assert re.search(rb'<a\b[^>]*id="prefadmin-link"[^>]*href="/prefadmin/"[^>]*\bhidden\b[^>]*>', page)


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
    assert status == 200 and json.loads(body) == {
        'player_id': bob, 'admin': False, 'subscription': False, 'practice': False}
    status, body = prefbuff('api/me', as_player=alice)
    assert status == 200 and json.loads(body) == {
        'player_id': alice, 'admin': False, 'subscription': True, 'practice': False}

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


def test_avatars_follow_player_visibility(prefbuff, cli_path):
    alice, bob, carol = prefbuff.ids
    image = base64.b64decode(
        'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jRZkAAAAASUVORK5CYII='
    )
    with sqlite3.connect(prefbuff.db) as conn:
        conn.executemany('INSERT INTO avatars (player_id, version, image) VALUES (?, ?, ?)',
                         [(alice, 7, image), (carol, 8, image)])

    def avatar(player_id, viewer=None):
        return prefbuff(f'api/avatar/{player_id}?v=7', as_player=viewer)

    users = json.loads(prefbuff('api/users', as_player=bob)[1])
    assert {u['player_id']: u['avatar_version'] for u in users} == {alice: 7, bob: 0}
    assert avatar(alice)[0] == 401
    assert avatar(alice, alice) == avatar(alice, bob) == (200, image)
    assert avatar(bob, alice)[0] == 404
    assert avatar(carol, bob)[0] == 403

    subprocess.run([str(cli_path), str(prefbuff.db), 'add', '--admin', bob], check=True, capture_output=True)
    assert avatar(carol, bob) == (200, image)
    users = json.loads(prefbuff('api/users?scope=friends', as_player=bob)[1])
    assert {u['player_id'] for u in users} == {alice, bob}

    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('DELETE FROM avatars WHERE player_id = ?', (alice,))
    assert avatar(alice, bob)[0] == 404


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
        conn.execute('INSERT INTO deals VALUES (3, 1, ?)', (prefdata.deal_to_row(pref_pb2, deal),))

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
    assert {user['player_name']: (user['games_count'], user['total_mmr']) for user in users} == {
        'Alice': (1, 500), 'Bob': (1, -500), 'Dealina': (1, 5), 'Vistera': (1, 5)}
    games = json.loads(prefbuff(f'api/users/{alice}/games?season=practice', as_player=alice)[1])
    assert [(game['id'], game['game_type'], game['mmr'], game['pool'], game['dump'], game['whists'])
            for game in games] == [(3, 'PRACTICE_GAME', 500, 3, 2, 1)]
    assert json.loads(prefbuff(f'api/users/{bob}/games?season=practice', as_player=alice)[1])[0]['id'] == 3
    assert prefbuff(f'api/users/{carol}/games?season=practice', as_player=alice)[0] == 403
    assert prefbuff('api/games/4', as_player=alice)[0] == 403

    # every game (`?season=everything`): the seasons' and the practice ones together, the bots with them
    users = json.loads(prefbuff('api/users?season=everything', as_player=alice)[1])
    assert {user['player_name']: (user['games_count'], user['total_mmr']) for user in users} == {
        'Alice': (3, 502), 'Bob': (3, -502), 'Dealina': (1, 5), 'Vistera': (1, 5)}
    games = json.loads(prefbuff(f'api/users/{alice}/games?season=everything', as_player=alice)[1])
    assert [(game['id'], game['game_type']) for game in games] == [
        (3, 'PRACTICE_GAME'), (2, 'RANKED_GAME'), (1, 'RANKED_GAME')]
    assert [g['id'] for g in json.loads(prefbuff('api/users/bot-1/games?season=everything', as_player=alice)[1])] == [3]
    assert prefbuff(f'api/users/{carol}/games?season=everything', as_player=alice)[0] == 403
    stats = json.loads(prefbuff(f'api/users/{alice}/stats?season=everything', as_player=alice)[1])
    assert stats['games_count'] == 3
    overview = json.loads(prefbuff('api/overview?season=everything', as_player=alice)[1])['by_user']
    assert {'bot-1', 'bot-2', alice, bob} <= set(overview)

    # the game of the viewer, with the bots, whom the page names
    game = json.loads(prefbuff('api/games/3', as_player=bob)[1])
    assert game['deals'][0]['contract'] == '7H'
    assert game['deals'][0]['declarer_name'] == 'Dealina'
    assert game['player_names'] == {alice: 'Alice', bob: 'Bob', 'bot-1': 'Dealina', 'bot-2': 'Vistera'}

    # a player who has none is not told of any
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('DELETE FROM user_games WHERE game_type = 2')
    assert json.loads(prefbuff('api/me', as_player=alice)[1])['practice'] is False


def test_practice_bot_scores_and_scope(prefbuff):
    alice, bob, carol = prefbuff.ids

    def deal(deal_id, scores, hand_only=()):
        value = pref_pb2.Deal()
        value.id = deal_id
        value.contract = '6S'
        for player_id, (pool, dump, whists, mmr) in scores.items():
            score = value.scores[player_id]
            score.pool, score.dump, score.whists, score.mmr = pool, dump, whists, mmr
        for player_id in hand_only:
            value.hands[player_id].cards.append('7S')
        return prefdata.deal_to_row(pref_pb2, value)

    with sqlite3.connect(prefbuff.db) as conn:
        # Two visible user rows for game 3 must not count its deals twice.
        for player_id, game_id in ((alice, 3), (bob, 3), (alice, 4), (carol, 5)):
            conn.execute('INSERT INTO user_games VALUES (?, ?, 2, ?, 600, 0, 0, 0, 0)',
                         (player_id, game_id, 1_700_000_000 + game_id))
        for game_id in (3, 4, 5):
            conn.execute('INSERT INTO games VALUES (?)', (game_id,))
        conn.executemany('INSERT INTO deals VALUES (?, ?, ?)', [
            (3, 1, deal(1, {'bot-1': (2, 1, 10, 4)}, ('bot-2',))),
            (3, 2, deal(2, {'bot-1': (3, 4, -2, -1)})),
            (4, 1, deal(1, {'bot-1': (7, 2, 6, 8), 'bot-2': (2, 1, 4, 5)})),
            (5, 1, deal(1, {'bot-1': (11, 3, 1, 12), 'bot-2': (1, 2, 3, 4)})),
        ])

    def users(path, viewer=bob):
        status, body = prefbuff(path, as_player=viewer)
        assert status == 200
        return {user['player_id']: user for user in json.loads(body)}

    def games(path, viewer=bob):
        status, body = prefbuff(path, as_player=viewer)
        assert status == 200
        return json.loads(body)

    def no_games(path):
        status, body = prefbuff(path, as_player=bob)
        assert status != 200 or json.loads(body) == []

    visible = users('api/users?season=practice')
    assert visible['bot-1']['player_name'] == 'Dealina'
    assert (visible['bot-1']['games_count'], visible['bot-1']['total_mmr']) == (1, 3)
    assert 'bot-2' not in visible  # A hand alone, or a score in a friend's game, is not enough.
    bot_games = games('api/users/bot-1/games?season=practice')
    assert [(g['id'], g['game_type'], g['pool'], g['dump'], g['whists'], g['mmr']) for g in bot_games] == [
        (3, 'PRACTICE_GAME', 5, 5, 8, 3)]
    no_games('api/users/bot-2/games?season=practice')
    alice_users = users('api/users?season=practice', viewer=alice)
    assert alice_users['bot-1']['is_bot'] is True and alice_users['bot-2']['is_bot'] is True
    assert not alice_users[alice].get('is_bot', False)
    assert (alice_users['bot-1']['games_count'], alice_users['bot-1']['total_mmr']) == (2, 11)
    assert (alice_users['bot-2']['player_name'], alice_users['bot-2']['games_count'],
            alice_users['bot-2']['total_mmr']) == ('Vistera', 1, 5)
    assert [g['id'] for g in games('api/users/bot-1/games?season=practice', viewer=alice)] == [4, 3]
    assert [(g['id'], g['mmr']) for g in games('api/users/bot-2/games?season=practice', viewer=alice)] == [(4, 5)]
    assert [g['id'] for g in games(f'api/users/{alice}/games?season=practice')] == [4, 3]
    assert [g['id'] for g in games(f'api/users/{bob}/games?season=practice', viewer=alice)] == [3]
    for query in ('', '?season=all', '?season=1'):
        assert not ({'bot-1', 'bot-2'} & users(f'api/users{query}').keys())
        no_games(f'api/users/bot-1/games{query}')

    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET admin = 1 WHERE player_id = ?', (bob,))

    all_users = users('api/users?season=practice')
    assert (all_users['bot-1']['games_count'], all_users['bot-1']['total_mmr']) == (1, 3)
    assert 'bot-2' not in all_users
    assert [g['id'] for g in games('api/users/bot-1/games?season=practice')] == [3]
    no_games('api/users/bot-2/games?season=practice')
    scoped = users('api/users?season=practice&scope=friends')
    assert (scoped['bot-1']['games_count'], scoped['bot-1']['total_mmr']) == (1, 3)
    assert 'bot-2' not in scoped
    assert [g['id'] for g in games('api/users/bot-1/games?season=practice&scope=friends')] == [3]
    no_games('api/users/bot-2/games?season=practice&scope=friends')
    assert [g['id'] for g in games(f'api/users/{carol}/games?season=practice')] == [5]
    assert [g['id'] for g in games(f'api/users/{alice}/games?season=practice&scope=friends')] == [4, 3]
    for query in ('', '?season=all', '?season=1'):
        assert not ({'bot-1', 'bot-2'} & users(f'api/users{query}').keys())
        no_games(f'api/users/bot-1/games{query}')

    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET admin = 1 WHERE player_id = ?', (alice,))
    for scope in ('all', 'friends'):
        query = f'?season=practice&scope={scope}'
        alice_admin = users(f'api/users{query}', viewer=alice)
        assert (alice_admin['bot-1']['games_count'], alice_admin['bot-1']['total_mmr']) == (2, 11)
        assert (alice_admin['bot-2']['games_count'], alice_admin['bot-2']['total_mmr']) == (1, 5)
        assert [g['id'] for g in games(f'api/users/bot-1/games{query}', viewer=alice)] == [4, 3]
        assert [g['id'] for g in games(f'api/users/bot-2/games{query}', viewer=alice)] == [4]

    # The bots have the pictures the game shows them with, for any viewer who is logged in.
    pictures = Path(__file__).resolve().parents[1] / 'client' / 'resources' / 'avatars'
    practice = users('api/users?season=practice', viewer=bob)
    assert practice['bot-1']['avatar_version'] == 1
    for bot_id, name in (('bot-1', 'Girl_with_a_Pearl_Earring.jpg'), ('bot-2', 'Boy_in_a_Turban_holding_a_Nosegay.jpg')):
        assert prefbuff(f'api/avatar/{bot_id}?v=1', as_player=bob) == (200, (pictures / name).read_bytes())
        assert prefbuff(f'api/avatar/{bot_id}?v=1')[0] == 401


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
        conn.execute('INSERT INTO deals VALUES (3, 1, ?)', (prefdata.deal_to_row(pref_pb2, ranked_deal),))
        conn.execute('INSERT INTO user_games VALUES (?, 4, 2, 1700000004, 500, 2, 1, 0, 9)', (carol,))
        conn.execute('INSERT INTO games VALUES (4)')
        conn.execute('INSERT INTO deals VALUES (4, 1, ?)', (prefdata.deal_to_row(pref_pb2, practice_deal),))
        conn.execute('INSERT INTO games VALUES (5)')
        conn.execute('INSERT INTO deals VALUES (5, 1, ?)', (prefdata.deal_to_row(pref_pb2, orphaned_deal),))

    # Before admin is granted, neither Bob nor Alice can see Carol or her games or the orphaned game.
    assert json.loads(prefbuff('api/me', as_player=bob)[1]) == {
        'player_id': bob, 'admin': False, 'subscription': False, 'practice': False}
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
        'player_id': bob, 'admin': True, 'subscription': False, 'practice': True}
    users = json.loads(prefbuff('api/users', as_player=bob)[1])
    assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in users] == [
        ('Carol', 1, 6), ('Alice', 2, 2), ('Bob', 2, -2)]
    practice_users = json.loads(prefbuff('api/users?season=practice', as_player=bob)[1])
    assert {u['player_name']: (u['games_count'], u['total_mmr']) for u in practice_users} == {
        'Carol': (1, 9), 'Alice': (0, 0), 'Bob': (0, 0)}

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
        'player_id': bob, 'admin': False, 'subscription': False, 'practice': False}
    assert [u['player_name'] for u in json.loads(prefbuff('api/users', as_player=bob)[1])] == ['Alice', 'Bob']
    assert prefbuff(f'api/users/{carol}/games', as_player=bob)[0] == 403
    assert prefbuff('api/games/3', as_player=bob)[0] == 403

    # Before database version 6, nobody is treated as an admin even if users.admin = 1.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE deals SET data = ? WHERE game_id = 3 AND deal_id = 1', (ranked_deal.SerializeToString(),))
        conn.execute('PRAGMA user_version = 5')
    assert json.loads(prefbuff('api/me', as_player=alice)[1])['admin'] is False
    assert [u['player_name'] for u in json.loads(prefbuff('api/users', as_player=alice)[1])] == ['Alice', 'Bob']
    assert prefbuff(f'api/users/{carol}/games', as_player=alice)[0] == 403
    assert prefbuff('api/games/3', as_player=alice)[0] == 403


def test_admin_players_scope_api(prefbuff):
    """Administrators can narrow /api/me and /api/users to friends only via ?scope=friends, while non-admins always see
    only friends and invalid scope values return 400."""
    alice, bob, carol = prefbuff.ids
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('INSERT INTO user_games VALUES (?, 3, 1, 1700000003, 600, 1, 2, 3, 6)', (carol,))
        conn.execute('INSERT INTO user_games VALUES (?, 4, 2, 1700000004, 500, 2, 1, 0, 9)', (carol,))

    # Non-admins always get admin=False and friends-only results regardless of scope.
    for scope_query in ('?scope=all', '?scope=friends'):
        assert json.loads(prefbuff(f'api/me{scope_query}', as_player=bob)[1]) == {
            'player_id': bob, 'admin': False, 'subscription': False, 'practice': False}
        assert [u['player_name'] for u in json.loads(prefbuff(f'api/users{scope_query}', as_player=bob)[1])] == [
            'Alice', 'Bob']
    assert prefbuff('api/me?scope=invalid', as_player=bob)[0] == 400
    assert prefbuff('api/users?scope=invalid', as_player=bob)[0] == 400

    # Grant admin to Bob (only non-friend Carol has a practice game so far).
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET admin = 1 WHERE player_id = ?', (bob,))

    assert prefbuff('api/me?scope=invalid', as_player=bob)[0] == 400
    assert prefbuff('api/users?scope=invalid', as_player=bob)[0] == 400

    for me_path in ('api/me', 'api/me?scope=all'):
        assert json.loads(prefbuff(me_path, as_player=bob)[1]) == {
            'player_id': bob, 'admin': True, 'subscription': False, 'practice': True}
    assert json.loads(prefbuff('api/me?scope=friends', as_player=bob)[1]) == {
        'player_id': bob, 'admin': True, 'subscription': False, 'practice': False}

    for users_path in ('api/users', 'api/users?scope=all'):
        users = json.loads(prefbuff(users_path, as_player=bob)[1])
        assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in users] == [
            ('Carol', 1, 6), ('Alice', 2, 2), ('Bob', 2, -2)]

    for users_path in ('api/users?scope=friends', 'api/users?season=all&scope=friends'):
        users = json.loads(prefbuff(users_path, as_player=bob)[1])
        assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in users] == [
            ('Alice', 2, 2), ('Bob', 2, -2)]

    practice_friends = json.loads(prefbuff('api/users?season=practice&scope=friends', as_player=bob)[1])
    assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in practice_friends] == [
        ('Alice', 0, 0), ('Bob', 0, 0)]

    # Direct game access remains unrestricted for admins regardless of list scope.
    assert prefbuff('api/games/3', as_player=bob)[0] == 200

    # Adding a practice game for Alice makes friend-scoped practice visible without exposing Carol.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('INSERT INTO user_games VALUES (?, 6, 2, 1700000006, 500, 1, 0, 2, 15)', (alice,))

    assert json.loads(prefbuff('api/me?scope=friends', as_player=bob)[1]) == {
        'player_id': bob, 'admin': True, 'subscription': False, 'practice': True}
    practice_friends = json.loads(prefbuff('api/users?season=practice&scope=friends', as_player=bob)[1])
    assert [(u['player_name'], u['games_count'], u['total_mmr']) for u in practice_friends] == [
        ('Alice', 1, 15), ('Bob', 0, 0)]

    # Before database version 6, admin is never reported on /api/me.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('PRAGMA user_version = 5')
    assert json.loads(prefbuff('api/me', as_player=bob)[1])['admin'] is False
    assert [u['player_name'] for u in json.loads(prefbuff('api/users?scope=all', as_player=bob)[1])] == [
        'Alice', 'Bob']


def test_suspension_and_subscription_changes(prefbuff):
    alice, bob, _ = prefbuff.ids
    analysis = {'player_id': alice, 'stats': {}}

    def update(sql, values):
        with sqlite3.connect(prefbuff.db) as conn:
            conn.execute(sql, values)

    # Populate the finished-season cache before changing authorization.
    assert prefbuff('api/users', as_player=alice)[0] == 200
    now = int(time.time())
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
    # The data clock is UTC seconds, the same in every time zone of the server.
    now = int(dt.datetime.now(dt.UTC).timestamp())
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


def test_language_of_the_game(project_dir):
    """The page is in the language chosen in the game (its cookie), else the browser's, and so are the bids."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');
function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'const LANGUAGE_KEY = "preferans_language";',
  'const LANGUAGE_CODES = { english: "en", ukrainian: "ua", russian: "ru", alternative: "ru" };',
  'const SEC_PER_DAY = 86400;',
  'const DAYS_PER_MONTH = 365.25 / 12;',
  'let lang = "en";',
  extractFn('readLanguage'),
  extractFn('L'),
  extractFn('plural'),
  extractFn('localizeBid'),
  extractFn('formatSeasonDuration'),
  'return { readLanguage, localizeBid, formatSeasonDuration, setLang: value => { lang = value; } };',
].join('\n');

function page({ cookie = '', saved = null, languages = ['en-US'] }) {
  const document = { cookie };
  const localStorage = { getItem: key => (key === 'preferans_language' ? saved : null) };
  const navigator = { languages, language: languages[0] };
  return new Function('document', 'localStorage', 'navigator', code)(document, localStorage, navigator);
}

// The cookie of the game wins over the saved choice and the browser's language.
assert.equal(page({ cookie: 'a=1; preferans_language=ukrainian', saved: 'russian' }).readLanguage(), 'ua');
assert.equal(page({ cookie: 'preferans_language=russian', languages: ['uk-UA'] }).readLanguage(), 'ru');
assert.equal(page({ cookie: 'preferans_language=english', languages: ['ru-RU'] }).readLanguage(), 'en');
assert.equal(page({ saved: 'alternative' }).readLanguage(), 'ru');
assert.equal(page({ languages: ['de-DE', 'uk'] }).readLanguage(), 'ua');
assert.equal(page({ languages: ['de-DE'] }).readLanguage(), 'en');

const p = page({});
const day = 86400;
assert.equal(p.localizeBid('Misère'), 'Misère');
assert.equal(p.formatSeasonDuration(0, 3 * day), '4 days');
p.setLang('ru');
assert.equal(p.localizeBid('Misère'), 'Мизер');
assert.equal(p.localizeBid('9 WT'), '9 БП');
assert.equal(p.localizeBid('7♠'), '7♠');
assert.equal(p.formatSeasonDuration(0, 0), '1 день');
assert.equal(p.formatSeasonDuration(0, 3 * day), '4 дня');
assert.equal(p.formatSeasonDuration(0, 10 * day), '11 дней');
assert.equal(p.formatSeasonDuration(0, 20 * day), '21 день');
p.setLang('ua');
assert.equal(p.localizeBid('Half-whist'), 'Піввіста');
assert.equal(p.formatSeasonDuration(0, 3 * day), '4 дні');
assert.equal(p.formatSeasonDuration(0, 79 * day), '2.6 місяця');
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout


def test_url_season_selection(project_dir):
    """An explicit practice link opens Practice even before any games are recorded."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');
function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'const CURRENT_SEASON = "current";',
  'const ALL_SEASONS = "all";',
  'const PRACTICE = "practice";',
  'const EVERYTHING = "everything";',
  'let seasonSelectSignature = "";',
  extractFn('L'),
  extractFn('currentSeason'),
  extractFn('isPracticeView'),
  extractFn('isEverythingView'),
  extractFn('selectedSeasonInfo'),
  extractFn('seasonRangeParts'),
  extractFn('hasSeveralSeasons'),
  extractFn('normalizeSelectedSeason'),
  extractFn('applySelectedUserIdFromUrl'),
  extractFn('loadSeasons'),
  extractFn('renderSeasonSelect'),
  'return { applySelectedUserIdFromUrl, loadSeasons, renderSeasonSelect };',
].join('\n');

const factory = new Function('state', 'window', 'api', 'document', 'lang', code);

async function run({ url, lang = 'en', saved = {}, hasPractice = false, seasons = [{ id: 1, current: true }] }) {
  const replaced = [];
  const state = {
    selectedUserId: saved.selectedUserId ?? null,
    selectedSeason: saved.selectedSeason ?? 'current',
    selectedGameId: saved.selectedGameId ?? null,
    selectedGameDisplayId: saved.selectedGameDisplayId ?? null,
    seasons: [],
    hasPractice,
  };
  const window = {
    location: { href: `https://preferans.pro/prefbuff/${url}` },
    history: { replaceState: (_s, _t, path) => replaced.push(path) },
  };
  const api = async path => (path === 'api/seasons' ? seasons : []);
  const select = {};
  const range = {};
  const document = { getElementById: id => ({ 'season-select': select, 'season-range': range })[id] };
  const { applySelectedUserIdFromUrl, loadSeasons, renderSeasonSelect } = factory(state, window, api, document, lang);
  const urlSelection = applySelectedUserIdFromUrl();
  await loadSeasons();
  await loadSeasons(); // Refresh after the URL parameters have been consumed.
  renderSeasonSelect();
  return { state, urlSelection, replaced, select };
}

(async () => {
  // 1. Practice link with recorded practice games (1 season and 2 seasons) keeps practice.
  for (const seasons of [[{ id: 1, current: true }], [{ id: 1, current: false }, { id: 2, current: true }]]) {
    const r = await run({
      url: '?selectedUserId=alice&season=practice&selectLatestGame=1',
      hasPractice: true,
      seasons,
    });
    assert.equal(r.state.selectedUserId, 'alice');
    assert.equal(r.state.selectedSeason, 'practice');
    assert.equal(r.urlSelection.selectedUserFromUrl, true);
    assert.equal(r.urlSelection.selectLatestGame, true);
    assert.equal(r.urlSelection.requestedSeason, 'practice');
    assert.deepEqual(r.replaced, ['/prefbuff/']);
  }

  // 2. A lobby link keeps the empty Practice view visible, even with just one season.
  {
    const r = await run({ url: '?selectedUserId=alice&season=practice' });
    assert.equal(r.state.selectedUserId, 'alice');
    assert.equal(r.state.selectedSeason, 'practice');
    assert.equal(r.urlSelection.selectLatestGame, false);
    assert.equal(r.select.hidden, false);
    assert.equal(r.select.value, 'practice');
    assert.deepEqual(r.replaced, ['/prefbuff/']);

    for (const [lang, label] of [['en', 'PRACTICE'], ['ua', 'ТРЕНУВАННЯ'], ['ru', 'ТРЕНИРОВКА']]) {
      const { select } = await run({ url: '?season=practice', lang, hasPractice: true });
      assert(select.innerHTML.includes(`<option value="practice">${label}</option>`));
    }

    const savedOnly = await run({ url: '', saved: { selectedSeason: 'practice' } });
    assert.equal(savedOnly.state.selectedSeason, 'current');
  }

  // 3. Plain user link overrides a previously saved practice season back to current.
  {
    const r = await run({
      url: '?selectedUserId=alice',
      saved: { selectedSeason: 'practice', selectedGameId: 7, selectedGameDisplayId: 7 },
      hasPractice: true,
      seasons: [{ id: 1, current: true }],
    });
    assert.equal(r.state.selectedUserId, 'alice');
    assert.equal(r.state.selectedSeason, 'current');
    assert.equal(r.state.selectedGameId, null);
    assert.equal(r.urlSelection.selectedUserFromUrl, true);
    assert.equal(r.urlSelection.selectLatestGame, false);
    assert.equal(r.urlSelection.requestedSeason, 'current');
    assert.deepEqual(r.replaced, ['/prefbuff/']);
  }

  // 4. Season-only practice link selects practice, preserves saved user, and strips season.
  {
    const r = await run({
      url: '?season=practice',
      saved: { selectedUserId: 'bob', selectedGameId: 3, selectedGameDisplayId: 3 },
      hasPractice: true,
      seasons: [{ id: 1, current: true }],
    });
    assert.equal(r.state.selectedUserId, 'bob');
    assert.equal(r.state.selectedSeason, 'practice');
    assert.equal(r.state.selectedGameId, null);
    assert.equal(r.urlSelection.selectedUserFromUrl, false);
    assert.equal(r.urlSelection.selectLatestGame, false);
    assert.equal(r.urlSelection.requestedSeason, 'practice');
    assert.deepEqual(r.replaced, ['/prefbuff/']);
  }

  // 5. All-seasons link selects all when multiple seasons exist and falls back to current with one season.
  {
    const rMulti = await run({
      url: '?selectedUserId=alice&season=all',
      seasons: [{ id: 1, current: false }, { id: 2, current: true }],
    });
    assert.equal(rMulti.state.selectedUserId, 'alice');
    assert.equal(rMulti.state.selectedSeason, 'all');
    assert.equal(rMulti.urlSelection.selectedUserFromUrl, true);
    assert.equal(rMulti.urlSelection.selectLatestGame, false);
    assert.equal(rMulti.urlSelection.requestedSeason, 'all');
    assert.deepEqual(rMulti.replaced, ['/prefbuff/']);

    const rSingle = await run({
      url: '?selectedUserId=alice&season=all',
      seasons: [{ id: 1, current: true }],
    });
    assert.equal(rSingle.state.selectedSeason, 'current');
  }
})().catch(err => {
  console.error(err);
  process.exit(1);
});
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout


def test_player_directory_routes(project_dir):
    """Profile links resolve only visible players and discard the previous player's game state."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');
const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');

function extractFn(name) {
  const start = html.indexOf(`function ${name}(`);
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const link = html.match(/^\s*const playerHref = .*;$/m);
assert(link, 'missing profile link helper');
const location = { hash: '#/players/alice' }; // an older address
const alice = { player_id: 'alice', games_count: 2 };
const bot = { player_id: 'bot/one', games_count: 1, is_bot: true };
const viewer = { player_id: 'viewer', games_count: 0 };
const state = {
  users: [alice, bot, viewer], viewerId: viewer.player_id, hideZeroGameUsers: true, hideBots: true,
  selectedUserId: 'other', selectedGameId: 7,
  games: [{ id: 7 }], gameDetails: { id: 7 }, activeHandFilter: 'some-hand',
};
let resets = 0;
const { playerHref, readRoute } = new Function('state', 'location', 'resetHandStats', [
  link[0], extractFn('canonicalRoute'), extractFn('visibleUsers'), extractFn('readRoute'), 'return { playerHref, readRoute };',
].join('\n'))(state, location, () => { resets++; });

assert.equal(readRoute(), alice);
assert.equal(state.selectedUserId, 'alice');
assert.equal(state.selectedGameId, null);
assert.deepEqual(state.games, []);
assert.equal(state.gameDetails, null);
assert.equal(state.activeHandFilter, '');
assert.equal(resets, 1);

location.hash = '#/friends/not-in-scope';
assert.equal(readRoute(), undefined);
assert.equal(state.selectedUserId, null);
location.hash = playerHref(bot.player_id);
assert.equal(location.hash, '#/friends/bot%2Fone');
assert.equal(readRoute(), undefined);
state.hideBots = false;
assert.equal(readRoute(), bot);

location.hash = playerHref(viewer.player_id);
assert.equal(readRoute(), viewer);
assert.equal(state.selectedUserId, viewer.player_id);

location.hash = '#/overview';
assert.equal(readRoute(), undefined);
assert.equal(state.selectedUserId, null);
assert.equal(state.comparisonMode, true);
location.hash = '#/players';
readRoute();
assert.equal(state.comparisonMode, false);
assert.equal(state.selectedUserId, null);

// My stats is #/me and the page without an address; the viewer's own friends link leads there too.
assert.equal(playerHref(viewer.player_id), '#/me');
for (const hash of ['', '#', '#/me', `#/friends/${viewer.player_id}`, `#/players/${viewer.player_id}`]) {
  location.hash = hash;
  assert.equal(readRoute(), viewer, hash);
  assert.equal(state.comparisonMode, false);
}
location.hash = '#/compare';
assert.equal(readRoute(), undefined);
assert.equal(state.comparisonMode, true);
location.hash = '#/friends';
assert.equal(readRoute(), undefined);
assert.equal(state.comparisonMode, false);
assert.equal(state.selectedUserId, null);
"""
    subprocess.run(['node', '-e', script], cwd=project_dir, check=True)


def test_game_activity_uses_local_days_and_weeks(project_dir):
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');
const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');
const start = html.indexOf('function gameActivity(');
const end = html.indexOf('\n    }', start);
assert(start >= 0 && end > start);
const gameActivity = new Function(
  `const SEC_PER_DAY = 86400;\n${html.slice(start, end + 6)}\nreturn gameActivity;`,
)();

process.env.TZ = 'America/New_York';
const game = iso => ({ timestamp: Date.parse(iso) / 1000 });
const ordinal = date => Date.parse(`${date}T00:00:00Z`) / 86400000;
assert.equal(gameActivity([{ timestamp: 0 }, {}]), null);
const activity = gameActivity([
  game('2026-03-09T04:30:00Z'), // Monday 00:30 EDT
  { ...game('2026-03-09T03:30:00Z'), duration: 1200 }, // still Sunday in New York
  { ...game('2026-03-08T06:30:00Z'), duration: 300 }, // Sunday 01:30 EST, before the clock change
  game('2026-02-16T15:00:00Z'), // earlier Monday, with a quiet week after it
  game('2024-01-02T15:00:00Z'), // Tuesday, outside the displayed calendar
  {},
]);
assert.equal(activity.last, ordinal('2026-03-09'));
assert.equal(activity.days.get(ordinal('2026-03-08')), 2);
assert.equal(activity.days.get(ordinal('2026-03-09')), 1);
assert.equal(activity.seconds.get(ordinal('2026-03-08')), 1500);
assert.equal(activity.seconds.get(ordinal('2026-03-09')), 0);
assert.equal(activity.hours[6][1], 1);
assert.equal(activity.hours[6][23], 1);
assert.equal(activity.hours[0][0], 1);
assert.equal(activity.hours[1][10], 1);
assert.equal(activity.weeks.length, 26);
assert.deepEqual(activity.weeks.slice(-4), [1, 0, 2, 1]);
assert.equal(activity.weeks.reduce((sum, n) => sum + n, 0), 4);
"""
    subprocess.run(['node', '-e', script], cwd=project_dir, check=True)


def test_admin_players_scope_toggle(project_dir):
    """Prefbuff renders an admin-only All/Friends toggle, persists it in localStorage, and handles switching cleanly."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');
assert(html.includes('id="players-scope-toggle"'), 'missing players-scope-toggle element');
assert(html.includes('data-players-scope="all"'), 'missing All scope button');
assert(html.includes('data-players-scope="friends"'), 'missing Friends scope button');

function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'const CURRENT_SEASON = "current";',
  'const ALL_SEASONS = "all";',
  'const PRACTICE = "practice";',
  'const EVERYTHING = "everything";',
  'const PLAYERS_SCOPE_ALL = "all";',
  'const PLAYERS_SCOPE_FRIENDS = "friends";',
  'const VIEW_STATE_KEY = "prefbuff_view_state_v1";',
  'let playersScopeRequestId = 0;',
  extractFn('isUnauthorized'),
  extractFn('seasonQuery'),
  extractFn('normalizePlayersScope'),
  extractFn('playersScopeQuery'),
  extractFn('usersQuery'),
  extractFn('isPracticeView'),
  extractFn('isEverythingView'),
  extractFn('hasSeveralSeasons'),
  extractFn('normalizeSelectedSeason'),
  extractFn('showSignedOut'),
  extractFn('visibleUsers'),
  extractFn('saveViewState'),
  extractFn('loadViewState'),
  extractFn('renderPlayersScopeToggle'),
  extractFn('resetHandStats'),
  extractFn('loadViewer'),
  extractFn('loadSeasons'),
  extractFn('loadUsers'),
  extractFn('loadGames'),
  extractFn('setPlayersScope'),
  'return { normalizePlayersScope, playersScopeQuery, usersQuery, showSignedOut, saveViewState, loadViewState, renderPlayersScopeToggle, loadViewer, loadSeasons, loadUsers, setPlayersScope };',
].join('\n');

const factory = new Function('state', 'document', 'localStorage', 'api', 'render', 'loadHandStatsIfNeeded', code);

function makeHarness({ initialState = {}, storage = {}, apiImpl } = {}) {
  const store = new Map(Object.entries(storage));
  const localStorage = {
    getItem: key => (store.has(key) ? store.get(key) : null),
    setItem: (key, val) => store.set(key, String(val)),
  };
  const buttons = ['all', 'friends'].map(scope => {
    const classes = new Set();
    const attrs = new Map();
    return {
      dataset: { playersScope: scope },
      classList: {
        toggle: (name, force) => (force ? classes.add(name) : classes.delete(name)),
        contains: name => classes.has(name),
      },
      setAttribute: (k, v) => attrs.set(k, String(v)),
      getAttribute: k => attrs.get(k),
    };
  });
  const toggleEl = {
    hidden: true,
    querySelectorAll: selector => (selector === '[data-players-scope]' ? buttons : []),
  };
  const document = {
    getElementById: id => (id === 'players-scope-toggle' ? toggleEl : null),
  };
  const calls = { api: [], render: 0, handStats: 0 };
  const state = {
    users: [],
    seasons: [],
    selectedSeason: 'current',
    selectedUserId: null,
    selectedGameId: null,
    selectedGameDisplayId: null,
    scoreSortKey: 'game',
    scoreSortDir: 'desc',
    filteredDealsSortKey: 'game',
    filteredDealsSortDir: 'desc',
    games: [],
    gameDetails: null,
    gameDetailsMessage: '',
    handStats: null,
    handStatsCacheKey: '',
    handStatsLoading: false,
    handStatsError: '',
    handMatches: { hands: [] },
    activeHandFilter: '',
    opponentHandStats: {},
    analysisCollapsed: false,
    comparisonMode: false,
    comparisonSelectedUserIds: [],
    comparisonData: null,
    comparisonError: '',
    comparisonCacheKey: '',
    signedOut: false,
    isAdmin: false,
    hasSubscription: false,
    hasPractice: false,
    playersScope: 'all',
    hideZeroGameUsers: false,
    ...initialState,
  };
  const api = async path => {
    calls.api.push(path);
    return apiImpl ? apiImpl(path) : [];
  };
  const render = () => {
    calls.render += 1;
    fns.renderPlayersScopeToggle();
  };
  const loadHandStatsIfNeeded = async () => {
    calls.handStats += 1;
  };
  const fns = factory(state, document, localStorage, api, render, loadHandStatsIfNeeded);
  return { state, store, toggleEl, buttons, calls, fns };
}

(async () => {
  // 1. Persistence: saveViewState / loadViewState round-trip and fallback for invalid/missing values.
  {
    const h = makeHarness();
    h.fns.loadViewState();
    assert.equal(h.state.playersScope, 'all');
    h.state.playersScope = 'friends';
    h.fns.saveViewState();
    const h2 = makeHarness({ storage: Object.fromEntries(h.store) });
    h2.fns.loadViewState();
    assert.equal(h2.state.playersScope, 'friends');
    const hBad = makeHarness({ storage: { prefbuff_view_state_v1: JSON.stringify({ playersScope: 'bogus' }) } });
    hBad.fns.loadViewState();
    assert.equal(hBad.state.playersScope, 'all');
  }

  // 2. Query helpers across scope and season combinations.
  {
    const h = makeHarness();
    assert.equal(h.fns.playersScopeQuery(), '');
    assert.equal(h.fns.usersQuery(), '');
    h.state.selectedSeason = 'all';
    assert.equal(h.fns.usersQuery(), '?season=all');
    h.state.playersScope = 'friends';
    assert.equal(h.fns.playersScopeQuery(), '?scope=friends');
    assert.equal(h.fns.usersQuery(), '?season=all&scope=friends');
    h.state.selectedSeason = 'current';
    assert.equal(h.fns.usersQuery(), '?scope=friends');
    h.state.selectedSeason = 2;
    assert.equal(h.fns.usersQuery(), '?season=2&scope=friends');
    h.state.selectedSeason = 'practice';
    assert.equal(h.fns.usersQuery(), '?season=practice&scope=friends');
  }

  // 3. Toggle visibility and active button attributes.
  {
    const h = makeHarness({ initialState: { isAdmin: false, signedOut: false, playersScope: 'friends' } });
    h.fns.renderPlayersScopeToggle();
    assert.equal(h.toggleEl.hidden, true);
    h.state.isAdmin = true;
    h.fns.renderPlayersScopeToggle();
    assert.equal(h.toggleEl.hidden, false);
    assert.equal(h.buttons[0].classList.contains('is-active'), false);
    assert.equal(h.buttons[0].getAttribute('aria-pressed'), 'false');
    assert.equal(h.buttons[1].classList.contains('is-active'), true);
    assert.equal(h.buttons[1].getAttribute('aria-pressed'), 'true');
    h.state.signedOut = true;
    h.fns.renderPlayersScopeToggle();
    assert.equal(h.toggleEl.hidden, true);
  }

  // 4. Non-admin or already-active scope is a no-op.
  {
    const h = makeHarness({ initialState: { isAdmin: false, playersScope: 'all' } });
    await h.fns.setPlayersScope('friends');
    assert.deepEqual(h.calls.api, []);
    h.state.isAdmin = true;
    await h.fns.setPlayersScope('all');
    assert.deepEqual(h.calls.api, []);
  }

  // 5. Switching to friends clears non-friend selection & Overview cache, and persists choice.
  {
    const h = makeHarness({
      initialState: {
        isAdmin: true,
        playersScope: 'all',
        selectedUserId: 'carol',
        selectedGameId: 3,
        selectedGameDisplayId: 3,
        games: [{ id: 3 }],
        gameDetails: { id: 3 },
        activeHandFilter: 'akq',
        comparisonData: { stale: true },
        comparisonError: 'err',
        comparisonCacheKey: 'cmp:1',
      },
      apiImpl: path => {
        if (path === 'api/me?scope=friends') return { player_id: 'bob', admin: true, subscription: false, practice: false };
        if (path === 'api/seasons') return [{ id: 1, current: true }];
        if (path === 'api/users?scope=friends') return [{ player_id: 'alice' }, { player_id: 'bob' }];
        throw new Error(`unexpected path: ${path}`);
      },
    });
    await h.fns.setPlayersScope('friends');
    assert.equal(h.state.playersScope, 'friends');
    assert.equal(h.state.selectedUserId, null);
    assert.equal(h.state.selectedGameId, null);
    assert.deepEqual(h.state.games, []);
    assert.equal(h.state.gameDetails, null);
    assert.equal(h.state.activeHandFilter, '');
    assert.equal(h.state.comparisonData, null);
    assert.equal(h.state.comparisonError, '');
    assert.equal(h.state.comparisonCacheKey, '');
    assert.equal(JSON.parse(h.store.get('prefbuff_view_state_v1')).playersScope, 'friends');
    assert.equal(h.calls.handStats, 0);
  }

  // 6. Preserves friend selection when season does not change; reloads games when practice falls back to current.
  {
    const h = makeHarness({
      initialState: {
        isAdmin: true,
        playersScope: 'all',
        selectedSeason: 'current',
        selectedUserId: 'alice',
        selectedGameId: 1,
        games: [{ id: 1 }],
      },
      apiImpl: path => {
        if (path === 'api/me?scope=friends') return { player_id: 'bob', admin: true, subscription: false, practice: false };
        if (path === 'api/seasons') return [{ id: 1, current: true }];
        if (path === 'api/users?scope=friends') return [{ player_id: 'alice' }, { player_id: 'bob' }];
        throw new Error(`unexpected path: ${path}`);
      },
    });
    await h.fns.setPlayersScope('friends');
    assert.equal(h.state.selectedUserId, 'alice');
    assert.equal(h.state.selectedGameId, 1);
    assert.equal(h.calls.handStats, 1);
    assert(!h.calls.api.some(p => p.startsWith('api/users/alice/games')));

    const hFallback = makeHarness({
      initialState: {
        isAdmin: true,
        playersScope: 'all',
        selectedSeason: 'practice',
        selectedUserId: 'alice',
        selectedGameId: 99,
        games: [{ id: 99 }],
        hasPractice: true,
      },
      apiImpl: path => {
        if (path === 'api/me?scope=friends') return { player_id: 'bob', admin: true, subscription: false, practice: false };
        if (path === 'api/seasons') return [{ id: 1, current: true }];
        if (path === 'api/users?scope=friends') return [{ player_id: 'alice' }, { player_id: 'bob' }];
        if (path === 'api/users/alice/games') return [{ id: 1 }, { id: 2 }];
        throw new Error(`unexpected path: ${path}`);
      },
    });
    await hFallback.fns.setPlayersScope('friends');
    assert.equal(hFallback.state.selectedSeason, 'current');
    assert.equal(hFallback.state.selectedUserId, 'alice');
    assert.equal(hFallback.state.selectedGameId, null);
    assert.deepEqual(hFallback.state.games, [{ id: 1 }, { id: 2 }]);
    assert.equal(hFallback.calls.handStats, 1);
  }

  // 7. Rapid switches discard stale out-of-order responses.
  {
    let releaseSlowMe;
    const slowMe = new Promise(resolve => { releaseSlowMe = resolve; });
    const h = makeHarness({
      initialState: { isAdmin: true, playersScope: 'all', users: [{ player_id: 'carol' }] },
      apiImpl: path => {
        if (path === 'api/me?scope=friends') return slowMe;
        if (path === 'api/me') return { player_id: 'bob', admin: true, subscription: false, practice: true };
        if (path === 'api/seasons') return [{ id: 1, current: true }];
        if (path === 'api/users') return [{ player_id: 'carol' }, { player_id: 'alice' }, { player_id: 'bob' }];
        throw new Error(`unexpected path: ${path}`);
      },
    });
    const first = h.fns.setPlayersScope('friends');
    const second = h.fns.setPlayersScope('all');
    await second;
    releaseSlowMe({ player_id: 'bob', admin: true, subscription: false, practice: false });
    await first;
    assert.equal(h.state.playersScope, 'all');
    assert.deepEqual(h.state.users.map(u => u.player_id), ['carol', 'alice', 'bob']);
  }

  // 8. 401 calls showSignedOut while keeping persisted playersScope intact.
  {
    const h = makeHarness({
      initialState: { isAdmin: true, playersScope: 'all', hasPractice: true },
      apiImpl: () => {
        const err = new Error('HTTP 401');
        err.status = 401;
        throw err;
      },
    });
    await h.fns.setPlayersScope('friends');
    assert.equal(h.state.signedOut, true);
    assert.equal(h.state.isAdmin, false);
    assert.equal(h.state.hasPractice, false);
    assert.equal(h.toggleEl.hidden, true);
    assert.equal(h.state.playersScope, 'friends');
    assert.equal(JSON.parse(h.store.get('prefbuff_view_state_v1')).playersScope, 'friends');
  }
})().catch(err => {
  console.error(err);
  process.exit(1);
});
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout


def test_player_filter_toggles(project_dir):
    """The persisted player filters combine and clear a selection that becomes hidden."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');
assert(html.includes('id="hide-zero-games-toggle"'), 'missing hide-zero-games-toggle element');
assert(html.includes('id="hide-bots-toggle"'), 'missing hide-bots-toggle element');

function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'const CURRENT_SEASON = "current";',
  'const ALL_SEASONS = "all";',
  'const PRACTICE = "practice";',
  'const EVERYTHING = "everything";',
  'const PLAYERS_SCOPE_ALL = "all";',
  'const PLAYERS_SCOPE_FRIENDS = "friends";',
  'const VIEW_STATE_KEY = "prefbuff_view_state_v1";',
  extractFn('isUnauthorized'),
  extractFn('seasonQuery'),
  extractFn('normalizePlayersScope'),
  extractFn('playersScopeQuery'),
  extractFn('usersQuery'),
  extractFn('isPracticeView'),
  extractFn('isEverythingView'),
  extractFn('normalizeSelectedSeason'),
  extractFn('visibleUsers'),
  extractFn('showSignedOut'),
  extractFn('saveViewState'),
  extractFn('loadViewState'),
  extractFn('renderPlayerFilters'),
  extractFn('resetHandStats'),
  extractFn('loadUsers'),
  extractFn('loadGames'),
  extractFn('selectSeason'),
  extractFn('setPlayerFilter'),
  'return { visibleUsers, showSignedOut, saveViewState, loadViewState, renderPlayerFilters, selectSeason, setPlayerFilter };',
].join('\n');

const factory = new Function('state', 'document', 'localStorage', 'api', 'render', 'loadHandStatsIfNeeded', code);

function makeHarness({ initialState = {}, storage = {}, apiImpl } = {}) {
  const store = new Map(Object.entries(storage));
  const localStorage = {
    getItem: key => (store.has(key) ? store.get(key) : null),
    setItem: (key, val) => store.set(key, String(val)),
  };
  function makeToggle() {
    const classes = new Set();
    const attrs = new Map();
    return {
      hidden: true,
      classList: {
        toggle: (name, force) => (force ? classes.add(name) : classes.delete(name)),
        contains: name => classes.has(name),
      },
      setAttribute: (k, v) => attrs.set(k, String(v)),
      getAttribute: k => attrs.get(k),
    };
  }
  const toggleBtn = makeToggle();
  const botToggle = makeToggle();
  const document = {
    getElementById: id => ({
      'hide-zero-games-toggle': toggleBtn,
      'hide-bots-toggle': botToggle,
    }[id] || null),
  };
  const calls = { api: [], render: 0, handStats: 0 };
  const state = {
    users: [],
    seasons: [{ id: 1, current: false }, { id: 2, current: true }],
    selectedSeason: 'current',
    selectedUserId: null,
    selectedGameId: null,
    selectedGameDisplayId: null,
    scoreSortKey: 'game',
    scoreSortDir: 'desc',
    filteredDealsSortKey: 'game',
    filteredDealsSortDir: 'desc',
    games: [],
    gameDetails: null,
    gameDetailsMessage: '',
    handStats: null,
    handStatsCacheKey: '',
    handStatsLoading: false,
    handStatsError: '',
    handMatches: { hands: [] },
    activeHandFilter: '',
    opponentHandStats: {},
    analysisCollapsed: false,
    comparisonMode: false,
    comparisonSelectedUserIds: [],
    comparisonData: null,
    comparisonError: '',
    comparisonCacheKey: '',
    signedOut: false,
    isAdmin: false,
    hasSubscription: false,
    hasPractice: false,
    playersScope: 'all',
    hideZeroGameUsers: false,
    hideBots: false,
    ...initialState,
  };
  const api = async path => {
    calls.api.push(path);
    return apiImpl ? apiImpl(path) : [];
  };
  const render = () => {
    calls.render += 1;
    fns.renderPlayerFilters();
  };
  const loadHandStatsIfNeeded = async () => {
    calls.handStats += 1;
  };
  const fns = factory(state, document, localStorage, api, render, loadHandStatsIfNeeded);
  return { state, store, toggleBtn, botToggle, calls, fns };
}

(async () => {
  // 1. Persistence: defaults to false, round-trips true, preserved across showSignedOut.
  {
    const h = makeHarness();
    h.fns.loadViewState();
    assert.equal(h.state.hideZeroGameUsers, false);
    assert.equal(h.state.hideBots, false);
    h.state.hideZeroGameUsers = true;
    h.state.hideBots = true;
    h.fns.saveViewState();
    const h2 = makeHarness({ storage: Object.fromEntries(h.store) });
    h2.fns.loadViewState();
    assert.equal(h2.state.hideZeroGameUsers, true);
    assert.equal(h2.state.hideBots, true);
    h2.fns.showSignedOut();
    assert.equal(h2.state.signedOut, true);
    assert.equal(h2.state.hideZeroGameUsers, true);
    assert.equal(h2.state.hideBots, true);
  }

  // 2. visibleUsers() filters out 0-game players only when hideZeroGameUsers is enabled.
  {
    const sample = [
      { player_id: 'a', games_count: 3 },
      { player_id: 'b', games_count: 0 },
      { player_id: 'c', games_count: 1 },
    ];
    const h = makeHarness({ initialState: { users: sample, hideZeroGameUsers: false } });
    assert.deepEqual(h.fns.visibleUsers().map(u => u.player_id), ['a', 'b', 'c']);
    h.state.hideZeroGameUsers = true;
    assert.deepEqual(h.fns.visibleUsers().map(u => u.player_id), ['a', 'c']);
  }

  // 3. Both filters' visibility and state attributes follow sign-in and the selected view.
  {
    const h = makeHarness({ initialState: { signedOut: true, isAdmin: false, hideZeroGameUsers: true } });
    h.fns.renderPlayerFilters();
    assert.equal(h.toggleBtn.hidden, true);
    assert.equal(h.botToggle.hidden, true);

    h.state.signedOut = false;
    h.fns.renderPlayerFilters();
    assert.equal(h.toggleBtn.hidden, false);
    assert.equal(h.toggleBtn.classList.contains('is-active'), true);
    assert.equal(h.toggleBtn.getAttribute('aria-checked'), 'true');
    assert.equal(h.botToggle.hidden, true);

    h.state.isAdmin = true;
    h.state.hideZeroGameUsers = false;
    h.state.selectedSeason = 'practice';
    h.state.hideBots = true;
    h.fns.renderPlayerFilters();
    assert.equal(h.toggleBtn.hidden, false);
    assert.equal(h.toggleBtn.classList.contains('is-active'), false);
    assert.equal(h.toggleBtn.getAttribute('aria-checked'), 'false');
    assert.equal(h.botToggle.hidden, false);
    assert.equal(h.botToggle.classList.contains('is-active'), true);
    assert.equal(h.botToggle.getAttribute('aria-checked'), 'true');
    h.state.isAdmin = false;
    h.state.hideBots = false;
    h.fns.renderPlayerFilters();
    assert.equal(h.botToggle.hidden, false);
    assert.equal(h.botToggle.classList.contains('is-active'), false);
    assert.equal(h.botToggle.getAttribute('aria-checked'), 'false');
    h.state.signedOut = true;
    h.fns.renderPlayerFilters();
    assert.equal(h.botToggle.hidden, true);
  }

  // 4. Setting the zero-game filter persists and clears a hidden selection and Overview cache.
  {
    const h = makeHarness({
      initialState: {
        users: [
          { player_id: 'alice', games_count: 2 },
          { player_id: 'bob', games_count: 0 },
        ],
        selectedUserId: 'bob',
        selectedGameId: 7,
        games: [{ id: 7 }],
        gameDetails: { id: 7 },
        handStats: { handsCount: 5 },
        activeHandFilter: 'akq',
        comparisonData: { stale: true },
        comparisonError: 'err',
        comparisonCacheKey: 'cmp:1',
      },
    });
    h.fns.setPlayerFilter('hideZeroGameUsers', true);
    assert.equal(h.state.hideZeroGameUsers, true);
    assert.equal(JSON.parse(h.store.get('prefbuff_view_state_v1')).hideZeroGameUsers, true);
    assert.equal(h.state.comparisonData, null);
    assert.equal(h.state.comparisonError, '');
    assert.equal(h.state.comparisonCacheKey, '');
    assert.equal(h.state.selectedUserId, null);
    assert.equal(h.state.selectedGameId, null);
    assert.deepEqual(h.state.games, []);
    assert.equal(h.state.gameDetails, null);
    assert.equal(h.state.handStats, null);
    assert.equal(h.state.activeHandFilter, '');
    assert.equal(h.calls.render, 1);
  }

  // 5. The zero-game filter preserves selected users with games.
  {
    const h = makeHarness({
      initialState: {
        users: [
          { player_id: 'alice', games_count: 2 },
          { player_id: 'bob', games_count: 0 },
        ],
        selectedUserId: 'alice',
        selectedGameId: 1,
        games: [{ id: 1 }],
        gameDetails: { id: 1 },
      },
    });
    h.fns.setPlayerFilter('hideZeroGameUsers', true);
    assert.equal(h.state.selectedUserId, 'alice');
    assert.equal(h.state.selectedGameId, 1);
    assert.deepEqual(h.state.games, [{ id: 1 }]);
    assert.deepEqual(h.state.gameDetails, { id: 1 });
  }

  // The filters combine using the API's is_bot flag, not a name or ID convention.
  {
    const h = makeHarness({
      initialState: {
        selectedSeason: 'practice',
        users: [
          { player_id: 'alice', games_count: 2 },
          { player_id: 'bob', games_count: 0 },
          { player_id: 'bot-1', games_count: 2, is_bot: true },
          { player_id: 'bot-2', games_count: 0, is_bot: true },
        ],
        selectedUserId: 'bot-1',
        selectedGameId: 7,
        games: [{ id: 7 }],
        gameDetails: { id: 7 },
        handStats: { handsCount: 5 },
        comparisonData: { stale: true },
        comparisonCacheKey: 'cmp:1',
      },
    });
    h.fns.setPlayerFilter('hideBots', true);
    assert.equal(h.state.hideBots, true);
    assert.equal(JSON.parse(h.store.get('prefbuff_view_state_v1')).hideBots, true);
    assert.deepEqual(h.fns.visibleUsers().map(u => u.player_id), ['alice', 'bob']);
    assert.equal(h.state.selectedUserId, null);
    assert.equal(h.state.selectedGameId, null);
    assert.deepEqual(h.state.games, []);
    assert.equal(h.state.gameDetails, null);
    assert.equal(h.state.handStats, null);
    assert.equal(h.state.comparisonData, null);
    assert.equal(h.state.comparisonCacheKey, '');
    h.fns.setPlayerFilter('hideZeroGameUsers', true);
    assert.deepEqual(h.fns.visibleUsers().map(u => u.player_id), ['alice']);
    h.fns.setPlayerFilter('hideBots', false);
    assert.deepEqual(h.fns.visibleUsers().map(u => u.player_id), ['alice', 'bot-1']);
    h.fns.setPlayerFilter('hideZeroGameUsers', false);
    assert.deepEqual(h.fns.visibleUsers().map(u => u.player_id), ['alice', 'bob', 'bot-1', 'bot-2']);
  }

  // 6. selectSeason with hideZeroGameUsers clears selected user if 0 games in target season, else loads games.
  {
    const hClear = makeHarness({
      initialState: {
        hideZeroGameUsers: true,
        selectedSeason: 'current',
        selectedUserId: 'alice',
      },
      apiImpl: path => {
        if (path === 'api/users?season=practice') {
          return [{ player_id: 'alice', games_count: 0 }, { player_id: 'bob', games_count: 2 }];
        }
        throw new Error(`unexpected path: ${path}`);
      },
    });
    await hClear.fns.selectSeason('practice');
    assert.equal(hClear.state.selectedSeason, 'practice');
    assert.equal(hClear.state.selectedUserId, null);
    assert.equal(JSON.parse(hClear.store.get('prefbuff_view_state_v1')).selectedUserId, null);
    assert(!hClear.calls.api.some(p => p.includes('/games')));

    const hKeep = makeHarness({
      initialState: {
        hideZeroGameUsers: true,
        selectedSeason: 'current',
        selectedUserId: 'alice',
      },
      apiImpl: path => {
        if (path === 'api/users?season=1') {
          return [{ player_id: 'alice', games_count: 3 }, { player_id: 'bob', games_count: 0 }];
        }
        if (path === 'api/users/alice/games?season=1') return [{ id: 10 }];
        throw new Error(`unexpected path: ${path}`);
      },
    });
    await hKeep.fns.selectSeason('1');
    assert.equal(hKeep.state.selectedSeason, 1);
    assert.equal(hKeep.state.selectedUserId, 'alice');
    assert.deepEqual(hKeep.state.games, [{ id: 10 }]);
    assert.equal(hKeep.calls.handStats, 1);
  }
})().catch(err => {
  console.error(err);
  process.exit(1);
});
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout


def test_hand_stats_deals_and_overview_api(prefbuff):
    """Verify /stats, /deals, and /overview accuracy, auth, bot isolation, legacy deals, and live cache freshness."""
    alice, bob, carol = prefbuff.ids

    def make_deal(
        deal_id,
        declarer_id,
        contract,
        hands,
        decisions,
        tricks,
        scores,
        talon=(),
        discarded=(),
        force_legacy=False,
    ):
        d = pref_pb2.Deal()
        d.id = deal_id
        if declarer_id is not None:
            d.declarer_id = declarer_id
        if contract is not None:
            d.contract = contract
        d.talon.extend(talon)
        d.discarded_cards.extend(discarded)
        for pid, cards in hands.items():
            d.hands[pid].cards.extend(cards)
        for pid, choice in decisions.items():
            d.decisions[pid] = choice
        for pid, tr in tricks.items():
            d.tricks[pid] = tr
        for pid, (pool, dump, whists, mmr) in scores.items():
            sc = d.scores[pid]
            sc.pool, sc.dump, sc.whists, sc.mmr = pool, dump, whists, mmr
        if force_legacy:
            stored = pref_pb2.StoredDeal()
            stored.legacy = d.SerializeToString(deterministic=True)
            return stored.SerializeToString(deterministic=True)
        return prefdata.deal_to_row(pref_pb2, d)

    # Clear fixture deals/games so we can assert exact stats across all 10 filters and edge cases.
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('DELETE FROM user_games')
        conn.execute('DELETE FROM games')
        conn.execute('DELETE FROM deals')

        # Ranked game 10: Alice, Bob, Carol + dealer sitting out (4-player game)
        # Deal 1: Alice declares 6♠ with AKQJ of spades (AKQ + AKQJ) + 2 other aces (3 aces total)
        d1 = make_deal(
            1, alice, '6♠',
            hands={
                alice: ['ace_of_spades', 'king_of_spades', 'queen_of_spades', 'jack_of_spades',
                        'ace_of_hearts', 'ace_of_clubs', '7_of_diamonds', '8_of_diamonds',
                        '9_of_diamonds', '10_of_diamonds'],
                bob: ['10_of_spades', '9_of_spades', '8_of_spades', '7_of_spades',
                      'king_of_hearts', 'queen_of_hearts', 'jack_of_hearts', '10_of_hearts',
                      '9_of_hearts', '8_of_hearts'],
                carol: [],  # sitting out (dealer)
            },
            decisions={alice: '6♠', bob: 'Whist'},
            tricks={alice: 7, bob: 3},
            scores={alice: (2, 0, 10, 12), bob: (0, 1, 2, -8), carol: (0, 0, 4, -4)},
            talon=('ace_of_diamonds', '7_of_clubs'),
            discarded=('7_of_diamonds', '8_of_diamonds'),
        )
        # Deal 2: All pass (bob takes 0 tricks, alice takes 4 tricks)
        d2 = make_deal(
            2, None, 'Pass',
            hands={
                alice: ['7_of_spades', '8_of_spades', '9_of_spades', '10_of_spades',
                        '7_of_hearts', '8_of_hearts', '9_of_hearts', '10_of_hearts',
                        '7_of_clubs', '8_of_clubs'],
                bob: ['7_of_diamonds', '8_of_diamonds', '9_of_diamonds', '10_of_diamonds',
                      'jack_of_clubs', 'queen_of_clubs', 'king_of_clubs', '9_of_clubs',
                      '10_of_clubs', 'jack_of_spades'],
            },
            decisions={alice: 'Pass', bob: 'Pass'},
            tricks={alice: 4, bob: 0},
            scores={alice: (0, 4, 0, -6), bob: (2, 0, 0, 6)},
            talon=('queen_of_spades', 'king_of_spades'),
        )
        # Deal 3: Legacy-wrapped Misère by Alice (explicitly stored via StoredDeal.legacy)
        d3 = make_deal(
            3, alice, 'Misère',
            hands={
                alice: ['7_of_spades', '8_of_spades', '7_of_hearts', '8_of_hearts',
                        '7_of_clubs', '8_of_clubs', '7_of_diamonds', '8_of_diamonds',
                        '9_of_diamonds', '9_of_clubs'],
                bob: ['ace_of_spades', 'king_of_spades', 'queen_of_spades', 'jack_of_spades',
                      'ace_of_hearts', 'king_of_hearts', 'queen_of_hearts', 'ace_of_clubs',
                      'king_of_clubs', 'queen_of_clubs'],
            },
            decisions={alice: 'Misère', bob: 'Pass'},
            tricks={alice: 0, bob: 10},
            scores={alice: (10, 0, 0, 20), bob: (0, 0, 0, -20)},
            talon=('10_of_spades', '9_of_spades'),
            force_legacy=True,
        )
        # Deal 4: Alice declares 10♠ (check level 10 parsing & declarer fallback when decision absent)
        d4 = make_deal(
            4, alice, '10♠',
            hands={
                alice: ['ace_of_spades', 'king_of_spades', 'queen_of_spades', '10_of_spades',
                        'ace_of_hearts', 'king_of_hearts', 'ace_of_diamonds', 'king_of_diamonds',
                        'ace_of_clubs', 'king_of_clubs'],
                bob: ['7_of_spades', '8_of_spades', '9_of_spades', '7_of_hearts',
                      '8_of_hearts', '9_of_hearts', '7_of_diamonds', '8_of_diamonds',
                      '7_of_clubs', '8_of_clubs'],
            },
            decisions={bob: 'Pass'},
            tricks={alice: 10, bob: 0},
            scores={alice: (10, 0, 0, 14), bob: (0, 0, 0, -14)},
            talon=('jack_of_hearts', 'queen_of_hearts'),
        )
        conn.execute('INSERT INTO games VALUES (10)')
        for did, blob in ((1, d1), (2, d2), (3, d3), (4, d4)):
            conn.execute('INSERT INTO deals VALUES (10, ?, ?)', (did, blob))
        # Voided game for Carol (Carol's row removed, Alice & Bob keep theirs)
        conn.execute('INSERT INTO user_games VALUES (?, 10, 1, 1700000010, 1200, 22, 4, 10, 40)', (alice,))
        conn.execute('INSERT INTO user_games VALUES (?, 10, 1, 1700000010, 1200, 2, 1, 2, -36)', (bob,))

        # Practice game 20: Alice + Dealina (bot-1); Bob has no practice game.
        p1 = make_deal(
            1, 'bot-1', '7♥',
            hands={
                alice: ['7_of_spades', '8_of_spades', '9_of_spades', '7_of_hearts',
                        '8_of_hearts', '9_of_hearts', '7_of_diamonds', '8_of_diamonds',
                        '7_of_clubs', '8_of_clubs'],
                'bot-1': ['ace_of_hearts', 'king_of_hearts', 'queen_of_hearts', 'jack_of_hearts',
                          'ace_of_spades', 'ace_of_clubs', '10_of_hearts', '9_of_hearts',
                          '8_of_clubs', '7_of_clubs'],
            },
            decisions={alice: 'Whist', 'bot-1': '7♥'},
            tricks={alice: 3, 'bot-1': 7},
            scores={alice: (0, 2, 4, -8), 'bot-1': (4, 0, 0, 8)},
            talon=('ace_of_diamonds', 'king_of_diamonds'),
        )
        conn.execute('INSERT INTO games VALUES (20)')
        conn.execute('INSERT INTO deals VALUES (20, 1, ?)', (p1,))
        conn.execute('INSERT INTO user_games VALUES (?, 20, 2, 1700000020, 900, 0, 2, 4, -8)', (alice,))

    # Auth and validation errors
    assert prefbuff(f'api/users/{alice}/stats')[0] == 401
    assert prefbuff(f'api/users/{alice}/deals?filter=hands')[0] == 401
    assert prefbuff('api/overview')[0] == 401
    assert prefbuff(f'api/users/{carol}/stats', as_player=alice)[0] == 403
    assert prefbuff(f'api/users/{carol}/deals?filter=hands', as_player=alice)[0] == 403
    assert prefbuff(f'api/users/{alice}/deals?filter=bogus', as_player=alice)[0] == 400
    assert prefbuff(f'api/users/{alice}/stats?scope=bogus', as_player=alice)[0] == 400
    assert prefbuff('api/overview?scope=bogus', as_player=alice)[0] == 400
    assert prefbuff(f'api/users/{alice}/stats?season=99', as_player=alice)[0] == 400

    # Alice has subscription -> opponents includes Bob (friend) and excludes Carol (not friend)
    status, body = prefbuff(f'api/users/{alice}/stats', as_player=alice)
    assert status == 200
    payload = json.loads(body)
    assert payload['games_count'] == 1 and payload['latest_game_id'] == 10
    s = payload['stats']
    assert s['handsCount'] == 4 and s['dealsCount'] == 4
    assert s['dealsPositive'] == 3 and s['dealsNegative'] == 1 and s['dealsMmrSum'] == 40
    assert s['declarerCategory']['count'] == 3 and s['miserCount'] == 1
    assert s['declared6Count'] == 1 and s['declared10Count'] == 1
    assert s['suitedAKQCategory']['count'] == 2 and s['suitedAKQJCategory']['count'] == 1
    assert s['threePlusAcesCategory']['count'] == 2
    assert s['passingCategory']['count'] == 1 and s['passingZeroTricksCount'] == 0
    assert s['passCategory']['count'] == 1
    assert s['avgDeclarerTalonHcp'] == pytest.approx((4 + 0 + 3) / 3)
    assert set(payload['opponents'].keys()) == {bob}
    assert payload['opponents'][bob]['player_name'] == 'Bob'
    assert payload['opponents'][bob]['gameTotals']['totalMmr'] == -36

    # Bob has NO subscription -> opponents is empty
    status, body = prefbuff(f'api/users/{bob}/stats', as_player=bob)
    assert status == 200
    bob_payload = json.loads(body)
    assert bob_payload['opponents'] == {}
    assert bob_payload['stats']['whistCategory']['count'] == 1
    assert bob_payload['stats']['passingZeroTricksCount'] == 1
    assert bob_payload['stats']['passingZeroTricksPct'] == '100.0%'
    assert bob_payload['stats']['suitedAKQCategory']['count'] == 1
    assert bob_payload['stats']['suitedAKQJCategory']['count'] == 1

    # Grant admin to Bob & check Carol's voided game is excluded from Carol's Overview entry
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE users SET admin = 1 WHERE player_id = ?', (bob,))
    assert prefbuff(f'api/users/{carol}/stats', as_player=bob)[0] == 200
    overview = json.loads(prefbuff('api/overview', as_player=bob)[1])['by_user']
    assert overview[alice]['totals']['totalGames'] == 1
    assert overview[bob]['totals']['totalGames'] == 1
    assert overview[carol]['totals']['totalGames'] == 0
    assert overview[carol]['stats']['handsCount'] == 0
    assert overview[carol]['stats']['dealsCount'] == 0

    # scope=friends narrows Overview for admin
    friends_overview = json.loads(prefbuff('api/overview?scope=friends', as_player=bob)[1])['by_user']
    assert set(friends_overview.keys()) == {alice, bob}

    # Unknown user returns 404 for admin
    assert prefbuff('api/users/does-not-exist/stats', as_player=bob)[0] == 404
    assert prefbuff('api/users/does-not-exist/deals?filter=hands', as_player=bob)[0] == 404

    # All 10 filters on /deals
    expected_counts = {
        'hands': 4, 'akq': 2, 'akqj': 1, 'aces3': 2, 'miser': 1,
        'declarer': 3, 'pass': 1, 'passing': 1, 'passingZero': 0, 'whist': 0,
    }
    for flt, count in expected_counts.items():
        rows = json.loads(prefbuff(f'api/users/{alice}/deals?filter={flt}', as_player=alice)[1])
        assert len(rows) == count, f'filter {flt}: expected {count}, got {len(rows)}'
    akqj_row = json.loads(prefbuff(f'api/users/{alice}/deals?filter=akqj', as_player=alice)[1])[0]
    assert akqj_row['gameId'] == 10 and akqj_row['gameDisplayId'] == 1 and akqj_row['dealId'] == 1
    assert akqj_row['declarerName'] == 'Alice' and akqj_row['mmr'] == 12
    assert 'ace_of_spades' in akqj_row['cards'] and 'ace_of_diamonds' in akqj_row['talon']
    miser_row = json.loads(prefbuff(f'api/users/{alice}/deals?filter=miser', as_player=alice)[1])[0]
    assert miser_row['dealId'] == 3 and miser_row['contract'] == 'Misère'
    bob_p0 = json.loads(prefbuff(f'api/users/{bob}/deals?filter=passingZero', as_player=bob)[1])
    assert len(bob_p0) == 1 and bob_p0[0]['dealId'] == 2

    # Practice bot isolation: Alice sees Dealina (1 game), Bob does not.
    alice_bot_stats = json.loads(prefbuff('api/users/bot-1/stats?season=practice', as_player=alice)[1])
    assert alice_bot_stats['games_count'] == 1 and alice_bot_stats['stats']['handsCount'] == 1
    assert alice_bot_stats['stats']['declared7Count'] == 1
    assert alice_bot_stats['stats']['suitedAKQJCategory']['count'] == 1
    alice_bot_deals = json.loads(prefbuff('api/users/bot-1/deals?season=practice&filter=declarer', as_player=alice)[1])
    assert len(alice_bot_deals) == 1 and alice_bot_deals[0]['declarerName'] == 'Dealina'
    bob_bot_stats = json.loads(prefbuff('api/users/bot-1/stats?season=practice', as_player=bob)[1])
    assert bob_bot_stats['games_count'] == 0 and bob_bot_stats['stats']['handsCount'] == 0
    assert json.loads(prefbuff('api/users/bot-1/deals?season=practice&filter=hands', as_player=bob)[1]) == []
    # Bots are not accessible outside practice view.
    assert prefbuff('api/users/bot-1/stats', as_player=bob)[0] == 404
    assert prefbuff('api/users/bot-1/deals?filter=hands', as_player=bob)[0] == 404

    # Overview in practice view includes bots for Alice only.
    alice_p_ov = json.loads(prefbuff('api/overview?season=practice', as_player=alice)[1])['by_user']
    assert alice_p_ov['bot-1']['totals']['totalMmr'] == 8 and alice_p_ov['bot-1']['stats']['handsCount'] == 1
    bob_p_ov = json.loads(prefbuff('api/overview?season=practice', as_player=bob)[1])['by_user']
    assert 'bot-1' not in bob_p_ov

    # Content-addressed cache reflects modified deal blob immediately.
    d4_updated = make_deal(
        4, alice, '9♠',
        hands={
            alice: ['ace_of_spades', 'king_of_spades', 'queen_of_spades', '10_of_spades',
                    'ace_of_hearts', 'king_of_hearts', 'ace_of_diamonds', 'king_of_diamonds',
                    'ace_of_clubs', 'king_of_clubs'],
            bob: ['7_of_spades', '8_of_spades', '9_of_spades', '7_of_hearts',
                  '8_of_hearts', '9_of_hearts', '7_of_diamonds', '8_of_diamonds',
                  '7_of_clubs', '8_of_clubs'],
        },
        decisions={bob: 'Pass'},
        tricks={alice: 9, bob: 1},
        scores={alice: (8, 0, 0, 14), bob: (0, 0, 0, -14)},
        talon=('jack_of_hearts', 'queen_of_hearts'),
    )
    with sqlite3.connect(prefbuff.db) as conn:
        conn.execute('UPDATE deals SET data = ? WHERE game_id = 10 AND deal_id = 4', (d4_updated,))
    after = json.loads(prefbuff(f'api/users/{alice}/stats', as_player=alice)[1])['stats']
    assert after['declared10Count'] == 0 and after['declared9Count'] == 1


def test_hand_stats_and_overview_client_flow(project_dir):
    """Frontend uses single-request /stats, /overview, and cached on-demand /deals with stale-response cancellation."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');
assert(!html.includes('function computeHandStatsForPlayer('), 'dead computeHandStatsForPlayer should be removed');
assert(!html.includes('function collectMatchesForPlayer('), 'dead collectMatchesForPlayer should be removed');

function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'const CURRENT_SEASON = "current";',
  'const ALL_SEASONS = "all";',
  'const PRACTICE = "practice";',
  'const EVERYTHING = "everything";',
  'const PLAYERS_SCOPE_ALL = "all";',
  'const PLAYERS_SCOPE_FRIENDS = "friends";',
  'let lastDataVersion = 7;',
  extractFn('L'),
  extractFn('isUnauthorized'),
  extractFn('isPracticeView'),
  extractFn('isEverythingView'),
  extractFn('currentSeason'),
  extractFn('selectedSeasonInfo'),
  extractFn('seasonKey'),
  extractFn('usersQuery'),
  extractFn('visibleUsers'),
  extractFn('resetHandStats'),
  extractFn('profitabilityRateText'),
  extractFn('formatCompactNumber'),
  extractFn('formatDuration'),
  extractFn('buildTotals'),
  extractFn('emptyHandStats'),
  extractFn('handStatsKeyFor'),
  extractFn('handStatsKey'),
  extractFn('loadHandStatsIfNeeded'),
  extractFn('loadFilteredDealsIfNeeded'),
  extractFn('toggleHandFilter'),
  extractFn('comparisonKey'),
  extractFn('loadComparisonIfNeeded'),
  'return { resetHandStats, handStatsKey, loadHandStatsIfNeeded, loadFilteredDealsIfNeeded, toggleHandFilter, comparisonKey, loadComparisonIfNeeded };',
].join('\n');

const factory = new Function('state', 'api', 'renderMain', 'saveViewState', 'showSignedOut', code);

function makeHarness(apiImpl, initialState = {}) {
  const calls = { api: [], renderMain: 0, signedOut: 0, saved: 0 };
  const state = {
    users: [{ player_id: 'alice', player_name: 'Alice', games_count: 2 }, { player_id: 'bob', player_name: 'Bob', games_count: 0 }],
    seasons: [{ id: 1, current: true }],
    selectedSeason: 'current',
    selectedUserId: 'alice',
    selectedGameId: null,
    selectedGameDisplayId: null,
    games: [{ id: 12 }, { id: 10 }],
    gameDetails: null,
    gameDetailsMessage: '',
    handStats: null,
    handStatsCacheKey: '',
    handStatsLoading: false,
    handStatsLoadingKey: '',
    handStatsRequestId: 0,
    handStatsError: '',
    handMatches: {},
    handMatchesLoading: false,
    handMatchesError: '',
    handMatchesRequestId: 0,
    activeHandFilter: '',
    opponentHandStats: {},
    comparisonMode: false,
    comparisonSelectedUserIds: [],
    comparisonData: null,
    comparisonLoading: false,
    comparisonError: '',
    comparisonCacheKey: '',
    comparisonRequestId: 0,
    playersScope: 'all',
    hasSubscription: true,
    hideZeroGameUsers: false,
    hideBots: false,
    ...initialState,
  };
  const api = async path => {
    calls.api.push(path);
    return apiImpl(path);
  };
  const renderMain = () => { calls.renderMain += 1; };
  const saveViewState = () => { calls.saved += 1; };
  const showSignedOut = () => { calls.signedOut += 1; };
  const fns = factory(state, api, renderMain, saveViewState, showSignedOut);
  return { state, calls, fns };
}

(async () => {
  // 1. Eager /stats load resolves exact handStatsCacheKey and does not re-fetch after loadGames.
  {
    const h = makeHarness(
      path => {
        if (path === 'api/users/alice/stats') {
          return { games_count: 2, latest_game_id: 12, stats: { handsCount: 15 }, opponents: { bob: { player_name: 'Bob' } } };
        }
        if (path === 'api/users/alice/deals?filter=akq') {
          return [{ gameId: 12, dealId: 3, mmr: 4 }];
        }
        throw new Error(`unexpected ${path}`);
      },
      { games: [] },
    );
    await h.fns.loadHandStatsIfNeeded({ eager: true });
    assert.deepEqual(h.state.handStats, { handsCount: 15 });
    assert.deepEqual(h.state.opponentHandStats, { bob: { player_name: 'Bob' } });
    h.state.games = [{ id: 12 }, { id: 10 }];
    assert.equal(h.state.handStatsCacheKey, h.fns.handStatsKey());
    await h.fns.loadHandStatsIfNeeded();
    assert.deepEqual(h.calls.api, ['api/users/alice/stats']);

    // Filter loads on demand and is cached on repeat toggle.
    h.fns.toggleHandFilter('akq');
    await new Promise(r => setImmediate(r));
    assert.deepEqual(h.calls.api, ['api/users/alice/stats', 'api/users/alice/deals?filter=akq']);
    assert.equal(h.state.handMatches.akq.length, 1);
    h.fns.toggleHandFilter('akq');
    assert.equal(h.state.activeHandFilter, '');
    h.fns.toggleHandFilter('akq');
    await new Promise(r => setImmediate(r));
    assert.deepEqual(h.calls.api, ['api/users/alice/stats', 'api/users/alice/deals?filter=akq']);
  }

  // 2. Rapid user switch discards stale /stats response.
  {
    let releaseAlice;
    const alicePromise = new Promise(resolve => { releaseAlice = resolve; });
    const h = makeHarness(path => {
      if (path === 'api/users/alice/stats') return alicePromise;
      if (path === 'api/users/bob/stats') return { games_count: 1, latest_game_id: 5, stats: { handsCount: 9 }, opponents: {} };
      throw new Error(`unexpected ${path}`);
    });
    const p1 = h.fns.loadHandStatsIfNeeded();
    h.fns.resetHandStats();
    h.state.selectedUserId = 'bob';
    h.state.games = [{ id: 5 }];
    const p2 = h.fns.loadHandStatsIfNeeded();
    await p2;
    releaseAlice({ games_count: 2, latest_game_id: 12, stats: { handsCount: 99 }, opponents: {} });
    await p1;
    assert.equal(h.state.handStats.handsCount, 9);
  }

  // 3. Overview makes a single api/overview call and fills missing 0-game users cleanly.
  {
    const h = makeHarness(
      path => {
        if (path === 'api/overview?season=practice&scope=friends') {
          return { by_user: { alice: { totals: { totalGames: 2, totalMmr: 10 }, stats: { handsCount: 20 } } } };
        }
        throw new Error(`unexpected ${path}`);
      },
      { comparisonMode: true, selectedSeason: 'practice', playersScope: 'friends' },
    );
    await h.fns.loadComparisonIfNeeded();
    assert.deepEqual(h.calls.api, ['api/overview?season=practice&scope=friends']);
    assert.equal(h.state.comparisonData.byUser.alice.stats.handsCount, 20);
    assert.equal(h.state.comparisonData.byUser.bob.stats.handsCount, 0);
    assert.equal(h.state.comparisonData.byUser.bob.totals.totalGames, 0);
  }

  // 4. 401 from /stats, /deals, or /overview calls showSignedOut.
  {
    const h = makeHarness(() => {
      const err = new Error('HTTP 401');
      err.status = 401;
      throw err;
    });
    await h.fns.loadHandStatsIfNeeded();
    assert.equal(h.calls.signedOut, 1);
    await h.fns.loadFilteredDealsIfNeeded('hands');
    assert.equal(h.calls.signedOut, 2);
    h.state.comparisonMode = true;
    await h.fns.loadComparisonIfNeeded();
    assert.equal(h.calls.signedOut, 3);
  }
})().catch(err => {
  console.error(err);
  process.exit(1);
});
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout


def test_game_mmr_trend_graph(project_dir):
    """Per-game MMR trend graph tracks cumulative deal scores chronologically and snaps hover tooltips to deals."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');

// Verify placement: right after the game heading <h2> and before the .deal list inside dealsSection.
const sectionStart = html.indexOf('} else if (state.gameDetails && Array.isArray(state.gameDetails.deals)');
assert(sectionStart >= 0, 'missing gameDetails deals section');
const sectionChunk = html.slice(sectionStart, sectionStart + 1400);
const h2Pos = sectionChunk.indexOf('<h2>');
const panelPos = sectionChunk.indexOf('class="trend-panel game-trend-panel"');
const dealPos = sectionChunk.indexOf('<div class="deal" data-deal-id="${deal.id}">');
assert(h2Pos >= 0 && panelPos > h2Pos && dealPos > panelPos,
  `expected h2 (${h2Pos}) < game-trend-panel (${panelPos}) < deal (${dealPos})`);

function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'let lang = "en";',
  'let lastTip = "";',
  'const classes = new Set();',
  'const statTooltipEl = {',
  '  classList: {',
  '    remove: (...cs) => cs.forEach(c => classes.delete(c)),',
  '    add: c => classes.add(c),',
  '  },',
  '};',
  'const showStatTooltip = (text) => { lastTip = text; };',
  extractFn('L'),
  extractFn('formatSignedInteger'),
  extractFn('scoreClass'),
  extractFn('buildTrendSvg'),
  extractFn('buildMmrTrendSvg'),
  extractFn('buildGameMmrTrendSvg'),
  extractFn('trendEventMetrics'),
  extractFn('showTrendTooltip'),
  'return { buildTrendSvg, buildMmrTrendSvg, buildGameMmrTrendSvg, trendEventMetrics, showTrendTooltip,',
  '  setLang: v => { lang = v; }, getTip: () => lastTip, getClasses: () => [...classes] };',
].join('\n');

const h = new Function(code)();

// 1. Sorts deals ascending by id, accumulates MMR for selected player, handles missing score entries.
const deals = [
  { id: 4, scores: { alice: { mmr: 12 }, bob: { mmr: -12 } } },
  { id: 1, scores: { alice: { mmr: -5 }, bob: { mmr: 5 } } },
  { id: 3, scores: { bob: { mmr: 0 } } },
  { id: 2, scores: { alice: { mmr: 10 }, bob: { mmr: -10 } } },
];
const gt = h.buildGameMmrTrendSvg(deals, 'alice', 600);
assert.deepEqual(gt.dealIds, [1, 2, 3, 4]);
assert.deepEqual(gt.deltas, [-5, 10, 0, 12]);
assert.deepEqual(gt.cumulative, [-5, 5, 5, 17]);
assert.equal(gt.end, 17);
assert.equal(gt.hasPlayerScores, true);
assert(gt.svg.includes('stroke="var(--red)"'), 'expected negative segment');
assert(gt.svg.includes('stroke="var(--green)"'), 'expected positive segment');
assert(gt.svg.includes('stroke="var(--orange)"'), 'expected zero crossing point');
assert(gt.svg.includes('stroke-dasharray="4 3"'), 'expected dashed zero line');
assert(gt.svg.includes('class="trend-label"'), 'expected value labels');
assert(gt.svg.includes('class="trend-hover-line"'), 'expected hover line');

// 2. Edge cases: empty, single deal, player absent, all-zero scores.
const empty = h.buildGameMmrTrendSvg([], 'alice', 500);
assert.deepEqual(empty.cumulative, []);
assert.equal(empty.hasPlayerScores, false);
assert.deepEqual(empty.dealIds, []);

const noPlayer = h.buildGameMmrTrendSvg(deals, '', 500);
assert.equal(noPlayer.hasPlayerScores, false);

const absent = h.buildGameMmrTrendSvg(deals, 'carol', 500);
assert.equal(absent.hasPlayerScores, false);
assert.deepEqual(absent.cumulative, [0, 0, 0, 0]);

const single = h.buildGameMmrTrendSvg([{ id: 7, scores: { alice: { mmr: 6 } } }], 'alice', 500);
assert.deepEqual(single.cumulative, [6]);
assert.equal(single.hasPlayerScores, true);

const allZero = h.buildGameMmrTrendSvg([
  { id: 1, scores: { alice: { mmr: 0 } } },
  { id: 2, scores: { alice: { mmr: 0 } } },
], 'alice', 500);
assert.equal(allZero.hasPlayerScores, true);
assert.deepEqual(allZero.cumulative, [0, 0]);

// 3. Season games trend wrapper remains unchanged in behavior.
const mt = h.buildMmrTrendSvg([{ id: 2, mmr: 8 }, { id: 1, mmr: -3 }], 560);
assert.deepEqual(mt.cumulative, [-3, 5]);
assert.equal(mt.end, 5);
assert.equal(mt.width, 560);
assert.equal(mt.height, 96);

// 4. Hover tooltip snaps to deal for game graph (en/ua/ru) and interpolates for games graph.
const makePanel = (dataset) => {
  const attrs = {};
  const hoverLine = {
    style: { display: 'none' },
    setAttribute: (k, v) => { attrs[k] = v; },
  };
  const svg = {
    getBoundingClientRect: () => ({ left: 0, width: 600 }),
    querySelector: () => hoverLine,
  };
  return {
    dataset,
    querySelector: () => svg,
    _attrs: attrs,
    _hoverLine: hoverLine,
  };
};

const gamePanel = makePanel({
  mmrValues: '-5,5,5,17',
  dealIds: '1,2,3,4',
  dealDeltas: '-5,10,0,12',
  viewWidth: '600',
  viewHeight: '96',
  padX: '6',
});
// clientX=204 -> xInViewBox=204 -> ratio=(204-6)/588=0.3367 -> rawIndex=1.01 -> snaps to index 1 (deal 2)
h.setLang('en');
h.showTrendTooltip({ currentTarget: gamePanel, clientX: 204 });
assert.equal(h.getTip(), 'Deal 2 · 5 MMR (+10)');
assert.equal(gamePanel._hoverLine.style.display, 'block');
assert.equal(gamePanel._attrs.x1, '202.00');
assert.deepEqual(h.getClasses(), ['score-good']);

h.setLang('ua');
h.showTrendTooltip({ currentTarget: gamePanel, clientX: 6 });
assert.equal(h.getTip(), 'Роздача 1 · Рейтинг: -5 (-5)');
assert.deepEqual(h.getClasses(), ['score-bad']);

h.setLang('ru');
h.showTrendTooltip({ currentTarget: gamePanel, clientX: 398 });
assert.equal(h.getTip(), 'Раздача 3 · Рейтинг: 5 (0)');

// Season games graph still interpolates without dealIds.
h.setLang('en');
const seasonPanel = makePanel({
  mmrValues: '0,10',
  viewWidth: '600',
  viewHeight: '96',
  padX: '6',
});
h.showTrendTooltip({ currentTarget: seasonPanel, clientX: 300 });
assert.equal(h.getTip(), '5 MMR');
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout


def test_mobile_game_tables_layout(project_dir):
    """Game, deal, and filtered deal tables switch to labeled card rows on narrow screens."""
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = r"""
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('tools/prefbuff/index.html', 'utf8');

// CSS rules: desktop nowrap and narrow-screen card layout placed after zebra/hover rules.
assert(html.includes('.games-table-wrap td { white-space: nowrap; }'), 'missing desktop games td nowrap');
assert(html.includes('.games-table-wrap td.empty { white-space: normal; }'), 'missing games empty wrap');
assert(html.includes('.filtered-deals-table .col-decision { width: auto; }'), 'missing filtered col-decision override');
assert(html.includes('@container (max-width: 860px)'), 'missing medium container rule');
const mobileBlockPos = html.indexOf('@container (max-width: 700px)');
const zebraPos = html.indexOf('tbody tr:nth-child(odd) td { background: var(--table-bg-alt); }');
assert(mobileBlockPos > zebraPos && zebraPos > 0, 'mobile container block must follow desktop zebra rules');
for (const marker of [
  '.games-table-wrap tbody tr.game-row',
  '.deals-table tbody tr.deal-player-row',
  '.deals-table tbody tr.deal-talon-row',
  '.filtered-deals-table tbody tr.filtered-deal-row',
  'td[data-label]::before',
]) {
  assert(html.includes(marker), `missing mobile CSS rule: ${marker}`);
}

// Rendered template markers in renderMain.
for (const marker of [
  '<tr class="filtered-deal-row">',
  '<td class="col-game" data-label="${esc(headers.game)}">${m.gameDisplayId}</td>',
  '<td class="col-contract" data-label="${esc(headers.contract)}">',
  '<td class="col-date" data-label="${esc(headers.date)}">${esc(r.date)}</td>',
  '<td class="col-time" data-label="${esc(headers.time)}">${esc(r.time)}</td>',
  '<td class="col-result ${scoreClass(String(r.mmr))}">${esc(r.result)}</td>',
  '<tr class="deal-talon-row">',
  '<td class="deal-empty-cell"></td>',
  '${dealRows(deal, headers)}',
]) {
  assert(html.includes(marker), `missing template marker: ${marker}`);
}

function extractFn(name) {
  const start = html.search(new RegExp(`(?:async )?function ${name}\\(`));
  assert(start >= 0, `missing function ${name}`);
  const end = html.indexOf('\n    }', start);
  assert(end > start, `unterminated function ${name}`);
  return html.slice(start, end + '\n    }'.length);
}

const code = [
  'let lang = "en";',
  'const state = { selectedGameId: 1, pendingGameScrollId: null };',
  'const esc = s => String(s).replace(/&/g, "&amp;").replace(/"/g, "&quot;").replace(/</g, "&lt;").replace(/>/g, "&gt;");',
  'const allPlayersPassed = () => false;',
  'const normalizeContract = c => c;',
  'const bidHtml = b => esc(b);',
  'const nameByPlayerId = pid => pid;',
  'const scoreClass = () => "score-good";',
  'const dealCardsHtml = cards => cards.join(" ");',
  extractFn('L'),
  extractFn('columnHeaders'),
  extractFn('dealRows'),
  extractFn('syncGamesTableViewport'),
  extractFn('syncSelectedGameIntoView'),
  extractFn('syncFilteredTableViewport'),
  'return { state, setLang: v => { lang = v; }, dealRows, syncGamesTableViewport, syncSelectedGameIntoView, syncFilteredTableViewport };',
].join('\n');

let computedDisplay = 'table-row';
const getComputedStyle = () => ({ display: computedDisplay });
const h = new Function('getComputedStyle', code)(getComputedStyle);

const sampleDeal = {
  declarer_id: 'alice',
  contract: '7♠',
  talon: ['7♣', '8♣'],
  discarded_cards: [],
  hands: { alice: ['A♠', 'K♠'] },
  decisions: { alice: '7♠' },
  tricks: { alice: 7 },
  scores: { alice: { dump: 0, pool: 4, whists: 2, mmr: 12 } },
};

h.setLang('en');
const enRows = h.dealRows(sampleDeal);
assert(enRows.includes('class="deal-player-row"'));
assert(enRows.includes('class="col-name"'));
assert(enRows.includes('class="col-decision"'));
assert(enRows.includes('class="col-tricks" data-label="TRICKS"'));
assert(enRows.includes('class="col-dpw" data-label="Dump/Pool/Whists"'));
assert(enRows.includes('class="col-mmr score-good" data-label="MMR"'));
assert(enRows.includes('class="col-cards cards"'));

h.setLang('ua');
const uaRows = h.dealRows(sampleDeal);
assert(uaRows.includes('data-label="ВЗЯТКИ"'));
assert(uaRows.includes('data-label="Гора/Пуля/Вісти"'));
assert(uaRows.includes('data-label="РЕЙТИНГ"'));

h.setLang('ru');
const ruRows = h.dealRows(sampleDeal);
assert(ruRows.includes('data-label="ВЗЯТКИ"'));
assert(ruRows.includes('data-label="Гора/Пуля/Висты"'));
assert(ruRows.includes('data-label="РЕЙТИНГ"'));

// Viewport sync uses 3/6 rows in desktop table mode and 2/3 rows in mobile card grid mode.
function makeWrap({ headerH, rowH, scrollTop = 0, clientHeight = 200, rowRect = null, wrapRect = null }) {
  const thead = { getBoundingClientRect: () => ({ height: headerH }) };
  const headerRow = { parentElement: thead, getBoundingClientRect: () => ({ height: headerH }) };
  const firstDataRow = { getBoundingClientRect: () => ({ height: rowH }) };
  const targetRow = {
    offsetTop: 999,
    offsetHeight: 50,
    getBoundingClientRect: () => rowRect,
  };
  const wrap = {
    style: {},
    scrollTop,
    clientHeight,
    getBoundingClientRect: () => wrapRect || { top: 0, height: clientHeight },
    querySelector: sel => {
      if (sel === 'thead') return thead;
      if (sel === 'thead tr') return headerRow;
      if (sel === 'tbody tr') return firstDataRow;
      if (sel.startsWith('tr[data-game-id=')) return targetRow;
      return null;
    },
  };
  return {
    wrap,
    root: { querySelector: sel => (sel === '.games-table-wrap' || sel === '.filtered-table-wrap' ? wrap : null) },
  };
}

computedDisplay = 'table-row';
const gDesktop = makeWrap({ headerH: 30, rowH: 40 });
h.syncGamesTableViewport(gDesktop.root);
assert.equal(gDesktop.wrap.style.maxHeight, '152px'); // 30 + 40 * 3 + 2

const fDesktop = makeWrap({ headerH: 30, rowH: 40 });
h.syncFilteredTableViewport(fDesktop.root);
assert.equal(fDesktop.wrap.style.maxHeight, '272px'); // 30 + 40 * 6 + 2

computedDisplay = 'grid';
const gMobile = makeWrap({ headerH: 50, rowH: 90 });
h.syncGamesTableViewport(gMobile.root);
assert.equal(gMobile.wrap.style.maxHeight, '232px'); // 50 + 90 * 2 + 2

const fMobile = makeWrap({ headerH: 50, rowH: 100 });
h.syncFilteredTableViewport(fMobile.root);
assert.equal(fMobile.wrap.style.maxHeight, '352px'); // 50 + 100 * 3 + 2

// Scroll sync uses bounding rects and keeps row clear of the sticky header.
const sUp = makeWrap({
  headerH: 48,
  rowH: 90,
  scrollTop: 120,
  clientHeight: 230,
  wrapRect: { top: 100, height: 230 },
  rowRect: { top: 120, height: 90 }, // rowTop = 20 + 120 = 140 < viewTop (120 + 48 = 168)
});
h.state.pendingGameScrollId = 7;
h.syncSelectedGameIntoView(sUp.root);
assert.equal(sUp.wrap.scrollTop, 92); // 140 - 48
assert.equal(h.state.pendingGameScrollId, null);

const sDown = makeWrap({
  headerH: 48,
  rowH: 90,
  scrollTop: 0,
  clientHeight: 230,
  wrapRect: { top: 100, height: 230 },
  rowRect: { top: 280, height: 90 }, // rowTop = 180, rowBottom = 270 > viewBottom (230)
});
h.state.pendingGameScrollId = 8;
h.syncSelectedGameIntoView(sDown.root);
assert.equal(sDown.wrap.scrollTop, 40); // 270 - 230
assert.equal(h.state.pendingGameScrollId, null);
"""
    result = subprocess.run(['node', '-e', script], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr or result.stdout
