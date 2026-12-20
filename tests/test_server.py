# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

import asyncio
import contextlib
import importlib
import os
import pytest
import re
import signal
import socket
import sqlite3
import stat
import subprocess
import time
import pref_pb2
from contextlib import AsyncExitStack
from pathlib import Path
from conftest import PASSWORD, free_port, make_database, open_client, recv_until, send_join, send_message, wait_for_port
from conftest import client_ssl_context, wait_for_server
from websockets import connect


@pytest.mark.asyncio
@pytest.mark.timeout(20)
async def test_server(server_proc):
    port = server_proc
    ws0, ws1, ws2 = await asyncio.gather(
        open_client(port, 'Player0'),
        open_client(port, 'Player1'),
        open_client(port, 'Player2'),
    )

    try:
        # Each player should receive its LoginResponse
        jr0 = await recv_until(ws0, lambda m: m.method == 'LoginResponse', timeout=5)
        jr1 = await recv_until(ws1, lambda m: m.method == 'LoginResponse', timeout=5)
        jr2 = await recv_until(ws2, lambda m: m.method == 'LoginResponse', timeout=5)

        assert jr0.method == 'LoginResponse'
        assert jr1.method == 'LoginResponse'
        assert jr2.method == 'LoginResponse'

        # Everyone starts solo, at a table of their own
        ids = []
        for jr in (jr0, jr1, jr2):
            response = pref_pb2.LoginResponse.FromString(jr.payload)
            assert response.error == ''
            assert [p.player_id for p in response.players] == [response.player_id]
            ids.append(response.player_id)

        # The players look for a match, one after another: they get to the table of the first one
        async def find_match(ws, player_id):
            request = pref_pb2.FindMatch()
            request.player_id = player_id
            await send_message(ws, 'FindMatch', request)
            state = await recv_until(ws, lambda m: m.method == 'PartyState', timeout=5)
            return pref_pb2.PartyState.FromString(state.payload)

        for n, (ws, player_id) in enumerate(zip((ws0, ws1, ws2), ids), start=1):
            state = await find_match(ws, player_id)
            assert state.error == ''
            assert state.kind == pref_pb2.PartyKind.MATCH
            assert {p.player_id for p in state.players} == set(ids[:n])

        # Earlier players see PlayerJoined for the ones matched with them later
        pj01 = await recv_until(ws0, lambda m: m.method == 'PlayerJoined', timeout=5)
        pj02 = await recv_until(ws0, lambda m: m.method == 'PlayerJoined', timeout=5)
        pj03 = await recv_until(ws1, lambda m: m.method == 'PlayerJoined', timeout=5)
        assert pj01.method == 'PlayerJoined'
        assert pj02.method == 'PlayerJoined'
        assert pj03.method == 'PlayerJoined'

        # The server asks the three whether they are ready, and they are
        for ws, player_id in zip((ws0, ws1, ws2), ids):
            asked = await recv_until(ws, lambda m: m.method == 'ReadyCheck', timeout=5)
            check = pref_pb2.ReadyCheck.FromString(asked.payload)
            assert check.player_id == ''
            assert check.state == pref_pb2.ReadyCheckState.REQUESTED
        for ws, player_id in zip((ws0, ws1, ws2), ids):
            check = pref_pb2.ReadyCheck()
            check.player_id = player_id
            check.state = pref_pb2.ReadyCheckState.ACCEPTED
            await send_message(ws, 'ReadyCheck', check)

        # Everyone should eventually get DealCards
        dc0 = await recv_until(ws0, lambda m: m.method == 'DealCards', timeout=5)
        dc1 = await recv_until(ws1, lambda m: m.method == 'DealCards', timeout=5)
        dc2 = await recv_until(ws2, lambda m: m.method == 'DealCards', timeout=5)
        assert dc0.method == dc1.method == dc2.method == 'DealCards'

        # And PlayerTurn announcing the first bidder
        pt0 = await recv_until(ws0, lambda m: m.method == 'PlayerTurn', timeout=5)
        pt1 = await recv_until(ws1, lambda m: m.method == 'PlayerTurn', timeout=5)
        pt2 = await recv_until(ws2, lambda m: m.method == 'PlayerTurn', timeout=5)
        assert pt0.method == pt1.method == pt2.method == 'PlayerTurn'

        async def pause_state(ws, predicate):
            message = await recv_until(
                ws, lambda m: m.method == 'GamePauseState'
                and predicate(pref_pb2.GamePauseState.FromString(m.payload)))
            return pref_pb2.GamePauseState.FromString(message.payload)

        await send_message(ws0, 'GamePauseRequest', pref_pb2.GamePauseRequest(pause=True))
        paused = await asyncio.gather(*(
            pause_state(ws, lambda s: s.pause_id != 0) for ws in (ws0, ws1, ws2)))
        assert {state.pause_id for state in paused} == {paused[0].pause_id}
        assert {state.paused_by for state in paused} == {ids[0]}
        assert [state.pauses_left for state in paused] == [2, 3, 3]
        assert paused[0].resume_after_ms == 0
        assert all(0 < state.resume_after_ms <= 30_000 for state in paused[1:])
        assert all(0 < state.lockout_left_ms <= 30_000 for state in paused)

        async def expect_connection(ws, disconnected):
            message = await recv_until(ws, lambda m: m.method in ('PlayerConnectionChanged', 'PlayerLeft'))
            assert message.method == 'PlayerConnectionChanged'
            change = pref_pb2.PlayerConnectionChanged.FromString(message.payload)
            assert (change.player_id, change.disconnected) == (ids[0], disconnected)
            assert change.HasField('reconnect_left_sec') == disconnected
            if disconnected:
                assert change.reconnect_left_sec > 0

        await ws0.close()
        await asyncio.gather(expect_connection(ws1, True), expect_connection(ws2, True))

        # A fresh snapshot also shows the reserved but disconnected seat. Taking over an
        # active connection doesn't mark that player disconnected on the other clients.
        ws1 = await open_client(port, 'Player1')
        snapshot = await recv_until(ws1, lambda m: m.method == 'LoginResponse')
        response = pref_pb2.LoginResponse.FromString(snapshot.payload)
        assert response.stage == pref_pb2.GameStage.BIDDING
        assert {p.player_id: p.disconnected for p in response.players} == dict(zip(ids, (True, False, False)))
        for player in response.players:
            assert player.HasField('reconnect_left_sec') == (player.player_id == ids[0])
            if player.player_id == ids[0]:
                assert player.reconnect_left_sec > 0
        await recv_until(ws1, lambda m: m.method == 'DealCards')

        ws0 = await connect(f'ws://127.0.0.1:{port}')
        token = pref_pb2.LoginResponse.FromString(jr0.payload).auth_token
        await send_message(ws0, 'AuthRequest', pref_pb2.AuthRequest(player_id=ids[0], auth_token=token))
        snapshot = await recv_until(ws0, lambda m: m.method == 'AuthResponse')
        response = pref_pb2.AuthResponse.FromString(snapshot.payload)
        assert response.stage == pref_pb2.GameStage.BIDDING
        assert not any(p.disconnected for p in response.players)
        assert not any(p.HasField('reconnect_left_sec') for p in response.players)
        await asyncio.gather(expect_connection(ws1, False), expect_connection(ws2, False))
        replay = {}
        while len(replay) < 2:
            message = await recv_until(ws0, lambda m: m.method in ('DealCards', 'GamePauseState'))
            replay[message.method] = message.payload
        assert set(pref_pb2.DealCards.FromString(replay['DealCards']).cards) == set(
            pref_pb2.DealCards.FromString(dc0.payload).cards)
        replayed = pref_pb2.GamePauseState.FromString(replay['GamePauseState'])
        # the lockout went on meanwhile
        assert 0 < replayed.lockout_left_ms <= paused[0].lockout_left_ms
        replayed.lockout_left_ms = paused[0].lockout_left_ms
        assert replayed == paused[0]

        await send_message(ws0, 'GamePauseRequest', pref_pb2.GamePauseRequest(pause_id=paused[0].pause_id))
        resumed = await asyncio.gather(*(
            pause_state(ws, lambda s: s.pause_id == 0) for ws in (ws0, ws1, ws2)))
        assert [state.pauses_left for state in resumed] == [2, 3, 3]

    finally:
        await asyncio.gather(
            ws0.close(code=1000),
            ws1.close(code=1000),
            ws2.close(code=1000),
            return_exceptions=True)


@pytest.mark.asyncio
@pytest.mark.timeout(20)
async def test_friend_connection_status(server_proc):
    port = server_proc
    async with connect(f'ws://127.0.0.1:{port}') as observer:
        await send_join(observer, 'Player0')
        login = await recv_until(observer, lambda m: m.method == 'LoginResponse')
        viewer_id = pref_pb2.LoginResponse.FromString(login.payload).player_id
        friend = await open_client(port, 'Player1')

        async def expect_status(status):
            await send_message(observer, 'FriendsRequest', pref_pb2.FriendsRequest(player_id=viewer_id))
            message = await recv_until(observer, lambda m: m.method == 'Friends')
            friends = pref_pb2.Friends.FromString(message.payload)
            entry = next(f for f in friends.friends if f.player_name == 'Player1')
            assert entry.status == status
            if status != pref_pb2.FriendStatus.OFFLINE:
                assert not entry.HasField('last_seen_ago_seconds')

        async def expect_refresh():
            await recv_until(observer, lambda m: m.method == 'FriendsRequest')

        try:
            await recv_until(friend, lambda m: m.method == 'LoginResponse')
            await expect_status(pref_pb2.FriendStatus.ONLINE)

            await friend.close()
            await expect_refresh()
            await expect_status(pref_pb2.FriendStatus.DISCONNECTED)

            friend = await open_client(port, 'Player1')
            login = await recv_until(friend, lambda m: m.method == 'LoginResponse')
            response = pref_pb2.LoginResponse.FromString(login.payload)
            await expect_refresh()
            await expect_status(pref_pb2.FriendStatus.ONLINE)

            await send_message(friend, 'Logout', pref_pb2.Logout(
                player_id=response.player_id, auth_token=response.auth_token))
            await expect_refresh()
            await expect_status(pref_pb2.FriendStatus.OFFLINE)
        finally:
            await friend.close()


@pytest.mark.asyncio
@pytest.mark.timeout(20)
@pytest.mark.parametrize('matchmaking,accepted_before_drop',
                         [(True, False), (True, True), (False, True)],
                         ids=['matchmaking-pending', 'matchmaking-accepted', 'friends-party'])
async def test_disconnect_during_ready_check(server_proc, matchmaking, accepted_before_drop):
    async def receive(ws, message_type):
        message = await recv_until(ws, lambda m: m.method == message_type.__name__)
        return message_type.FromString(message.payload)

    async with AsyncExitStack() as stack:
        async def login(name):
            ws = await stack.enter_async_context(connect(f'ws://127.0.0.1:{server_proc}'))
            await send_join(ws, name)
            return ws, await receive(ws, pref_pb2.LoginResponse)

        players = [await login(f'Player{i}') for i in range(3)]
        host, first = players[0]
        departing, second = players[1]
        observer, third = players[2]

        for ws, player in players:
            if matchmaking:
                await send_message(ws, 'FindMatch', pref_pb2.FindMatch(player_id=player.player_id))
            elif ws is not host:
                invite = pref_pb2.PartyInvite(from_player_id=first.player_id, to_player_id=player.player_id)
                await send_message(host, 'PartyInvite', invite)
                await receive(ws, pref_pb2.PartyInvite)
                reply = pref_pb2.PartyInviteReply(
                    from_player_id=first.player_id, to_player_id=player.player_id,
                    state=pref_pb2.PartyInviteState.INVITE_ACCEPTED)
                await send_message(ws, 'PartyInviteReply', reply)
            else:
                continue
            assert not (await receive(ws, pref_pb2.PartyState)).error

        if not matchmaking:
            await send_message(host, 'ReadyCheck', pref_pb2.ReadyCheck(
                player_id=first.player_id, state=pref_pb2.ReadyCheckState.REQUESTED))
        assert (await receive(observer, pref_pb2.ReadyCheck)).state == pref_pb2.ReadyCheckState.REQUESTED

        # Even a player who has already accepted must be removed from an unconfirmed match.
        if accepted_before_drop:
            await send_message(departing, 'ReadyCheck', pref_pb2.ReadyCheck(
                player_id=second.player_id, state=pref_pb2.ReadyCheckState.ACCEPTED))
            accepted = await receive(observer, pref_pb2.ReadyCheck)
            assert (accepted.player_id, accepted.state) == (second.player_id, pref_pb2.ReadyCheckState.ACCEPTED)
        await departing.close()

        departure = await recv_until(observer, lambda m: m.method in ('PlayerLeft', 'PlayerConnectionChanged'))
        if matchmaking:
            assert departure.method == 'PlayerLeft'
            assert pref_pb2.PlayerLeft.FromString(departure.payload).player_id == second.player_id
        else:
            assert departure.method == 'PlayerConnectionChanged'
            change = pref_pb2.PlayerConnectionChanged.FromString(departure.payload)
            assert (change.player_id, change.disconnected) == (second.player_id, True)

        reconnected, snapshot = await login('Player1')
        expected = {second.player_id} if matchmaking else {first.player_id, second.player_id, third.player_id}
        assert snapshot.kind == pref_pb2.PartyKind.PARTY
        assert {p.player_id for p in snapshot.players} == expected
        if matchmaking:
            await send_message(reconnected, 'FindMatch', pref_pb2.FindMatch(player_id=second.player_id))
            state = await receive(reconnected, pref_pb2.PartyState)
            assert {p.player_id for p in state.players} == {first.player_id, second.player_id, third.player_id}
            restarted = await receive(observer, pref_pb2.ReadyCheck)
            assert restarted.state == pref_pb2.ReadyCheckState.REQUESTED


async def sign_up(port, name, password):
    ws = await connect(f'ws://127.0.0.1:{port}')
    request = pref_pb2.SignUpRequest()
    request.player_name = name
    request.password = password
    await send_message(ws, 'SignUpRequest', request)
    return ws


@pytest.mark.asyncio
@pytest.mark.timeout(20)
async def test_sign_up(server_proc, tmp_path):
    port = server_proc
    password = 'secretsecret'
    is_answer = lambda m: m.method in ('LoginResponse', 'SignUpResponse')

    # A new user is logged in at once, solo
    ws = await sign_up(port, 'Max K', password)
    answer = await recv_until(ws, is_answer, timeout=5)
    assert answer.method == 'LoginResponse'
    signed_up = pref_pb2.LoginResponse.FromString(answer.payload)
    assert signed_up.error == ''
    assert signed_up.auth_token != ''
    assert [(p.player_id, p.player_name) for p in signed_up.players] == [(signed_up.player_id, 'Max K')]

    # What isn't allowed, and a name that is taken (in any case)
    errors = pref_pb2.SignUpError
    for name, bad_password, error in (
        ('Max K', password, errors.SIGN_UP_NAME_TAKEN),
        ('max k', password, errors.SIGN_UP_NAME_TAKEN),
        ('ab', password, errors.SIGN_UP_INVALID_NAME),
        ('1Max', password, errors.SIGN_UP_INVALID_NAME),
        ('Max  K', password, errors.SIGN_UP_INVALID_NAME),
        ('Max!', password, errors.SIGN_UP_INVALID_NAME),
        ('Maxim', 'short', errors.SIGN_UP_INVALID_PASSWORD),
        ('Maxim', 'x' * 33, errors.SIGN_UP_INVALID_PASSWORD),
    ):
        other = await sign_up(port, name, bad_password)
        answer = await recv_until(other, is_answer, timeout=5)
        assert answer.method == 'SignUpResponse', name
        assert pref_pb2.SignUpResponse.FromString(answer.payload).error == error, name
        await other.close()
    # Digits and separators, and a password of any characters
    other = await sign_up(port, 'Max_K.2', 'p@ss w0rd!')
    answer = await recv_until(other, is_answer, timeout=5)
    assert pref_pb2.LoginResponse.FromString(answer.payload).player_id not in ('', signed_up.player_id)
    await other.close()

    # The user logs in with the password, as any other
    again = await connect(f'ws://127.0.0.1:{port}')
    request = pref_pb2.LoginRequest()
    request.player_name = 'Max K'
    request.password = password
    await send_message(again, 'LoginRequest', request)
    answer = await recv_until(again, is_answer, timeout=5)
    logged_in = pref_pb2.LoginResponse.FromString(answer.payload)
    assert logged_in.error == ''
    assert logged_in.player_id == signed_up.player_id
    await again.close()
    await ws.close()

    # And is in the database: the server writes it in the background
    deadline = asyncio.get_event_loop().time() + 10
    while True:
        db = sqlite3.connect(f'file:{tmp_path / "game.db"}?mode=ro', uri=True)
        rows = db.execute('SELECT player_id, player_name FROM users ORDER BY id').fetchall()
        db.close()
        if len(rows) == 5:
            break
        assert asyncio.get_event_loop().time() < deadline, rows
        await asyncio.sleep(0.2)
    assert [name for _, name in rows] == ['Player0', 'Player1', 'Player2', 'Max K', 'Max_K.2']
    assert rows[3][0] == signed_up.player_id


@pytest.mark.asyncio
@pytest.mark.timeout(20)
async def test_terms_of_use(server_proc, tmp_path):
    """A user made with pref-cli is logged in only once they accept the terms of use, and is asked once."""
    port = server_proc
    is_answer = lambda m: m.method == 'LoginResponse'

    async def log_in(accept_terms):
        ws = await connect(f'ws://127.0.0.1:{port}')
        request = pref_pb2.LoginRequest()
        request.player_name = 'Player0'
        request.password = PASSWORD
        request.accept_terms = accept_terms
        await send_message(ws, 'LoginRequest', request)
        answer = pref_pb2.LoginResponse.FromString((await recv_until(ws, is_answer, timeout=5)).payload)
        return ws, answer

    def accepted():
        db = sqlite3.connect(f'file:{tmp_path / "game.db"}?mode=ro', uri=True)
        try:
            return db.execute("SELECT terms_accepted FROM users WHERE player_name = 'Player0'").fetchone()[0] == 1
        finally:
            db.close()

    # not accepted: asked to, and not logged in
    ws, answer = await log_in(accept_terms=False)
    assert answer.terms_required
    assert answer.error != '' and answer.auth_token == '' and not answer.players
    await ws.close()
    assert not accepted()

    # accepted: logged in, and written to the database in the background
    ws, answer = await log_in(accept_terms=True)
    assert answer.error == '' and not answer.terms_required and answer.auth_token != ''
    await ws.close()
    deadline = asyncio.get_event_loop().time() + 10
    while not accepted():
        assert asyncio.get_event_loop().time() < deadline
        await asyncio.sleep(0.2)

    # and not asked again
    ws, answer = await log_in(accept_terms=False)
    assert answer.error == '' and not answer.terms_required
    await ws.close()


def test_cli_player_id_prefix(cli_path, tmp_path):
    """pref-cli takes a unique prefix of a player ID, as git takes a short hash."""
    db = tmp_path / 'game.db'

    def run(*args, check=True):
        return subprocess.run([str(cli_path), str(db), *args], check=check, capture_output=True, text=True)

    for name in ('Alice', 'Bob', 'Carol'):
        run('add', '--user', name, PASSWORD)
    # IDs of our own choice, so that two of them share a prefix
    alice, bob, carol = ('ea2e9ef0-27aa-47d1-94ca-a7914952d1b5', 'ea2e1234-0000-4000-8000-000000000000',
                         '0b5c7d1e-1111-4111-8111-111111111111')
    with sqlite3.connect(db) as conn:
        for rowid, player_id in enumerate((alice, bob, carol), start=1):
            conn.execute('UPDATE users SET player_id = ? WHERE id = ?', (player_id, rowid))
    conn.close()

    # A unique prefix, in any case, and a full ID
    assert f'ID:       {alice}' in run('show', '--user', 'ea2e9ef0').stdout
    assert f'ID:       {alice}' in run('show', '--user', 'EA2E9').stdout
    assert f'ID:       {carol}' in run('show', '--user', carol).stdout
    # Both IDs of a command are resolved
    run('add', '--friend', 'ea2e9', '0b5c')
    assert run('show', '--friends', carol).stdout.count(alice) == 1

    # An ambiguous prefix lists the candidates; no match and a short prefix are errors
    ambiguous = run('show', '--user', 'ea2e', check=False)
    assert ambiguous.returncode != 0
    assert 'ambiguous' in ambiguous.stdout and alice in ambiguous.stdout and bob in ambiguous.stdout
    for missing in ('ffff', '0b5'):
        result = run('remove', '--user', missing, check=False)
        assert result.returncode != 0 and 'not found' in result.stdout
    # Nothing was removed
    users = run('show', '--users').stdout
    assert all(player_id in users for player_id in (alice, bob, carol))


@pytest.mark.asyncio
@pytest.mark.timeout(20)
async def test_four_player_party_deal(server_proc):
    port = server_proc
    async with AsyncExitStack() as stack:
        clients = []
        for i in range(4):
            ws = await stack.enter_async_context(connect(f'ws://127.0.0.1:{port}'))
            name = f'FourP{i}'
            # Sign up fresh users so all 4 can join a party
            await send_message(ws, 'SignUpRequest', pref_pb2.SignUpRequest(
                player_name=name, password=PASSWORD))
            login = pref_pb2.LoginResponse.FromString(
                (await recv_until(ws, lambda m: m.method == 'LoginResponse')).payload)
            assert login.error == ''
            clients.append((ws, login.player_id, name))

        host_ws, host_id, _ = clients[0]
        await send_message(host_ws, 'FriendsRequest', pref_pb2.FriendsRequest(player_id=host_id))
        await recv_until(host_ws, lambda m: m.method == 'Friends')
        for ws, pid, _ in clients[1:]:
            await send_message(host_ws, 'FriendRequest', pref_pb2.FriendRequest(
                player_id=host_id, to_player_id=pid))
            await recv_until(host_ws, lambda m: m.method == 'FriendRequestResponse')
            await send_message(ws, 'FriendRequestReply', pref_pb2.FriendRequestReply(
                player_id=pid, from_player_id=host_id, accept=True))
            await recv_until(host_ws, lambda m: m.method == 'FriendsRequest')
            await send_message(host_ws, 'PartyInvite', pref_pb2.PartyInvite(
                from_player_id=host_id, to_player_id=pid))
            await recv_until(ws, lambda m: m.method == 'PartyInvite')
            await send_message(ws, 'PartyInviteReply', pref_pb2.PartyInviteReply(
                from_player_id=host_id, to_player_id=pid,
                state=pref_pb2.PartyInviteState.INVITE_ACCEPTED))
            assert not pref_pb2.PartyState.FromString(
                (await recv_until(ws, lambda m: m.method == 'PartyState')).payload).error
            await recv_until(host_ws, lambda m: m.method == 'PlayerJoined'
                             and pref_pb2.PlayerJoined.FromString(m.payload).player_id == pid)

        await send_message(host_ws, 'ReadyCheck', pref_pb2.ReadyCheck(
            player_id=host_id, state=pref_pb2.ReadyCheckState.REQUESTED,
            roster_player_id=sorted(pid for _, pid, _ in clients)))
        round_id = None
        for ws, pid, _ in clients:
            check = pref_pb2.ReadyCheck.FromString(
                (await recv_until(ws, lambda m: m.method == 'ReadyCheck')).payload)
            assert check.state == pref_pb2.ReadyCheckState.REQUESTED
            assert check.player_id == host_id and check.round_id != 0
            if round_id is None:
                round_id = check.round_id
            assert check.round_id == round_id
            if pid != host_id:
                await send_message(ws, 'ReadyCheck', pref_pb2.ReadyCheck(
                    player_id=pid, state=pref_pb2.ReadyCheckState.ACCEPTED, round_id=round_id))

        dealt = {}
        for ws, pid, _ in clients:
            dc = pref_pb2.DealCards.FromString(
                (await recv_until(ws, lambda m: m.method == 'DealCards', timeout=5)).payload)
            assert dc.player_id == pid
            dealt[pid] = list(dc.cards)
        assert sorted(len(c) for c in dealt.values()) == [0, 10, 10, 10]
        cards = [card for hand in dealt.values() for card in hand]
        assert len(set(cards)) == 30


@pytest.mark.asyncio
async def test_server_build_and_reload(server_proc):
    port = server_proc
    ws_login = await open_client(port, 'Player0')
    try:
        login_msg = await recv_until(ws_login, lambda m: m.method == 'LoginResponse', timeout=5)
        login = pref_pb2.LoginResponse.FromString(login_msg.payload)
        assert login.server_build
        player_id = login.player_id
        token = login.auth_token
    finally:
        await ws_login.close(code=1000)

    ws_outdated = await connect(f'ws://127.0.0.1:{port}')
    try:
        req = pref_pb2.AuthRequest(
            player_id=player_id,
            auth_token=token,
            client=pref_pb2.ClientInfo(kind=pref_pb2.ClientKind.CLIENT_WEB, build='different-build'),
        )
        await send_message(ws_outdated, 'AuthRequest', req)
        auth_msg = await recv_until(ws_outdated, lambda m: m.method == 'AuthResponse', timeout=5)
        auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
        assert auth.reload is True
        assert auth.server_build == login.server_build
    finally:
        await ws_outdated.close(code=1000)

    ws_reloaded = await connect(f'ws://127.0.0.1:{port}')
    try:
        req = pref_pb2.AuthRequest(
            player_id=player_id,
            auth_token=token,
            client=pref_pb2.ClientInfo(
                kind=pref_pb2.ClientKind.CLIENT_WEB,
                build='different-build',
                reloaded_for=login.server_build,
            ),
        )
        await send_message(ws_reloaded, 'AuthRequest', req)
        auth_msg = await recv_until(ws_reloaded, lambda m: m.method == 'AuthResponse', timeout=5)
        auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
        assert auth.reload is False
        assert auth.server_build == login.server_build
    finally:
        await ws_reloaded.close(code=1000)


def _start_server(server_path, db_path, port, *options):
    return subprocess.Popen(
        [str(server_path), '127.0.0.1', str(port), str(db_path), *options],
        env={**os.environ},
    )


def test_start_is_written_without_other_changes(server_path, cli_path, tmp_path):
    """Prefnotify tells the start of the server when it is in the data: it is there soon, though nobody comes"""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['alice'])
    port = free_port()
    proc = _start_server(server_path, db_path, port)
    try:
        wait_for_server('127.0.0.1', port)
        starts = 0
        deadline = time.monotonic() + 10
        while not starts and time.monotonic() < deadline:
            time.sleep(0.1)
            with contextlib.closing(sqlite3.connect(f'file:{db_path}?mode=ro', uri=True)) as db:
                starts = db.execute("SELECT count(*) FROM events WHERE kind = 'server-start'").fetchone()[0]
        assert starts == 1
    finally:
        _stop_server(proc)


def _live_state_row_count(db_path):
    with sqlite3.connect(str(db_path)) as conn:
        return conn.execute('SELECT count(*) FROM live_state').fetchone()[0]


def _live_state_row(db_path):
    """The saved tables as they are in the data: None when there are none."""
    with sqlite3.connect(str(db_path)) as conn:
        row = conn.execute('SELECT data FROM live_state').fetchone()
        return row[0] if row else None


async def _start_three_player_party_game(port, ssl=None):
    ws0, ws1, ws2 = await asyncio.gather(
        open_client(port, 'Player0', ssl),
        open_client(port, 'Player1', ssl),
        open_client(port, 'Player2', ssl),
    )
    logins = []
    for ws in (ws0, ws1, ws2):
        msg = await recv_until(ws, lambda m: m.method == 'LoginResponse', timeout=5)
        login = pref_pb2.LoginResponse.FromString(msg.payload)
        assert login.error == ''
        logins.append(login)
    ids = [login.player_id for login in logins]
    tokens = [login.auth_token for login in logins]

    # Player0 invites Player1 and Player2
    for target_id, target_ws in zip(ids[1:], (ws1, ws2)):
        inv = pref_pb2.PartyInvite(from_player_id=ids[0], to_player_id=target_id, kind=pref_pb2.PartyInviteKind.INVITE)
        await send_message(ws0, 'PartyInvite', inv)
        await recv_until(target_ws, lambda m: m.method == 'PartyInvite', timeout=5)
        reply = pref_pb2.PartyInviteReply(
            from_player_id=ids[0], to_player_id=target_id, state=pref_pb2.PartyInviteState.INVITE_ACCEPTED
        )
        await send_message(target_ws, 'PartyInviteReply', reply)
        await recv_until(target_ws, lambda m: m.method == 'PartyState', timeout=5)

    # Ready check
    await send_message(
        ws0, 'ReadyCheck', pref_pb2.ReadyCheck(player_id=ids[0], state=pref_pb2.ReadyCheckState.REQUESTED)
    )
    for ws, pid in zip((ws1, ws2), ids[1:]):
        await recv_until(ws, lambda m: m.method == 'ReadyCheck', timeout=5)
        await send_message(
            ws, 'ReadyCheck', pref_pb2.ReadyCheck(player_id=pid, state=pref_pb2.ReadyCheckState.ACCEPTED)
        )

    hands = []
    for ws in (ws0, ws1, ws2):
        dc_msg = await recv_until(ws, lambda m: m.method == 'DealCards', timeout=5)
        hands.append(set(pref_pb2.DealCards.FromString(dc_msg.payload).cards))
    pt_msg = await recv_until(ws0, lambda m: m.method == 'PlayerTurn', timeout=5)
    first_turn = pref_pb2.PlayerTurn.FromString(pt_msg.payload).player_id
    return (ws0, ws1, ws2), ids, tokens, hands, first_turn


@pytest.mark.asyncio
@pytest.mark.timeout(30)
async def test_live_state_survives_sigint_restart(server_path, cli_path, tmp_path):
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, first_turn = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        # Send SIGINT while game is active (players keep their seats for reconnect timeout)
        proc1.send_signal(signal.SIGINT)
        assert proc1.wait(timeout=15) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)

    assert _live_state_row_count(db_path) == 1

    port2 = free_port()
    proc2 = _start_server(server_path, db_path, port2)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port2, timeout=10.0)
        assert _live_state_row_count(db_path) == 0
        # a snapshot that is restored as a whole isn't kept, nor is the copy that was there while it was restored
        assert not (tmp_path / 'game.db.live-state-not-restored').exists()
        assert not (tmp_path / 'game.db.live-state-restoring').exists()

        for pid, token, expected_hand in zip(ids, tokens, hands):
            ws = await connect(f'ws://127.0.0.1:{port2}')
            ws_list.append(ws)
            await send_message(ws, 'AuthRequest', pref_pb2.AuthRequest(player_id=pid, auth_token=token))
            auth_msg = await recv_until(ws, lambda m: m.method == 'AuthResponse', timeout=5)
            auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
            assert auth.error == ''
            assert auth.stage == pref_pb2.GameStage.BIDDING
            dc_msg = await recv_until(ws, lambda m: m.method == 'DealCards', timeout=5)
            assert set(pref_pb2.DealCards.FromString(dc_msg.payload).cards) == expected_hand

        # Game plays on cleanly after restart
        acting_idx = ids.index(first_turn)
        await send_message(ws_list[acting_idx], 'Bidding', pref_pb2.Bidding(player_id=first_turn, bid='Pass'))
        other_idx = (acting_idx + 1) % 3
        bid_msg = await recv_until(ws_list[other_idx], lambda m: m.method == 'Bidding', timeout=5)
        bid = pref_pb2.Bidding.FromString(bid_msg.payload)
        assert bid.player_id == first_turn
        assert bid.bid == 'Pass'
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        proc2.send_signal(signal.SIGINT)
        try:
            proc2.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc2.kill()
            proc2.wait(timeout=5)


@pytest.mark.asyncio
@pytest.mark.timeout(30)
async def test_live_state_deleted_on_start_not_restored_twice(server_path, cli_path, tmp_path):
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, _, _ = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        proc1.send_signal(signal.SIGINT)
        assert proc1.wait(timeout=15) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)

    assert _live_state_row_count(db_path) == 1

    # Start server #2 (deletes and flushes snapshot on startup) and SIGKILL it once it answers a handshake: it accepts
    # only after the start, so the row is certainly deleted by then
    port2 = free_port()
    proc2 = _start_server(server_path, db_path, port2)
    wait_for_server('127.0.0.1', port2, timeout=10.0)
    proc2.kill()
    proc2.wait(timeout=5)
    assert _live_state_row_count(db_path) == 0

    # Start server #3: nothing restored twice; player lands solo in lobby
    port3 = free_port()
    proc3 = _start_server(server_path, db_path, port3)
    ws = None
    try:
        wait_for_server('127.0.0.1', port3, timeout=10.0)
        ws = await connect(f'ws://127.0.0.1:{port3}')
        await send_message(ws, 'AuthRequest', pref_pb2.AuthRequest(player_id=ids[0], auth_token=tokens[0]))
        auth_msg = await recv_until(ws, lambda m: m.method == 'AuthResponse', timeout=5)
        auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
        assert auth.error == ''
        assert auth.stage == pref_pb2.GameStage.UNKNOWN
        assert len(auth.players) == 1
    finally:
        if ws is not None:
            await ws.close(code=1000)
        proc3.send_signal(signal.SIGINT)
        try:
            proc3.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc3.kill()
            proc3.wait(timeout=5)


@pytest.mark.asyncio
@pytest.mark.timeout(30)
async def test_live_state_survives_sigint_then_sigterm_with_open_sockets(server_path, cli_path, tmp_path):
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    sockets = []
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, first_turn = await _start_three_player_party_game(port1)
        # Reproduce run.sh Ctrl+C: keep WebSockets open, send SIGINT, then immediately SIGTERM.
        proc1.send_signal(signal.SIGINT)
        await asyncio.sleep(0.005)
        proc1.send_signal(signal.SIGTERM)
        assert proc1.wait(timeout=15) == 0
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)

    assert _live_state_row_count(db_path) == 1

    port2 = free_port()
    proc2 = _start_server(server_path, db_path, port2)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port2, timeout=10.0)
        assert _live_state_row_count(db_path) == 0

        for pid, token, expected_hand in zip(ids, tokens, hands):
            ws = await connect(f'ws://127.0.0.1:{port2}')
            ws_list.append(ws)
            await send_message(ws, 'AuthRequest', pref_pb2.AuthRequest(player_id=pid, auth_token=token))
            auth_msg = await recv_until(ws, lambda m: m.method == 'AuthResponse', timeout=5)
            auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
            assert auth.error == ''
            assert auth.stage == pref_pb2.GameStage.BIDDING
            dc_msg = await recv_until(ws, lambda m: m.method == 'DealCards', timeout=5)
            assert set(pref_pb2.DealCards.FromString(dc_msg.payload).cards) == expected_hand

        acting_idx = ids.index(first_turn)
        await send_message(ws_list[acting_idx], 'Bidding', pref_pb2.Bidding(player_id=first_turn, bid='Pass'))
        other_idx = (acting_idx + 1) % 3
        bid_msg = await recv_until(ws_list[other_idx], lambda m: m.method == 'Bidding', timeout=5)
        bid = pref_pb2.Bidding.FromString(bid_msg.payload)
        assert bid.player_id == first_turn
        assert bid.bid == 'Pass'
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        proc2.send_signal(signal.SIGINT)
        try:
            proc2.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc2.kill()
            proc2.wait(timeout=5)


@pytest.mark.asyncio
@pytest.mark.timeout(60)
async def test_live_state_survives_a_stop_before_anyone_returns(server_path, cli_path, tmp_path):
    """Two restarts in a row (two deployments, a service restarted while it starts) must not lose the games: a server
    stopped before any player is back saves the restored tables again. The stop signal is sent as soon as the port is
    bound, so it may come while the server still starts, and then it must be honoured, not lost."""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, first_turn = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1

    port2 = free_port()
    proc2 = _start_server(server_path, db_path, port2)
    try:
        wait_for_port('127.0.0.1', port2, timeout=10.0)  # the port is bound and no more: the server is starting
        proc2.send_signal(signal.SIGTERM)
        # -SIGTERM: the signal came in the few instructions between binding the port and handling signals, and killed
        # a server that had changed nothing yet
        assert proc2.wait(timeout=15) in (0, -signal.SIGTERM)
    finally:
        if proc2.poll() is None:
            proc2.kill()
            proc2.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1

    port3 = free_port()
    proc3 = _start_server(server_path, db_path, port3)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port3, timeout=10.0)
        assert _live_state_row_count(db_path) == 0
        ws_list = await _return_to_game(port3, ids, tokens, hands)
        await _pass_and_see_it(ws_list, ids, first_turn)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc3.poll() is None:
            assert _stop_server(proc3) == 0


@pytest.mark.asyncio
@pytest.mark.timeout(90)
async def test_live_state_survives_a_stop_while_the_tables_are_restored(server_path, cli_path, tmp_path):
    """A stop signal that comes while the server takes the saved tables out of the data is kept: the server restores
    the tables first, then stops as it does at any signal and saves them again. The server is held at that moment
    here (another process has the database for writing, for less long than the server waits for it), and is there
    once the copy of the snapshot is next to the data."""
    db_path = tmp_path / 'game.db'
    restoring_path = tmp_path / 'game.db.live-state-restoring'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, first_turn = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1
    with sqlite3.connect(str(db_path)) as conn:
        saved = conn.execute('SELECT data FROM live_state').fetchone()[0]

    log_path = tmp_path / 'server2.log'
    with open(log_path, 'w') as log:
        holder = sqlite3.connect(str(db_path), isolation_level=None)
        holder.execute('BEGIN IMMEDIATE')
        proc2 = subprocess.Popen(
            [str(server_path), '127.0.0.1', str(free_port()), str(db_path)], stdout=log, stderr=subprocess.STDOUT
        )
        try:
            try:
                deadline = time.time() + 10.0
                while not (restoring_path.exists() and restoring_path.read_bytes() == saved):
                    assert proc2.poll() is None
                    assert time.time() < deadline
                    time.sleep(0.02)
                proc2.send_signal(signal.SIGTERM)
                time.sleep(0.3)
                # the signal neither ended the server nor made it give up the database
                assert proc2.poll() is None
            finally:
                holder.execute('ROLLBACK')
                holder.close()
            assert proc2.wait(timeout=20) == 0
        finally:
            if proc2.poll() is None:
                proc2.kill()
                proc2.wait(timeout=5)
    told = log_path.read_text(errors='replace')
    assert 'restored tables: 1, games: 1, dropped: 0' in told
    assert 'signal: SIGTERM' in told
    assert [line for line in told.splitlines() if '[error]' in line] == []
    assert _live_state_row_count(db_path) == 1
    assert not restoring_path.exists()
    assert not (tmp_path / 'game.db.live-state-not-restored').exists()

    port3 = free_port()
    proc3 = _start_server(server_path, db_path, port3)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port3, timeout=10.0)
        assert _live_state_row_count(db_path) == 0
        ws_list = await _return_to_game(port3, ids, tokens, hands)
        await _pass_and_see_it(ws_list, ids, first_turn)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc3.poll() is None:
            assert _stop_server(proc3) == 0


async def _pass_and_see_it(ws_list, ids, first_turn):
    """The game plays on: the player whose turn it was passes, and another player sees that bid."""
    acting_idx = ids.index(first_turn)
    await send_message(ws_list[acting_idx], 'Bidding', pref_pb2.Bidding(player_id=first_turn, bid='Pass'))
    other_idx = (acting_idx + 1) % 3
    bid_msg = await recv_until(ws_list[other_idx], lambda m: m.method == 'Bidding', timeout=5)
    bid = pref_pb2.Bidding.FromString(bid_msg.payload)
    assert bid.player_id == first_turn
    assert bid.bid == 'Pass'


async def _return_to_game(port, ids, tokens, hands, ssl=None):
    """Every player of the restored game comes back and has the cards they held."""
    ws_list = []
    for pid, token, expected_hand in zip(ids, tokens, hands):
        ws = await connect(f'{"ws" if ssl is None else "wss"}://127.0.0.1:{port}', ssl=ssl)
        ws_list.append(ws)
        await send_message(ws, 'AuthRequest', pref_pb2.AuthRequest(player_id=pid, auth_token=token))
        auth_msg = await recv_until(ws, lambda m: m.method == 'AuthResponse', timeout=5)
        auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
        assert auth.error == ''
        assert auth.stage == pref_pb2.GameStage.BIDDING
        dc_msg = await recv_until(ws, lambda m: m.method == 'DealCards', timeout=5)
        assert set(pref_pb2.DealCards.FromString(dc_msg.payload).cards) == expected_hand
    return ws_list


def _stop_server(proc):
    proc.send_signal(signal.SIGINT)
    try:
        return proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)
        raise


@pytest.mark.asyncio
@pytest.mark.timeout(60)
@pytest.mark.parametrize('taken', ['game', 'admin'])
async def test_live_state_kept_when_a_port_is_taken(server_path, cli_path, tmp_path, taken):
    """A server that can't listen stops with an error before it takes the saved tables out of the data: the next
    start, with the port free, restores them. (It used to delete them first and then abort.)"""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, _ = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1
    saved = _live_state_row(db_path)

    # Twice: a service that fails is started again, and finds the port taken again
    for _ in range(2):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as other:
            other.bind(('127.0.0.1', 0))
            other.listen(1)
            busy = other.getsockname()[1]
            if taken == 'game':
                proc2 = _start_server(server_path, db_path, busy)
            else:
                proc2 = _start_server(server_path, db_path, free_port(), f'--admin-port={busy}')
            try:
                # an error of the start (1), not an abort (-6) and not a start
                assert proc2.wait(timeout=15) == 1
            finally:
                if proc2.poll() is None:
                    proc2.kill()
                    proc2.wait(timeout=5)
        # As they were saved: not taken out, put into the tables and saved again by a server that then found that
        # it can't listen. (That leaves a row too, and every round of it takes the clocks and the waits anew.)
        assert _live_state_row(db_path) == saved

    port3 = free_port()
    proc3 = _start_server(server_path, db_path, port3)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port3, timeout=10.0)
        assert _live_state_row_count(db_path) == 0
        ws_list = await _return_to_game(port3, ids, tokens, hands)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc3.poll() is None:
            assert _stop_server(proc3) == 0


@pytest.mark.asyncio
@pytest.mark.timeout(90)
async def test_live_state_kept_when_the_data_cannot_be_written(server_path, cli_path, tmp_path):
    """The saved tables are taken out of the data before they are restored. A server that can't write that doesn't
    start (it used to start without the tables and delete them with its next write): a later start restores them."""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, _ = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1

    # another process holds the database for writing, for longer than the server waits for it
    log_path = tmp_path / 'server2.log'
    holder = sqlite3.connect(str(db_path), isolation_level=None)
    try:
        holder.execute('BEGIN IMMEDIATE')
        with open(log_path, 'w') as log:
            proc2 = subprocess.Popen(
                [str(server_path), '127.0.0.1', str(free_port()), str(db_path)], stdout=log, stderr=subprocess.STDOUT
            )
            try:
                assert proc2.wait(timeout=45) == 1
            finally:
                if proc2.poll() is None:
                    proc2.kill()
                    proc2.wait(timeout=5)
    finally:
        holder.execute('ROLLBACK')
        holder.close()
    assert 'the live-state snapshot is kept for the next start' in log_path.read_text(errors='replace')
    assert _live_state_row_count(db_path) == 1
    # the snapshot is where it was, in the data: the copy that was made of it for the restore is gone
    assert not (tmp_path / 'game.db.live-state-restoring').exists()
    assert not (tmp_path / 'game.db.live-state-not-restored').exists()

    port3 = free_port()
    proc3 = _start_server(server_path, db_path, port3)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port3, timeout=10.0)
        assert _live_state_row_count(db_path) == 0
        ws_list = await _return_to_game(port3, ids, tokens, hands)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc3.poll() is None:
            assert _stop_server(proc3) == 0


@pytest.mark.asyncio
@pytest.mark.timeout(120)
async def test_stop_fails_when_the_live_state_cannot_be_written(server_path, cli_path, tmp_path):
    """A stop that can't write the tables says so and exits with an error: it used to log that they were saved and
    exit with 0, so nothing told whoever stopped the server that the games were lost."""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port = free_port()
    log_path = tmp_path / 'server.log'
    sockets = []
    holder = None
    with open(log_path, 'w') as log:
        proc = subprocess.Popen(
            [str(server_path), '127.0.0.1', str(port), str(db_path)], stdout=log, stderr=subprocess.STDOUT
        )
        try:
            wait_for_server('127.0.0.1', port, timeout=10.0)
            sockets, _, _, _, _ = await _start_three_player_party_game(port)
            await asyncio.sleep(2.0)  # the start of the game is written by now, a second after it
            # another process holds the database for writing, for longer than the server waits for it
            holder = sqlite3.connect(str(db_path), isolation_level=None)
            holder.execute('BEGIN IMMEDIATE')
            proc.send_signal(signal.SIGINT)
            # the status of a server that has stopped without saving everything: not the one of a server that failed
            assert proc.wait(timeout=90) == 3
        finally:
            if holder is not None:
                holder.execute('ROLLBACK')
                holder.close()
            await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    text = log_path.read_text(errors='replace')
    assert 'saved live-state snapshot' not in text
    assert 'is not saved' in text
    assert _live_state_row_count(db_path) == 0


@pytest.mark.asyncio
@pytest.mark.timeout(60)
async def test_signals_until_the_server_is_gone_do_not_kill_it(server_path, cli_path, tmp_path):
    """After its tables are saved the server still has itself to take apart (its threads, the database). A signal
    that came then used to kill it: it ended as killed (-15) rather than stopped (0)."""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    sockets = []
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, _ = await _start_three_player_party_game(port1)
        proc1.send_signal(signal.SIGINT)
        deadline = time.monotonic() + 20
        while proc1.poll() is None and time.monotonic() < deadline:
            proc1.send_signal(signal.SIGTERM)
            await asyncio.sleep(0.001)
        assert proc1.wait(timeout=5) == 0
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1

    port2 = free_port()
    proc2 = _start_server(server_path, db_path, port2)
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port2, timeout=10.0)
        assert _live_state_row_count(db_path) == 0
        ws_list = await _return_to_game(port2, ids, tokens, hands)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc2.poll() is None:
            assert _stop_server(proc2) == 0


def _tls_options(cert, key, dh):
    return f'--cert={cert}', f'--key={key}', f'--dh={dh}'


@pytest.mark.asyncio
@pytest.mark.timeout(60)
async def test_live_state_survives_a_restart_over_tls(ssl_server_path, cli_path, tmp_path, tls_files):
    """The deployment runs the build with TLS: its players keep their game over a restart too."""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])
    context = client_ssl_context()

    port1 = free_port()
    proc1 = _start_server(ssl_server_path, db_path, port1, *_tls_options(*tls_files))
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0, ssl=context)
        sockets, ids, tokens, hands, first_turn = await _start_three_player_party_game(port1, context)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1

    port2 = free_port()
    proc2 = _start_server(ssl_server_path, db_path, port2, *_tls_options(*tls_files))
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port2, timeout=10.0, ssl=context)
        assert _live_state_row_count(db_path) == 0
        assert not (tmp_path / 'game.db.live-state-not-restored').exists()
        ws_list = await _return_to_game(port2, ids, tokens, hands, context)
        await _pass_and_see_it(ws_list, ids, first_turn)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc2.poll() is None:
            assert _stop_server(proc2) == 0


@pytest.mark.asyncio
@pytest.mark.timeout(60)
async def test_live_state_kept_when_the_certificate_cannot_be_read(ssl_server_path, cli_path, tmp_path, tls_files):
    """The certificate is read before the saved tables are taken out of the data, so a server that cannot start
    leaves them for the next start."""
    db_path = tmp_path / 'game.db'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])
    context = client_ssl_context()
    _, key, dh = tls_files
    bad_cert = tmp_path / 'bad-cert.pem'
    bad_cert.write_text('not a certificate\n')

    port1 = free_port()
    proc1 = _start_server(ssl_server_path, db_path, port1, *_tls_options(*tls_files))
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0, ssl=context)
        sockets, ids, tokens, hands, _ = await _start_three_player_party_game(port1, context)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1
    saved = _live_state_row(db_path)

    log_path = tmp_path / 'server2.log'
    with open(log_path, 'w') as log:
        proc2 = subprocess.Popen(
            [str(ssl_server_path), '127.0.0.1', str(free_port()), str(db_path), *_tls_options(bad_cert, key, dh)],
            stdout=log, stderr=subprocess.STDOUT
        )
        try:
            # an error of the start (1), not an abort (-6) and not a start
            assert proc2.wait(timeout=15) == 1
        finally:
            if proc2.poll() is None:
                proc2.kill()
                proc2.wait(timeout=5)
    assert 'use_certificate_chain_file' in log_path.read_text(errors='replace')  # that error, not another one
    # as they were saved: not restored and saved again by a server that then found that it can't read the certificate
    assert _live_state_row(db_path) == saved

    port3 = free_port()
    proc3 = _start_server(ssl_server_path, db_path, port3, *_tls_options(*tls_files))
    ws_list = []
    try:
        wait_for_server('127.0.0.1', port3, timeout=10.0, ssl=context)
        assert _live_state_row_count(db_path) == 0
        ws_list = await _return_to_game(port3, ids, tokens, hands, context)
    finally:
        await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
        if proc3.poll() is None:
            assert _stop_server(proc3) == 0


def _load_live_state_pb2():
    """The stubs of live_state.proto, next to those of pref.proto (`conftest._load_pref_pb2`), which it imports."""
    root = Path(__file__).resolve().parents[1]
    gen_dir = Path(__file__).with_name('_generated')
    subprocess.run(
        ['protoc', f'--python_out={gen_dir}', f'--proto_path={root / "proto"}',
         f'--proto_path={root / "common" / "deps" / "protobuf" / "src"}', str(root / 'proto' / 'live_state.proto')],
        check=True)
    return importlib.import_module('live_state_pb2')


def _change_live_state(db_path, change):
    """Changes the saved tables in the data of a stopped server; returns the row as it is afterwards."""
    with sqlite3.connect(str(db_path)) as conn:
        data = change(conn.execute('SELECT data FROM live_state').fetchone()[0])
        conn.execute('UPDATE live_state SET data = ?', (data,))
    return data


def _changed_live_state(change):
    def changed(data):
        state = _load_live_state_pb2().LiveState.FromString(data)
        change(state)
        return state.SerializeToString()
    return changed


def _older(state):
    state.saved_at -= 16 * 60


def _of_other_data(state):
    state.stop_event_id += 1


def _of_another_format(state):
    state.format += 1


def _rename_player(message, old, new):
    """Renames a player in every field of a message that names them, its maps and their keys included."""
    for field, value in message.ListFields():
        kind = field.message_type
        if kind is not None and kind.GetOptions().map_entry:
            has_messages = kind.fields_by_name['value'].message_type is not None
            if has_messages:
                for item in value.values():
                    _rename_player(item, old, new)
            if old in value:
                if has_messages:
                    value[new].CopyFrom(value[old])
                else:
                    value[new] = value[old]
                del value[old]
        elif field.is_repeated:
            for i, item in enumerate(value):
                if kind is not None:
                    _rename_player(item, old, new)
                elif item == old:
                    value[i] = new
        elif kind is not None:
            _rename_player(value, old, new)
        elif value == old:
            setattr(message, field.name, new)


def _with_a_player_who_is_no_user(state):
    # everywhere in the table: one that no longer agrees with itself is refused for that, before its users are looked up
    table = state.tables[0]
    _rename_player(table, table.players[0].id, 'nobody')


@pytest.mark.asyncio
@pytest.mark.timeout(60)
@pytest.mark.parametrize('change, told', [
    (lambda data: b'\xff' * len(data), 'unparseable'),
    (_changed_live_state(_of_another_format), 'unknown format'),
    (_changed_live_state(_of_other_data), 'the data was changed after the server stopped'),
    (_changed_live_state(_older), 'stale'),
    (_changed_live_state(_with_a_player_who_is_no_user),
     "the table of the snapshot isn't restored: user 'nobody' no longer exists"),
], ids=['unreadable', 'another format', 'other data', 'too old', 'a table'])
async def test_live_state_that_is_not_restored_is_told_and_kept(server_path, cli_path, tmp_path, change, told):
    """A start takes the saved tables out of the data and then may not restore them, or not all of them: the
    players are in the lobby, and their games are gone. The server says so as an error and keeps the snapshot in a
    file next to the data, for its owner only: it used to warn and keep nothing to tell why."""
    db_path = tmp_path / 'game.db'
    kept_path = tmp_path / 'game.db.live-state-not-restored'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, _, _ = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1
    assert not kept_path.exists()
    saved = _change_live_state(db_path, change)

    port2 = free_port()
    log_path = tmp_path / 'server2.log'
    ws = None
    with open(log_path, 'w') as log:
        proc2 = subprocess.Popen(
            [str(server_path), '127.0.0.1', str(port2), str(db_path)], stdout=log, stderr=subprocess.STDOUT
        )
        try:
            wait_for_server('127.0.0.1', port2, timeout=10.0)
            assert _live_state_row_count(db_path) == 0
            # nobody has the game anymore: the player is alone, in the lobby
            ws = await connect(f'ws://127.0.0.1:{port2}')
            await send_message(ws, 'AuthRequest', pref_pb2.AuthRequest(player_id=ids[1], auth_token=tokens[1]))
            auth_msg = await recv_until(ws, lambda m: m.method == 'AuthResponse', timeout=5)
            auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
            assert auth.error == ''
            assert auth.stage == pref_pb2.GameStage.UNKNOWN
            assert len(auth.players) == 1
        finally:
            if ws is not None:
                await ws.close(code=1000)
            if proc2.poll() is None:
                assert _stop_server(proc2) == 0
    errors = [line for line in log_path.read_text(errors='replace').splitlines() if '[error]' in line]
    assert any(told in line for line in errors), errors
    assert any(f'the live-state snapshot is kept in {kept_path}' in line for line in errors), errors
    assert kept_path.read_bytes() == saved
    assert stat.S_IMODE(kept_path.stat().st_mode) == 0o600


@pytest.mark.asyncio
@pytest.mark.timeout(60)
@pytest.mark.parametrize('left', ['restoring', 'before', 'stopped', 'part', 'empty', 'unreadable', 'no name'], ids=[
    'while it was restoring', 'before it took the snapshot', 'with the tables it had restored saved',
    'while it was making the copy', 'before it wrote the copy', 'with a copy that cannot be read',
    'and its copy cannot be given its name'])
async def test_live_state_copy_left_by_a_start_that_ended_early(server_path, cli_path, tmp_path, left):
    """A start takes the saved tables out of the data before they are back in its memory, and has a copy of them next
    to the data for that while. A start that is killed then leaves the copy and nothing in the data (made by hand
    here: the moment can't be hit from outside). The next start has no tables to restore: it says so as an error and
    keeps the copy, which is all that tells whose games are gone. A start that ended before it took the snapshot out
    of the data lost nothing: the copy is the snapshot that is in the data, the next start restores the tables, and
    no file stays. A start that stopped of an error while it was restoring saved the tables it had by then: the data
    has those, the copy has them all, and the next start restores the ones and keeps the other (it used to write its
    own copy over it). A start that ended while it was making the copy left a part of it, or nothing, and the snapshot
    in the data: nothing is lost, and nothing that was kept before goes for it (the part used to take its place, with
    an error for tables that weren't lost). A copy that can't be read is kept and told as that. A copy that is kept
    and can't be given the name it is kept by stays where it is: this start makes no copy then, and says so (it used
    to write its own over it, after the log had said that it was kept)."""
    if left == 'unreadable' and os.geteuid() == 0:
        pytest.skip('root reads every file')
    in_data = left != 'restoring'
    db_path = tmp_path / 'game.db'
    restoring_path = tmp_path / 'game.db.live-state-restoring'
    kept_path = tmp_path / 'game.db.live-state-not-restored'
    make_database(cli_path, db_path, ['Player0', 'Player1', 'Player2'])

    port1 = free_port()
    proc1 = _start_server(server_path, db_path, port1)
    try:
        wait_for_server('127.0.0.1', port1, timeout=10.0)
        sockets, ids, tokens, hands, _ = await _start_three_player_party_game(port1)
        await asyncio.gather(*(ws.close(code=1000) for ws in sockets), return_exceptions=True)
        assert _stop_server(proc1) == 0
    finally:
        if proc1.poll() is None:
            proc1.kill()
            proc1.wait(timeout=5)
    assert _live_state_row_count(db_path) == 1
    assert not restoring_path.exists()
    with sqlite3.connect(str(db_path)) as conn:
        saved = conn.execute('SELECT data FROM live_state').fetchone()[0]
        if not in_data:
            conn.execute('DELETE FROM live_state')
    assert len(saved) > 2
    left_copy = {'restoring': saved, 'before': saved, 'part': saved[:len(saved) // 2], 'empty': b''}.get(
        left, b'the tables of the start that stopped of an error')
    restoring_path.write_bytes(left_copy)
    restoring_path.chmod(0 if left == 'unreadable' else 0o600)
    if left in ('stopped', 'part', 'empty'):
        # one that was kept before goes for a copy that is kept (the log tells that too), and for no other
        kept_path.write_bytes(b'kept before')
        kept_path.chmod(0o600)
    if left == 'no name':
        kept_path.mkdir()

    port2 = free_port()
    log_path = tmp_path / 'server2.log'
    ws_list = []
    with open(log_path, 'w') as log:
        proc2 = subprocess.Popen(
            [str(server_path), '127.0.0.1', str(port2), str(db_path)], stdout=log, stderr=subprocess.STDOUT
        )
        try:
            wait_for_server('127.0.0.1', port2, timeout=10.0)
            assert _live_state_row_count(db_path) == 0
            assert restoring_path.exists() == (left == 'no name')
            if in_data:
                ws_list = await _return_to_game(port2, ids, tokens, hands)
            else:
                # nobody has the game anymore: the player is alone, in the lobby
                ws = await connect(f'ws://127.0.0.1:{port2}')
                ws_list.append(ws)
                await send_message(ws, 'AuthRequest', pref_pb2.AuthRequest(player_id=ids[1], auth_token=tokens[1]))
                auth_msg = await recv_until(ws, lambda m: m.method == 'AuthResponse', timeout=5)
                auth = pref_pb2.AuthResponse.FromString(auth_msg.payload)
                assert auth.error == ''
                assert auth.stage == pref_pb2.GameStage.UNKNOWN
                assert len(auth.players) == 1
        finally:
            await asyncio.gather(*(ws.close(code=1000) for ws in ws_list), return_exceptions=True)
            if proc2.poll() is None:
                assert _stop_server(proc2) == 0
    errors = [line for line in log_path.read_text(errors='replace').splitlines() if '[error]' in line]
    ended = 'a start before this one ended while it was restoring the tables: the live-state snapshot is kept in '
    if left == 'before':
        assert errors == []
        assert not kept_path.exists()
    elif left in ('part', 'empty'):
        assert errors == []
        assert kept_path.read_bytes() == b'kept before'
    elif left == 'no name':
        assert len(errors) == 2, errors
        assert errors[0].endswith(f"{ended}{restoring_path} ({kept_path} can't be its name: Is a directory)"), errors
        assert errors[1].endswith(
            f'no copy of the live-state snapshot is made: {restoring_path} has the one of a start before this one'
        ), errors
        assert restoring_path.read_bytes() == left_copy
        assert kept_path.is_dir() and list(kept_path.iterdir()) == []
    else:
        told = ended + str(kept_path)
        if left == 'unreadable':
            told = ("a start before this one left a copy that can't be read: the live-state snapshot is kept in "
                    f'{kept_path}')
            kept_path.chmod(0o600)
        replaced = ', in place of the one that was kept there before'
        assert len(errors) == 1, errors
        assert errors[0].endswith(told + (replaced if left == 'stopped' else '')), errors
        assert kept_path.read_bytes() == left_copy
        assert stat.S_IMODE(kept_path.stat().st_mode) == 0o600


@pytest.mark.parametrize('headers, warned', [
    ('Cache-Control: no-cache', None),
    ('cache-control: no-cache, must-revalidate', None),
    ('Cache-Control: no-store', None),
    ('Cache-Control: max-age=3600', "'max-age=3600'"),
    ('ETag: "1"', "'no Cache-Control'"),
])
def test_deploy_warns_of_a_site_that_lets_the_client_be_cached(project_dir, headers, warned):
    """A tab that reloads itself for a new release must get the new client. The site scripts/deploy.sh writes tells
    the browsers not to use what they have without asking; a site that it only keeps may not, and a deployment says
    so (and goes on)"""
    script = (
        'source "$1"; domain=example.org; curl_headers=$2; '
        'curl() { printf "%s\\r\\n" "HTTP/2 200" "$curl_headers" ""; }; '
        'check_client_caching; echo "warning: $cache_warning"'
    )
    run = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh'), headers],
        capture_output=True, text=True, check=True)
    if warned is None:
        assert run.stdout == 'warning: \n'
        assert run.stderr == ''
    else:
        assert run.stdout.startswith(f'warning: Warning: https://example.org/ is served with {warned}')
        assert "instead of 'Cache-Control: no-cache'" in run.stderr


@pytest.mark.parametrize('curl, why', [
    # curl fails, and says why on its last line
    ('echo "curl: (7) Failed to connect to example.org port 443" >&2; return 7', 'curl: (7) Failed to connect'),
    ('return 28', 'curl failed'),
    # the site answers, but not with the file
    ('printf "%s\\r\\n" "HTTP/2 404" "cache-control: no-cache" ""', 'it answered 404'),
    ('printf "%s\\r\\n" "HTTP/1.1 502 Bad Gateway" ""', 'it answered 502'),
    ('printf "%s\\r\\n" "nothing of HTTP" ""', 'it answered with no status'),
])
def test_deploy_tells_a_check_of_the_caching_that_failed(project_dir, curl, why):
    """A check of the site that fails says nothing about its caching: it used to be told as a site that sends no
    Cache-Control, with advice to change the nginx site. It is told as a check that could not be made, with the
    reason."""
    script = f'source "$1"; domain=example.org; curl() {{ {curl}; }}; check_client_caching; echo "warning: $cache_warning"'
    run = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh')],
        capture_output=True, text=True, check=True)
    assert run.stdout.startswith(
        'warning: Warning: it could not be checked whether https://example.org/ may be cached (' + why)
    assert 'is served with' not in run.stdout + run.stderr
    assert 'could not be checked' in run.stderr


def _render_units_and_hook(project_dir, tmp_path):
    """What scripts/deploy.sh installs under sudo, as it writes it now: the units in a directory and the hook"""
    units = tmp_path / 'units'
    units.mkdir()
    hook = tmp_path / 'preferans.sh'
    setup = ('source "$1"; base=/srv/p data=/srv/p/data user=pref db=/srv/p/data/game.db dh=/d domain=example.org; '
             'cert_dir=/etc/letsencrypt/live/$domain; ')
    script = setup + 'for s in "${SERVICES[@]}"; do render_unit "$s" > "$2/preferans-$s.service"; done; render_renew_hook > "$3"'
    subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh'), str(units),
         str(hook)], capture_output=True, text=True, check=True)
    return units, hook


@pytest.mark.parametrize('stale, named', [
    ([], None),
    # as a release before this one wrote them
    (['unit'], 'preferans-server.service.'),
    (['hook'], 'the certificate renewal hook.'),
    (['unit', 'hook'], 'preferans-server.service, the certificate renewal hook.'),
    (['no hook'], 'the certificate renewal hook.'),
    (['no unit'], 'preferans-prefnotify.service.'),
])
def test_routine_deploy_tells_units_and_a_hook_that_need_provisioning(project_dir, tmp_path, stale, named):
    """A routine run of scripts/deploy.sh writes nothing as root, so the units and the certificate renewal hook stay
    as the last run under sudo wrote them: what a release changes in them (that a server which stopped without saving
    isn't started again, that the hook tells a stop that failed) wasn't in effect, and nothing said so. A routine run
    tells which of them aren't as the script writes them, and to run it with --provision. (In a routine run the
    directory of the certificate isn't set: it is the one of the domain.)"""
    units, hook = _render_units_and_hook(project_dir, tmp_path)
    server_unit = units / 'preferans-server.service'
    if 'unit' in stale:
        lines = server_unit.read_text().splitlines(keepends=True)
        assert sum(line.startswith('RestartPreventExitStatus=') for line in lines) == 1
        server_unit.write_text(''.join(line for line in lines if not line.startswith('RestartPreventExitStatus=')))
    if 'hook' in stale:
        written = hook.read_text()
        assert written.count('exit $status\n') == 2
        hook.write_text(written.replace('exit $status\n', ''))
    if 'no hook' in stale:
        hook.unlink()
    if 'no unit' in stale:
        (units / 'preferans-prefnotify.service').unlink()
    script = ('source "$1"; base=/srv/p data=/srv/p/data user=pref db=/srv/p/data/game.db dh=/d domain=example.org; '
              'check_provisioned "$2" "$3"; echo "warning: $provision_warning"')
    run = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh'), str(units),
         str(hook)], capture_output=True, text=True, check=True)
    if named is None:
        assert run.stdout == 'warning: \n'
        assert run.stderr == ''
    else:
        assert f'(or not readable): {named} ' in run.stdout
        assert run.stdout.rstrip().endswith('run ./scripts/deploy.sh --provision once.')
        assert f'(or not readable): {named} ' in run.stderr


def test_a_server_that_stopped_without_saving_is_not_started_again(project_dir):
    """A server that was told to stop and could not save its games exits with a status of its own. The unit of the
    deployment is failed then (a deployment tells it) but isn't started again, as a server that failed is: an
    administrator who has stopped the server to work on its data doesn't find it running again."""
    script = (
        'source "$1"; base=/srv/p data=/srv/p/data user=pref db=/srv/p/data/game.db cert_dir=/c dh=/d; '
        'render_unit server')
    unit = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh')],
        capture_output=True, text=True, check=True).stdout.splitlines()
    assert 'Restart=on-failure' in unit
    main_cpp = Path(project_dir, 'server', 'src', 'main.cpp').read_text()
    status = re.search(r'constexpr auto ExitNotSaved = (\d+);', main_cpp).group(1)
    assert status not in ('0', '1')
    assert f'RestartPreventExitStatus={status}' in unit
    assert 'return ExitNotSaved;' in main_cpp


@pytest.mark.parametrize('result, status, warned', [
    ('success', '0', False),
    ('exit-code', '3', True),  # the server could not save its tables
    ('exit-code', '1', True),  # it failed
    ('timeout', '0', True),  # it did not stop in time and was killed
    ('signal', '6', True),  # it died
])
def test_deploy_tells_a_server_stop_that_did_not_save(project_dir, result, status, warned):
    """scripts/deploy.sh stops the old server, whose exit says whether its tables are saved: a stop that failed is
    told (and told again at the end), and the deployment goes on"""
    script = (
        'source "$1"; '
        'show_result=$2 show_status=$3; '
        'systemctl() { case $1 in '
        'is-active) [[ $3 == preferans-server.service ]];; '
        'show) printf "%s\\n" "Result=$show_result" "ExecMainStatus=$show_status";; '
        '*) return 1;; esac; }; '
        'svc_ctl() { echo "svc_ctl $*"; }; '
        'stop_native; echo "warning: $handoff_warning"'
    )
    run = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh'), result,
         status],
        capture_output=True, text=True, check=True)
    out = run.stdout.splitlines()
    assert out[0] == 'svc_ctl stop server'  # only the server is running here
    assert 'Stopping preferans-server' in run.stderr
    if warned:
        assert out[-1].startswith('warning: Warning: preferans-server did not stop cleanly')
        assert f'result: {result}, exit status: {status}' in out[-1]
        assert 'did not stop cleanly' in run.stderr
    else:
        assert out[-1] == 'warning: '
        assert 'did not stop cleanly' not in run.stderr


@pytest.mark.parametrize('show', [
    'printf "%s\\n" "Result=" "ExecMainStatus="',  # it answers with nothing
    'return 1',  # it doesn't answer
])
def test_deploy_tells_a_server_stop_whose_result_is_not_known(project_dir, show):
    """A stop that systemd tells nothing about isn't taken for a clean one: it is told as what it is"""
    script = (
        'source "$1"; '
        'systemctl() { case $1 in '
        'is-active) [[ $3 == preferans-server.service ]];; '
        f'show) {show};; '
        '*) return 1;; esac; }; '
        'svc_ctl() { echo "svc_ctl $*"; }; '
        'stop_native; echo "warning: $handoff_warning"'
    )
    run = subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', script, '_', os.path.join(project_dir, 'scripts', 'deploy.sh')],
        capture_output=True, text=True, check=True)
    out = run.stdout.splitlines()
    assert out[0] == 'svc_ctl stop server'
    assert out[-1].startswith('warning: Warning: systemd did not tell how preferans-server stopped')
    assert 'did not tell how preferans-server stopped' in run.stderr


@pytest.mark.parametrize('active, result, lineage, fails, calls, warned', [
    # the server is stopped, asked how it went, and started
    (True, 'success', 'example.org', '', ['is-active', 'stop', 'show', 'start'], []),
    # it could not save its games: told, and the next one is started all the same
    (True, 'exit-code', 'example.org', '', ['is-active', 'stop', 'show', 'start'], ['did not stop cleanly']),
    (True, '', 'example.org', '', ['is-active', 'stop', 'show', 'start'], ['did not stop cleanly']),
    # A server that wasn't running is left as it is: one that was stopped, or that stopped without saving its games
    # (the unit doesn't start it again), stays stopped. It used to be started.
    (False, 'exit-code', 'example.org', '', ['is-active'], []),
    (False, 'success', 'example.org', '', ['is-active'], []),
    # the certificate of another site
    (True, 'exit-code', 'other.example', '', [], []),
    # What fails is told, each for what it is, and the rest is done all the same. (nginx that didn't reload used to
    # be told by nothing but what the command itself printed, with the hook a success; a server that couldn't be
    # stopped went on with the certificate it had, and nothing said so.)
    (True, 'success', 'example.org', 'nginx', ['is-active', 'stop', 'show', 'start'], ['nginx did not reload']),
    (True, 'success', 'example.org', 'reload', ['is-active', 'stop', 'show', 'start'], ['nginx did not reload']),
    (False, 'success', 'example.org', 'reload', ['is-active'], ['nginx did not reload']),
    (True, 'success', 'example.org', 'stop', ['is-active', 'stop', 'show', 'start'], ['could not be stopped']),
    (True, 'success', 'example.org', 'start', ['is-active', 'stop', 'show', 'start'], ['did not start']),
    (True, 'timeout', 'example.org', 'reload start', ['is-active', 'stop', 'show', 'start'],
     ['nginx did not reload', 'did not stop cleanly', 'did not start']),
])
def test_renewal_hook_tells_what_failed(project_dir, tmp_path, active, result, lineage, fails, calls, warned):
    """The hook of a certificate renewal restarts the game server with nobody there to look: it stops and starts it
    apart, since systemd has the result of the stop only until the unit starts again, and whatever fails (the reload
    of nginx, the stop, a stop that didn't save the games, the start) is told in what certbot keeps of the hook and
    in the journal, and by the exit status of the hook"""
    hook = tmp_path / 'hook.sh'
    hook.write_text(subprocess.run(
        ['bash', '-euo', 'pipefail', '-c', 'source "$1"; domain=example.org; render_renew_hook', '_',
         os.path.join(project_dir, 'scripts', 'deploy.sh')],
        capture_output=True, text=True, check=True).stdout)
    tools = tmp_path / 'bin'
    tools.mkdir()
    log = tmp_path / 'calls'
    log.write_text('')
    fails = fails.split()
    (tools / 'systemctl').write_text(
        '#!/bin/sh\n'
        f'[ "$1" = reload ] || echo "$1" >> "{log}"\n'
        'case $1 in\n'
        f'is-active) exit {0 if active else 3};;\n'
        f'show) echo "Result={result}";;\n'
        f'reload) exit {1 if "reload" in fails else 0};;\n'
        f'stop) exit {1 if "stop" in fails else 0};;\n'
        f'start) exit {1 if "start" in fails else 0};;\n'
        'esac\n')
    (tools / 'nginx').write_text(f'#!/bin/sh\nexit {1 if "nginx" in fails else 0}\n')
    (tools / 'logger').write_text(f'#!/bin/sh\necho "logger $*" >> "{log}"\n')
    for tool in tools.iterdir():
        tool.chmod(0o755)
    run = subprocess.run(
        ['sh', str(hook)], capture_output=True, text=True,
        env={'PATH': f'{tools}:{os.environ["PATH"]}', 'RENEWED_LINEAGE': f'/etc/letsencrypt/live/{lineage}'})
    called = log.read_text().splitlines()
    assert [line for line in called if not line.startswith('logger')] == calls
    journal = [line for line in called if line.startswith('logger')]
    told = run.stderr.splitlines()
    assert run.returncode == (1 if warned else 0)
    # one line each, in the order they happened, here and in the journal
    assert len(told) == len(warned) and all(text in line for text, line in zip(warned, told)), run.stderr
    assert len(journal) == len(warned) and all(text in line for text, line in zip(warned, journal)), journal
    if 'did not stop cleanly' in warned:
        assert f'result: {result or "unknown"}' in run.stderr
    # told where certbot keeps what the hook says
    assert ('is not running: it is left as it is' in run.stdout) == (not active and lineage == 'example.org')
