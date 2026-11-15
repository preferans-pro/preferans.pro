# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

import asyncio
import pytest
import pref_pb2
from conftest import open_client, recv_until, send_message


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
