# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

import asyncio
import pytest
import sqlite3
import pref_pb2
from conftest import open_client, recv_until, send_message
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

    finally:
        await asyncio.gather(
            ws0.close(code=1000),
            ws1.close(code=1000),
            ws2.close(code=1000),
            return_exceptions=True)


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
