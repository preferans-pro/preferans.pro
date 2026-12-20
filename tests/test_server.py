# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

import asyncio
import pytest
import sqlite3
import subprocess
import pref_pb2
from contextlib import AsyncExitStack
from conftest import PASSWORD, open_client, recv_until, send_join, send_message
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
