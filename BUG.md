# BUG

## SIGSEGV in `practice goes on whatever the player does while a bot decides`

**What:** Catch2 test `practice goes on whatever the player does while a bot decides` (`server/tests/test_lobby.cpp:6332`) crashed with a segmentation fault (`exit code 139`, `132 passed | 1 failed`):
- Reported at `server/tests/harness.hpp:373` in `round 178` (`SIGSEGV - Segmentation violation signal`).
- Command: `./build-dbg-server/bin/test_server` (Debug static build) with Catch2 seed `2752419698` on commit `f2f5391`.
- Last log lines before the crash were bot bidding decisions in `gameId: 2` (`table.id: 1`, `stage: BIDDING`) right after `dealFinished`.

**Where:** `server/tests/test_lobby.cpp`, `server/tests/harness.hpp`, `server/src/`.
