# AGENTS.md

Guidance for AI coding agents working in this repository. Any other instruction file in the repository only includes
this one; edit this file.

## Large tasks

A task of more than one commit (a new tool, a subsystem, a feature across the server, the client and the tools) is
planned first and done in stages, each one a commit that builds and passes its tests. The plan (the stages, what is
decided, what is left) goes into a file kept out of git before the first stage and is updated after every stage, so
that work resumed without the earlier context goes on from it. Read what a stage needs (`grep -n`, then those
lines), not whole files that were read already.

## Overview

Preferans is a real-time multiplayer version of the Russian/Eastern European card game for 3 players,
played in the browser and written in C++26.
- The client is WebAssembly built with Emscripten (raylib, raylib-cpp and raygui, immediate mode, drawn at a virtual
  2560×1440). It runs in the browser only: there is no native build, so don't build, verify or fix one
  (`CLIENT_NATIVE` in the protocol is a leftover).
- The server is a native binary on Boost.Asio/Beast and stdexec. Its dependencies are found with `find_package`;
  Protobuf and Abseil are always the versions pinned in `common/deps`, never the system's (see Build).
- They exchange protobuf messages over a WebSocket, each wrapped in a `Message { method, payload }` envelope
  (`proto/pref.proto`; protobuf-lite in the client) whose method is the type name of the payload.
- Voice chat is WebRTC between the browsers. The server relays JSON `AudioSignal` messages: `offer`, `answer` and
  `candidate` carry SDP/ICE, `ready` advertises a receiving peer's current connection generation, and `bye` closes
  the peer when voice stops. The generation on SDP/ICE keeps delayed signals from affecting a replacement
  connection. After deploying the voice toggle, have players reload any game pages left open before testing or
  relying on in-game voice restarts: the older client does not understand `ready` or `bye`.
- The first deploy that introduces live-state handoff and client auto-reload cannot hand off from the previous
  release (the running server writes no snapshot and the running client does not reload); deploy it while idle and
  have players reload any open game tabs.

| Path | Contents |
|---|---|
| `server/src/` | the server, `pref_cli.cpp`, the admin API (`admin.cpp`) |
| `server/tests/` | the Catch2 tests and their harness (`harness.hpp`) |
| `server/config/preferans.pro` | the nginx site of the deployment |
| `server/data/` | local databases |
| `client/src/` | the client: `client.cpp` (one file, ~12,800 lines), `client.hpp` (texts, embedded files), `smooth_shapes.hpp` |
| `client/resources/` | packed into `index.data` except the cards (resized: the atlas and poker decks, the small cards of the last trick) and the sounds of the game, which load separately; `html/index.html.in` is the page, `text/` has the terms and the phrases |
| `client/web/` | the static pages around the game (landing pages, rules, sitemap), copied next to it |
| `client/deps/` | browser-only submodules: raylib, raylib-cpp, raygui and FreeType |
| `common/deps/` | shared client/server dependency sources, Protobuf and Abseil among them |
| `server/deps/` | server-only static dependency sources: Botan, SQLiteCpp and OpenSSL |
| `common/` | shared by both: `common.hpp` (rules, constants, the envelope), `logger.hpp` |
| `proto/` | `pref.proto` (the game), `admin.proto` (the admin API: server and tests only) |
| `tools/` | `prefdata.py` (shared), `prefbuff/` (stats), `prefadmin/` (administration), `prefnotify.py` (Telegram), `prefhttp.py` (the client's files, locally), `indexnow.py` |
| `tests/` | the pytest tests |

## Commands

Run them from the repository root.

`build.sh` builds static server executables by default; initialize the submodules first. Use `--dynamic` for
dynamic linkage.

Run `node tests/test_voice_engine.js` for the client voice lifecycle checks with simulated WebRTC and media devices.
Run `node tests/test_game_page.js` for the link and language script of the game's page (`index.html.in`) with fake
browser objects.

| Task | Command |
|---|---|
| Initialize the submodules (a new checkout or worktree) | `git submodule update --init --recursive` |
| Build the server, pref-cli and the Catch2 tests | `cmake --build build-dbg-server --target server pref-cli test_server` |
| Build the client | `cmake --build build-dbg-client -j $(nproc) --target client` |
| Configure and build (see Build first) | `./build.sh [--dynamic] [--no-cli] [--no-tests] [Release\|Debug\|Bench\|ASan\|TSan\|Dev] [host] [ws\|wss] [port]`, defaults `Debug 0.0.0.0 ws 8080`; the options select dynamic linkage or leave out pref-cli and test_server |
| Run the Catch2 tests | `./build-dbg-server/bin/test_server ["<test case>"]` |
| Run pytest | `./tests/run-tests.sh [pytest args]`, paths relative to `tests/` (`test_web.py`) |
| Format C++ files in place | `cmake --build build-dbg-server --target clang-format` |

## Build

- The first argument of `build.sh` selects a mode; it defaults to `Debug`. The modes are:

  | Mode | CMake build type | Server directory | Client directory | Extra server flags |
  |---|---|---|---|---|
  | `Release` | `Release` | `build-server` | `build-client` | None |
  | `Debug` | `Debug` | `build-dbg-server` | `build-dbg-client` | None |
  | `Bench` | `RelWithDebInfo` | `build-bench-server` | None | Default `-O2 -g -DNDEBUG` |
  | `ASan` | `Debug` | `build-asan-server` | None | `-DENABLE_SANITIZERS=ON` |
  | `TSan` | `Debug` | `build-tsan-server` | None | `-DENABLE_THREAD_SANITIZER=ON` |

  Pass `Bench` to the script; it passes `-DCMAKE_BUILD_TYPE=RelWithDebInfo` to CMake. Release builds the server
  and client; Debug also builds pref-cli and test_server. Bench, ASan and TSan build only the server, pref-cli
  and test_server, without requiring Emscripten. `test_server` exists in Debug and RelWithDebInfo configurations.
- The client build requires ImageMagick (`magick` or `convert`) to resize the separately packed card decks, and
  fontTools (`python-fonttools`) to subset the fonts. index.data has subsets of the fonts with only the glyphs the
  client loads, listed in `client/src/glyphs/`: a glyph added to a list of `client.cpp` (`TextCodepoints`, the
  `*IconCodepoints`) goes into the list there too, or the client doesn't compile.
- The client rasterizes its glyphs with FreeType (`client/deps/freetype`), built with only the TrueType driver, the
  auto-hinter and the smooth renderer (`client/freetype/`): a font it loads is TrueType (the Font Awesome icons are
  turned into TrueType outlines as they are subset, `icons.ttf`).
- `Dev` runs `Debug`, `Bench`, `ASan` and `TSan` in that order with the supplied host, protocol and port. Debug,
  Release and Bench are static unless `--dynamic` is passed; ASan and TSan are always dynamic.
- Static builds use `scripts/static-deps.sh` to build the pinned submodules into `.cache/static-deps/`, without
  installing anything system-wide. A `wss` build reuses the same base cache and adds OpenSSL separately.
  Successful dependency builds log to `build/<dependency>.log` inside the cache entry; failures print the log.
  Set `CMAKE_BUILD_PARALLEL_LEVEL` to limit parallel jobs, and remove the cache to rebuild it after a toolchain
  update. The build host still needs static C/C++ runtimes and, for Debug and Bench, static Catch2.
- A dynamic server configure (`--dynamic`, ASan and TSan included) runs `scripts/protobuf-deps.sh` itself. It builds
  only the pinned Abseil, Protobuf and native `protoc`, as static libraries and a tool, into
  `.cache/static-deps/protobuf-<key>`. The normal flavor is uninstrumented; ASan and TSan each get a separate cache
  entry built with their own instrumentation, to match the server. ASan generates the C++ code with its own pinned
  `protoc`; TSan builds the normal flavor too and uses that `protoc`, since an instrumented generator doesn't run on
  every kernel. The server links the libraries statically and resolves its other dependencies from the system as
  before; no system Protobuf, `protoc` or Abseil is needed to build it. The two submodules, with their nested ones,
  must be initialized, clean and at their pinned commits. The first configure of a flavor takes longer; later ones
  reuse its cache. A static server takes the same pinned libraries and `protoc` from its base static dependencies.
- Check static binaries with `file`, `ldd` and `readelf`: neither `PT_INTERP` nor `DT_NEEDED` should be present.
  Pytest's WebSocket fixtures use `ws`; test `wss` separately with TLS credentials on loopback. Static binaries
  still use system timezone data.
- `wss` builds the server with `-DPREF_SSL=ON`, and it then takes `--cert`,
  `--key` and `--dh`. The client produces `bin/index.{html,js,wasm,data}`, `bin/{atlas,poker,simple}-cards.{js,data}`,
  `bin/game-sounds.{js,data}`, `favicon.ico` and the pages of `client/web/`, which the `web` target copies at every
  build.
- The WebSocket URL is fixed when the client is configured (`-DCMAKE_WEBSOCKET_URL`, `-DCMAKE_PREF_HOST`), and
  `build.sh` configures the client again with its arguments. In the main checkout, `build-dbg-client` is set up for
  `ws://192.168.2.194:8080` and `build-client` for the deployment (`wss://preferans.pro:8080`), so build single targets
  there; `build.sh` without arguments would make `build-dbg-client` a client of `ws://0.0.0.0:8080`.
- The server and the client each generate their own C++ protobuf code into `<build>/generated/proto/`, so neither
  needs the other built first, to be configured, built or regenerated after a `.proto` change:
  - The server generates `{pref,admin,live_state}.pb.{h,cc}` with the pinned native `protoc` in every mode, the
    sanitizer builds included.
  - The client generates `pref.pb.{h,cc}` with a native `protoc` matching `common/deps/protobuf`, which
    `scripts/host-protoc.sh` finds in `.cache/static-deps/` or builds there at configure time (from a worktree, it also
    looks in the main checkout's cache, and builds into that one). Building it needs the Abseil and Protobuf
    submodules initialized, clean and at their pinned commits. `-DPREF_PROTOC=<path>` names another matching `protoc`.
    The version of the system protobuf doesn't matter to the client.

  Both put that directory before the source tree in their include paths, so a `proto/*.pb.h` that an older build left
  in the source tree (they generated it there; git ignores it) is not picked up (`tests/test_build.py`).

  Python is separate and still uses the system `protoc`: pytest's `tests/conftest.py` calls it directly, and the web
  tools' `load_protos` (`tools/prefdata.py`) calls it when there is no deployed bundle
  (`PREFERANS_PROTOBUF_BUNDLE`).
- Both programs also get a bare commit build ID (`ServerBuild` / `ClientBuild`, with `-dirty` for uncommitted changes)
  stamped by `cmake/git_version.cmake`. An outdated client that can reload (`sessionStorage` works) is told to reload
  without being seated; an empty build ID disables auto-reload. The page asks for itself anew before it reloads, for
  5 seconds at most (`ReloadWaitMs`). A client that is told to reload and finds that it can't asks again without its
  build and is seated as it is (`isReloadImpossible`). A client seated with another build than the server's (that
  one, or one that reloaded and got the client it had from the cache of the browser) is an info line of the server
  ("seated with a client of another build") and a notice to the player to reload the page
  (`showOutdatedClientNotice`).
- The client links protobuf-lite and absl by path, and its target doesn't build them: in a new client build directory,
  build `--target docopt fmt libprotobuf-lite raylib spdlog` first, as `build.sh` does.
- A Debug configure of the server fails without `ccache`, `clang-format`, Catch2 and the other programs it looks for.
  RelWithDebInfo also requires Catch2. `clang-format` rewrites every C++ file under the repository root except the
  builds, `deps`, `proto` and hidden directories (so it leaves worktrees placed in one alone). The client build has
  none of these.
- Don't use `clang-tidy`/`run-clang-tidy`, `cmake-format` or `iwyu`/`include-what-you-use`.
- Sanitizers, both of which work: `-DENABLE_SANITIZERS=ON` (address, undefined, leak) or
  `-DENABLE_THREAD_SANITIZER=ON`, not both.
- The private phrases (`client/resources/text/phrases-*.txt`) and some sounds aren't in git. Without `phrases-ru.txt`,
  the client is built with `default-phrases-*.txt`.

### Worktrees (parallel features)

Features are developed in parallel in git worktrees (`git worktree list` shows them), one per feature, each on its
own branch. A new worktree has no build directories: set them up before its first build without being asked (the
first build is a full one):
```sh
git submodule update --init --recursive
cmake -S server -B build-dbg-server -GNinja -DCMAKE_BUILD_TYPE=Debug
cmake --build build-dbg-server --target server pref-cli test_server
source /etc/profile.d/emscripten.sh
emcmake cmake -S client -B build-dbg-client -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Debug -Dprotobuf_BUILD_TESTS=OFF \
    -DPLATFORM=Web -DCMAKE_PREF_HOST=192.168.2.194 -DCMAKE_WEBSOCKET_URL=ws://192.168.2.194:<port> \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build build-dbg-client -j $(nproc) --target docopt fmt libprotobuf-lite raylib spdlog
cmake --build build-dbg-client -j $(nproc) --target client
```
Pick a port that no other checkout uses (see Run for the main checkout's); the worktrees' ports are in the
`CMAKE_WEBSOCKET_URL` of `<worktree>/build-dbg-client/CMakeCache.txt`. Run a server by hand only on that port; the
tests pick their own ports and databases. A feature's commits go on its worktree's branch, not on `main`. Branches are
merged into `main` one at a time, with the conflicts resolved by what both features need (not by taking one side), and
the build and the tests run again on the merged `main`.

## Run

```sh
python3 tools/prefhttp.py build-dbg-client/bin --host 192.168.2.194 --port 8000 &
./build-dbg-server/bin/server 192.168.2.194 8080 ./server/data/test.db --admin-port=9090
python3 tools/prefbuff/server.py ./server/data/test.db --host 192.168.2.194 --port 8081 &
python3 tools/prefadmin/server.py ./server/data/test.db --port 9091 --game-server 127.0.0.1:9090 &
```
- `./run.sh [ip] [http-port] [ws-port] [prefbuff-port] [admin-api-port] [prefadmin-port] [cert key dh]` uses the
  existing Debug build to run all five services (including Prefnotify with `--dry-run`) with `server/data/game.db`.
  The first six arguments default to `0.0.0.0 8000 8080 8081 9090 9091`. Prefadmin listens on the selected IP and
  connects to the game admin API on loopback. The game server uses one game thread. Ctrl+C stops all five services.
  `--no-pref-server`, `--no-http-server`, `--no-prefbuff`, `--no-prefadmin` and `--no-prefnotify` (anywhere among the
  arguments) leave that service out.
- The main checkout uses 8000 (the game's files), 8080 (the game), 8081 (Prefbuff), 9090 (the admin API) and 9091
  (Prefadmin); a worktree picks others. Prefbuff's default port is 8080, the game's, so always give it `--port`.
- Both tools listen on 127.0.0.1 by default. On the deployment, nginx serves them at `/prefbuff/` and `/prefadmin/`
  (with a rate limit on the logins), see `server/config/preferans.pro`.

The server takes `<address> <port> [<data>] [--max-tables=<n>] [--threads=<n>] [--admin-port=<n>]`, and `--cert`,
`--key` and `--dh` when built with SSL.
- `--threads` is the number of game threads, which the tables run on. The default is the machine's hardware
  concurrency, capped at 4 (`MaxDefaultThreads` in `main.cpp`; the cap was measured, see its comment). Run the
  `PREF_BENCH_THREADS` sweep (see Tests) again before changing it, or after the pool or the steps of the tables change.
- `--max-tables` (1024) limits the tables at once; a player who would open one more gets "server is full". At startup
  the server raises its soft limit of file descriptors to the hard one and lowers the table limit to fit it.
- `--admin-port` turns the admin API on, on 127.0.0.1 only; without it there is none.
- At startup the server logs its settings as `configuration: ...` lines at the info level (in Release too):
  `grep configuration` in the log of a deployed server shows what it got, and its version (the commit it is built
  of, with `-dirty` for uncommitted changes, as the client shows in the lobby; `cmake/git_version.cmake` writes both
  at every build).
- A database that exists but can't be read stops the server; a missing or empty file means no data yet.

The data is one SQLite database in WAL mode. While it is open, or after a crash, `<file>-wal` and `<file>-shm` are
next to it. A clean stop of the server leaves the one file, but a read-only reader that closes last (Prefbuff,
Prefadmin, `pref-cli show`) may leave the other two. Back it up with `sqlite3 game.db ".backup <copy>"`, which is safe
at any time; to copy files instead, stop the server and copy all of them.

## Tests

Catch2 (`server/tests/`): `test_server.cpp` has the game rules, scoring, auth and seasons; `test_lobby.cpp` drives the
server in-process through `dispatchMessage`, with in-memory channels instead of sockets (lobbies, the database,
accounts, friends, "the strands", the benchmarks); `test_admin.cpp` has the admin API, moderation and the activity of
the players. The harness (`harness.hpp`: `TestServer`, `Client`, `received<T>`, which checks the method name against
`GetTypeName()`) changes the store of a running server only through the shared state, as the server does.
- The tests run on one game thread, so the pieces of the server interleave in the same order every time. "the
  strands" runs on many (`max(2, hardware_concurrency())` and twice that); code that runs off the test's thread there
  counts failures instead of using Catch2, which isn't thread-safe.
- A test that needs a piece of the server caught between its beginning and its end (a stop during a login) doesn't
  rely on timing: `HeldPasswords` keeps the password checks until the test lets one go (`checkOne`), and
  `TestServer::begin` and `end` start pieces and wait for them. Between the two the test reads only the atomics of
  the server (the log, the tables and the clients after `end`), and checks rather than requires, so that a failure
  doesn't leave a scope with its pieces.
- The thread sanitizer shows whether the strands hold; helgrind doesn't follow the atomics of stdexec and Asio and
  reports races that aren't there.
- The benchmarks are hidden (`[.benchmark]`): "many tables" (seat, ready check and one deal per table) and "many full
  games" (`PREF_BENCH_GAMES` games per table, 2 by default, of about 15 scripted deals each). Run them in an optimized
  build. Their size comes from `PREF_BENCH_TABLES` (1024, 3 clients each), `PREF_BENCH_HISTORY_GAMES` (games already
  in the data, 1000) and `PREF_BENCH_THREADS` (game threads, the machine's hardware concurrency by default).
  `./build.sh Bench` only builds the executable. Run `test_server "[.benchmark]"` to run both benchmarks, or
  `test_server "many full games"` or `test_server "many tables"` to run only the named benchmark (using the
  executable in `build-bench-server/bin/`).
```sh
./build.sh ASan
./build-asan-server/bin/test_server

./build.sh TSan
./build-tsan-server/bin/test_server

./build.sh Bench
PREF_BENCH_TABLES=32768 PREF_BENCH_HISTORY_GAMES=100000 ./build-bench-server/bin/test_server "[.benchmark]"
for n in 1 2 4 8; do PREF_BENCH_THREADS=$n ./build-bench-server/bin/test_server "[.benchmark]"; done
```
pytest (`tests/`): `test_server.py` (the real server over its WebSocket), `test_pref_cli.py`, `test_prefbuff.py`,
`test_prefadmin.py`, `test_prefnotify.py`, `test_prefhttp.py`, `test_build.py` (the include paths of the builds) and
`test_web.py` (the pages of `client/web/` and the head of the game's page; it runs `node tests/test_game_page.js` too,
skipped without `node`). They need the Debug `server` and `pref-cli`, `protoc`, the protobuf submodule (for
`cpp_features.proto`), and the Python packages protobuf, pytest, pytest-asyncio, pytest-timeout and websockets. The
server tests get a temporary database (3 users, all friends) and a free port. The tests of the server over TLS (a
restart with `wss`, a certificate that can't be read) need a server built with it, which nothing else builds: `cmake
-S server -B build-ssl-server -GNinja -DCMAKE_BUILD_TYPE=Debug -DPREF_SSL=ON`, then `cmake --build build-ssl-server
--target server` (`--ssl-server-build-dir` names another directory). Without it they are skipped (`-rs` tells), and
they warn when it is older than the sources of the server: build it again before relying on them.

## pref-cli

`pref-cli <db> add|show|remove --<what> ...` changes and shows users, friends, seasons, subscriptions, the terms,
administrators, bans, games and tokens. `pref-cli -h` lists every form; `tests/test_pref_cli.py` tests them.
- Use it only while the server is stopped: the server reads the database at startup and then writes it from its
  memory. While the server runs, change the data in Prefadmin.
- A player ID can be abbreviated to a prefix of at least 4 characters, in any case, that only one user has
  (`resolvePlayerId`).
- Every value is checked first. If any isn't found or isn't valid, the command names them all and fails (exit 1)
  without changing or showing anything; otherwise everything goes in one transaction. A repeated value counts once,
  and a change that is already in place is a warning.
- `add --user` doesn't apply the sign-up rules for names and passwords, and the user it makes is asked to accept the
  terms of use at the first login. `add --admin` makes the first administrator, who makes the others in Prefadmin.
- `add --season` finishes the current season and starts the next (`remove --season` undoes the latest); while the
  server runs, Prefadmin does it (`StartSeason`, under maintenance, with no game on).

## Rules for changes

- **Formatting**. Once all C++ changes in a checkout are done, run
  `cmake --build build-dbg-server --target clang-format` from its root before final verification and any commit. It
  rewrites files anywhere in the checkout, so don't run it while other changes there are still in progress. Review the
  resulting diff for unrelated changes.
- **Warnings**: every build (server, `pref-cli`, `test_server` and client, Debug and Release) must compile with zero
  warnings. Fix any compiler warning in our code before committing rather than ignoring or suppressing it.
- **Commits**: a capitalized imperative subject of at most 50 characters, without a period; a blank line; a body
  (what and why) wrapped at 72 characters; no `Co-Authored-By`. Commits stay local: never `git push`.
- **Texts**: every text of the client is a `PREF_X(Id, "English", "Ukrainian", "Russian")` of `PREF_GAME_TEXT` in
  `client/src/client.hpp`, always in all three languages. Window titles are in capitals in every language, and
  warnings stay general rather than list details. What players say at the table is "phrases" (predefined) and
  "messages" (typed), never "chat", "bubble" or "cloud"; voice chat is a separate feature.
- **Terms of use** (`client/resources/text/terms-{en,ua,ru}.txt`, embedded by `termsOfUse` in `client.hpp`): a feature
  that changes what the server stores or shows to other players, what players make (names, avatars, messages), how
  players reach each other (friend requests, the search, invitations), or the buttons and menus the terms name
  updates all three files in the same change, with a new date at the top. Subscription features stay out of them.
- **Reactions**: the emoji a party message can get are `PartyReactionEmojis` (`common/common.hpp`), in the order of
  the panel; the server relays only those. Each has a picture in `client/resources/emoji/`, made by
  `tools/emoji.py <emoji>...` from the Noto Color Emoji font (the game's fonts have no emoji). Changing the list
  needs both builds.
- **Protocol**: a new message type in `proto/pref.proto` needs `PREF_DEFINE_METHOD_NAME` (`common/common.hpp`), or it
  doesn't compile. Each build regenerates its own code from the `.proto` files (see Build).
- **Logs**: a log line about a table starts with its ID: `PREF_DI(table.id, playerId, bid)`, `PREF_I("{}, stage: {}",
  PREF_V(table.id), ...)`; a function that doesn't see the `Table` takes a `TableId tableId` first.
  `grep -E '(table\.id|tableId): N\b'` gives the log of one table.
- **Seasons**: the rules of the seasons and the leagues (`server/src/game_data.hpp`, `common/common.hpp`) are
  mirrored in `tools/prefdata.py`; keep them in sync (`tests/test_prefbuff.py` compares the leagues of pref-cli with
  those of prefdata). A season is a range of game IDs (`GameData.seasons`); standings and leagues are always derived
  from `User.games`, never stored.
  A practice game (against bots, `GameType.PRACTICE_GAME`) takes a game ID like any game but counts for no season,
  standings, league or award: every computation of those leaves it out (`isPracticeGame`, `RANKED_GAME` in
  `prefdata.py`). The server writes it to the database only (`recordPracticeUserGame`) and never reads it back; the
  humans have its row, the bots appear only inside the deals. Prefbuff shows them apart (`?season=practice`). A
  practice game started with the decision odds shown (two bots, a subscriber, the odds on: `Table::isOddsGame`) is
  written nowhere; it gets a game ID only, and a game started without them doesn't show them.
- **Database**: Prefbuff (`Database`) and Prefadmin (`AdminDatabase`) read the tables of `database.hpp` directly; keep
  them in sync. A schema change needs a new `DatabaseVersion`, its upgrade in `openDatabase`, and the new version in
  `DATABASE_VERSIONS` of `prefdata.py`. Readers accept the older versions as they are and leave upgrades to writers.
  Since version 9, `deals.data` stores a serialized `StoredDeal` (`server/src/deal_storage.hpp`, mirrored byte-for-byte
  in `tools/prefdata.py`); any field added to `Deal` must be added to `StoredDeal` and both codecs, and the lookup
  tables are append-only.
- **Live-state codec**: every field of `Table` and `Player` (`server/src/server.hpp`) must either be serialized in
  `server/src/live_state.{hpp,cpp}` (`proto/live_state.proto`, server-only) or explicitly listed in `live_state.hpp`
  as not restored.
- **Web pages** (`client/web/`): a new page goes into `sitemap.xml` with its hreflang set, and a change of the rules
  of the game goes into all three rules pages (`ru/rules/`, `ua/rules/`, `en/rules/`); `tests/test_web.py` checks
  them. A sitemap entry has a `<lastmod>`, changed only when what the page says changes; links to the game are
  `/#lang=<language>&signup`, never a query (`robots.txt` has a `Clean-param` for the older ones). When `scripts/deploy.sh`
  deploys to `preferans.pro`, it automatically runs `tools/indexnow.py --since` to notify Bing and Yandex if any
  public web page changed (its key is `client/web/<key>.txt`); `tools/indexnow.py` also works manually (both in a
  checkout and in a deployed VPS release) and supports `--since` and `--dry-run`.
- **Cookies**: the client mirrors the login into the cookies `preferans_player_id` and `preferans_auth_token`
  (cookies, unlike the local storage, are shared across ports), which Prefbuff authenticates the viewer by, and the
  language of the Settings into `preferans_language`, which Prefbuff is shown in: keep the names in sync.

## Server (`server/src/`)

**Threads.** The game threads (an `asio_thread_pool` of `--threads`) run all the game logic, on strands: every
table, every connection and the shared state has one. What is on a strand runs one piece at a time, so the tables run
in parallel and nothing needs a lock: a table is touched only on its strand, the shared state only on its own. The
other threads only take work off the game threads: 2 password checkers (Argon2: ~70 ms and 64 MiB each), the database
writer and spdlog's (asynchronous, dropping the oldest lines rather than waiting). They get copies and hand the
results back (`runOn` in `transport.hpp`). A password is checked or hashed with `onPasswordCheckers` (`server.hpp`),
before the request changes anything: a stop of the server doesn't wait for a request that waits there (see Live
state). The strands are made of the pool, so `main` declares it before the `Server` and stops the game threads first.

**Staying on a strand.** An `exec::task` comes back to the scheduler it was started on after everything it waits for,
and so do the coroutines it calls. So a strand needs only a scheduler (`StrandScheduler`, made by `makeStrand` in
`transport.hpp`) and three ways to move:
- onto a table: `co_await stdx::starts_on(table.sch, step(table, ...))`; the caller is back on its own strand after it;
- into the shared state and back: each of its coroutines starts with `co_await exec::reschedule_coroutine_on(sch)`,
  which also brings the caller back when it is done;
- detached work is started on the strand it belongs to (`stdx::starts_on(sch, ...)`), never on the bare pool.

**Rules.**
- `SharedState` (`shared_state.hpp`) is all the tables have in common: the `GameStore`, the lobby directory, the
  invitations, the live tables, the sessions of the seated players and the writes in flight. Tables and connections
  reach it only through its coroutines (`seat`, `startGame`, `recordDeal`, ...), never through its fields, which are
  for the startup and the tests. Its coroutines take and return values (nothing they return points into the shared
  data), each is one step of a table (one hop), and they never change a table: `seat`, `unseat` and `move` change the
  directory, and the caller then changes the table (`joinTable`, `removePlayer`, `leaveTable`). A new coroutine starts
  with the hop.
- While a step of a table waits (a call of the shared state included), other steps of the table run. Keep the state
  of the table consistent before every `co_await`, check again after it what was true before (the players, the game
  still on, the seat still of that session), and copy what is needed rather than hold a reference across it. Whoever
  works with a table across a `co_await` holds its `TablePtr`, since the table may be closed meanwhile.
- Every operation of a WebSocket (or any Beast) stream takes `useSender(stream)` as its completion token, never the
  bare `netx::use_sender`: Beast keeps the executor of the handler for its idle timer and pings, and the executor of a
  bare one points into an operation that is gone by then (the server used to abort or hang when a session ended).
- The data changes only through the functions of `GameStore` (`game_data.hpp`) that record a `StoreChange`
  (`recordDeal`, `addUser`, `setBan`, ...); a change made in `store.data` directly never reaches the disk. The changes
  are written in the background (`SharedState::saveDelay`, 1 s, so those of many tables go in one write), one write
  at a time, in one transaction (`writeStoreChanges` in `database.hpp`); a failed write's changes go first in the next
  one. A change holds what it changes as a whole and is an upsert or a delete, so writing it twice changes nothing:
  keep new kinds of changes that way.
- The history stays out of the server's memory: the games and their deals (`store.data.games()` is always empty
  there; a deal is recorded when it is over and forgotten), the players' pictures (read from the database when asked
  for), and the players' games of the finished seasons. The free functions of `game_data.hpp` that compute from the
  whole data (`seasonMmr`, `seasonStandings`, `makeUserGames`, ...) are therefore for pref-cli and the tests; the
  server asks `GameStore`, which keeps the current season and the awards of the finished ones.

**Routing and seats.** `dispatchMessage` runs on the strand of the connection: a login goes to the shared state and
then to the table; a game message goes to the table of the connection, while its session holds the seat
(`makeTableMethod`, which drops a message naming a player who isn't at that table); what goes between tables
(friends, invitations, a change of table) is handled for the player of the connection (`makeSessionMethod`). A
player changes tables only when their own connection asks (`changeTable`): the server never moves anyone by itself.
The latest session of a player holds the seat, and their other connection is closed ("Another tab connected"). A
player whose connection is gone keeps the seat for `reconnectTimeout` (3 minutes), not counting time while the game
is paused; after that the game ends for everyone.

**Chat.** The players of a party write to each other in the lobby too; those of a match are strangers, and the server
takes their `PartyMessage` only once the game has started (`arePartyMessagesOpen`; also after it, for the results). Who
watches a game neither writes to its party nor gets its messages (`toSpectatorView`); the phrases they do get. A player
also has a conversation with each friend: a `FriendMessage` goes to one mutual friend who is online and to nobody else
(`SharedState::messageFriend`), wherever the two are: in the lobby, in a game (at one table too) or watching one. There
is no conversation with all the friends: they may be strangers to each other, and would see half of what is said. Both
kinds have typing, receipts and reactions (`FriendTyping`, `FriendReceipt`, `FriendReaction`). The server only relays
those of the friends and keeps nothing of them. The client keeps the conversations with the friends
(`ChatWindow::friends`) until the player logs out, apart from the one of the party, which goes with the table. The
window has one row of what it can show (`drawConversations`): the messages of the party ("Table" in a game), the phrases
in a game, and the friends, who turn pages when they don't fit; those who watch the player's game come first among them,
and for who watches one the watched friend.

**Policies.** Voice signals are relayed only between two players who both have a subscription (`handleAudioSignal`).
Every login is a session (`logins`) and every change of an account or of the server is an event (`events`); the
server writes them and never reads them, and no IP address is kept. The rules for names and passwords are in
`common/common.hpp` (`isValidPlayerName`, `isValidPassword`, `isPasswordTheName`): the client asks for them, the
server checks them.

**Admin API** (`admin.hpp/cpp`, `proto/admin.proto`): Prefadmin's way into the running server, an HTTP POST of an
`AdminRequest` to `/admin` on `--admin-port`, answered with an `AdminResponse`. Every request except `AdminLogin`
names an administrator and their token, checked on the strand of the shared state (`authenticateAdmin`: the token,
`User.admin`, not banned). Every action is logged (`admin ...:`) and recorded as an event of the administrator. An
action is a coroutine of the shared state and, for a seated player, a step on the strand of their table
(`kickAtTable`, `updateAtTable`, ...); it runs `unstoppable`, so a stop of the server doesn't cut it in between. The
maintenance (`SetMaintenance`, in memory only) lets in nobody who isn't seated except administrators and starts no
game; `Stop` stops the server as a signal does, with `when_idle` once no game is on.

**Live state** (`live_state.hpp/cpp`, `proto/live_state.proto`): on a clean stop with a database, `Server::shutdown`
first takes no new login and no new request of the admin API (`isStopping`) and lets those that have begun end
(`adminInFlight`, `loginsInFlight`: they change the data and then a table, a ban and its kick, a token or the user of
a sign-up and the seat, and a frozen table refuses every step; after `requestWaitTimeout` the tables are frozen under
them, `isCutByFreeze`, and the log names the action that was cut). The tables go on meanwhile, with what the players
send and with their clocks. Then it takes nothing anymore (`isFreezing`), freezes the tables (`isFrozen`), cancels
timers and closes human channels, waits for the steps on their way (`inFlight`) and
drains `reconnects`, `deals` and `turnClocks` (after `freezeDrainTimeout` the watchdog asks them to stop, and the stop
goes on without a snapshot), and writes one serialized `LiveState` row into `live_state` (schema version 10) in the
same flush as `ServerStop`. `shutdown` returns whether everything is saved. A drain that timed out, a table the codec
refused (`snapshotSkipped`) or a failed write is an error in the log and the exit status 3 of the server
(`ExitNotSaved`); "saved live-state snapshot" is logged only once the row is written. `scripts/deploy.sh` reads the
result of the unit after the stop and warns (the deployment goes on). The unit doesn't start a server again that
exited with 3 (`RestartPreventExitStatus`), as it does one that failed: a server that was told to stop (`Stop` of the
admin API) stays stopped. At startup (`main.cpp`) the ports are bound and the signals handled first, so a
server that can't start leaves the row for the next start. Then the row is read, deleted and flushed before anything
is restored (at-most-once; a server that can't write that exits with the row kept), and discarded if its format is
unknown, its `stop_event_id` does not match the last event ID as loaded, or `saved_at` is older than 15 minutes.
While the snapshot is out of the data and not yet back in the memory, a copy of it is in
`<data>.live-state-restoring` (written before the row is deleted, readable by its owner only), removed once every
table is restored. A snapshot that is discarded, or a table of it that the check refuses (`validateLiveTable`), is an
error in the log (the players are in the lobby, their game is gone), and the copy is kept as
`<data>.live-state-not-restored` (one file, the latest takes the place of the one before), which tells why. A copy
that a start finds, and that isn't the snapshot in the data or a beginning of it (the data has none, or another one:
that start stopped of an error and saved the tables it had restored), is of a start that ended while it was restoring
(killed, or dead of what the snapshot had): it is kept in the same way, with an error. A kept copy that can't be given
that name stays where it is, and the start makes none of its own (an error in the log too).
After the restore the scopes of the server hold waits, so every way out of `runServer` goes through `shutdown`
(destroying the `Server` with them aborts the process). SIGINT and SIGTERM stay handled until the process is gone
(`keepSignalsHandled`). Restored seats carry `awaitsReturn` (cleared in `prepareNewSession`, never serialized): they
expire without the abandonment penalty, hold the turn clock and between-deals wait until all awaited seats return, and
are not held by pauses. Every field of `Table` and `Player` must either be serialized in the codec or listed in
`live_state.hpp` as not restored. No game starts once the shared state is frozen, a game against bots included
(`startBotParty`, `startPracticeGame`): the snapshot has the last game ID by then, and the table tells nobody of
that refusal (`refuseGame`). The logins that come once the stop has begun, and every message once the tables freeze,
aren't taken; the stop logs how many they were (`droppedMessages`). The hook of a certificate renewal
(`render_renew_hook` in `scripts/deploy.sh`) stops and starts the server apart, since systemd has the result of a stop
only until the unit starts again. Whatever fails in it (the reload of nginx, the stop, a stop that didn't save, the
start) is told in certbot's log and in the journal, the rest is done all the same, and the hook exits 1; a server
that isn't running it leaves as it is.
The installed units and hook change only with `--provision`: a routine run warns when they aren't as the script
writes them (`check_provisioned`).

## Client (`client/src/`)

A frame (`updateDrawFrame`, 30 a second: `FramesPerSecond`) draws everything again, in the coordinates of the virtual
2560×1440, into a render texture of the size it is shown at in the window (`frameSize`, through a `Camera2D` of
`ctx().scale`), copied to the window pixel for pixel; the state is `Context` (`ctx()`). The page
(`client/resources/html/index.html.in`, the shell of Emscripten) holds what search engines read, picks the language
(`#lang=` of a link, the saved choice, the browser's) and starts the client with `--url`, `--language`,
`--color-scheme` and, for a link with `#signup`, `--sign-up`. It is the same for every visitor (no checks of the user
agent): its title, `lang`, the `<h1>` and the text about the game stay Russian unless the language comes from a link or
the saved choice; only the logo and the loading texts follow the browser's language, with a `lang` of their own. The
pages around the game link to it as `/#lang=<language>&signup`, in the fragment, so that search engines see one address
of the game.
- Shapes with curves or slants (circles, rings, rounded rectangles, triangles, slanted lines) are drawn with `smooth::`
  (`smooth_shapes.hpp`), not with raylib's `DrawCircle*`, `DrawRing`, `DrawRectangleRounded*`, `DrawTriangle` or
  `DrawLineEx`: the frame has no multisampling, so raylib's edges are jagged. Lines along the axes and plain rectangles
  are fine. `smooth::strokeRoundedRectangle` draws the border outside the rectangle, as raylib does. A texture drawn
  much smaller than it is needs mipmaps (`makeAvatarTexture`).
- Drawing at the size of the screen: clip with `beginClip` (virtual coordinates), not raylib's `BeginScissorMode`
  (pixels of the frame). The fonts keep the metrics of their sizes in the virtual screen (measure and draw at
  `fontSize(font)`, not `baseSize`); their glyphs are rasterized for the screen with FreeType (`rasterizeGlyphs`,
  `rasterizeFonts`) and put on whole pixels by `prefDrawTextCodepoint`, which takes over raylib's and raygui's text
  drawing. A font's texture changes with the scale, so never keep a copy of a `Font` (or an `r::Text`) across frames.
  The cards are made for their size on the screen (`scaledTexture`) and drawn with `drawFace`/`drawScaledTexture`.
  What is made for the last scales of the window is kept (`KeptScales`); a frame is drawn in the event of a resize,
  and while the window is dragged (`isResizing`) nothing new is made. The decks, the small cards and the game sounds
  come in packages after the first frame (`index.html.in`): draw a card's face only when `cardPackReady`.
- Text fields (use them for any new one) are `TextField`s. Every frame the form calls `editTextField(field,
  isPassword, isAllowed)` for the focused field; it takes the keys in the order they were typed (the browser's events,
  queued in `ctx().keyInputs`; raylib's `IsKeyPressed` loses keys between frames) and stops at a key of the form (Tab,
  Shift+Tab, Up, Down, Enter: `TextEdit::formKey`). `drawInputField` draws a field; a form without a focused field
  takes its keys with `takeFormKey()`. A field reads keys only when its window has the keyboard (`hasKeyboard(id)`);
  while one has the focus, the main loop runs on `requestAnimationFrame`.
- Windows: each one is a `WindowId` with one entry in `windowTable` (`client.cpp`: `isOpen`, `draw`, and optionally
  `rect`, `close` for Escape, `takesKeys`, `drag` by the title bar); a `static_assert` checks that every window has one.
  A window that opens goes on top. The mouse goes to the topmost open window under it, or to the scene when there is
  none, and a press stays with the surface it began on: `setGuiMouseTarget` locks raygui where its widgets don't own
  the mouse (`ownsMouse(id)` for each window in `drawWindows`, `sceneOwnsMouse()` for the scene), and custom controls
  ask `ownsMouse(id)` or `sceneOwnsMouse()` themselves. Escape closes the topmost window whose `close` closes it; keys
  go to the topmost open window that `takesKeys`. The decision panels at the table (bidding, whisting, how to play)
  aren't windows: they are part of the scene.

## Tools (`tools/`)

- `prefdata.py`: shared by the web tools: the protos (`load_protos`), the database opened read-only
  (`open_database`, `DATABASE_VERSIONS`), the season rules mirrored from `game_data.hpp`, and `DataView` (one read
  transaction per request).
- `prefbuff/server.py <db> [--host] [--port]`: signed-in viewers see their own and their friends' statistics;
  administrators see every player and all their games, and can switch between all players and friends only
  (`?scope=friends` on `api/me` and `api/users`, persisted in `localStorage`).
  Prefbuff keeps no data between requests except what the finished seasons give, so restart it after changing those
  with pref-cli. The page is in the language of the game (English, Ukrainian or Russian, see Cookies), and every text
  of it is an `L("English", "Ukrainian", "Russian")` of `index.html`, always in all three languages; the AI analysis
  is written in it too. Only subscribers can request AI analysis (`POST api/analysis`); the page requests it automatically
  for them. Analysis sends the player's stats to the Anthropic API with `ANTHROPIC_API_KEY` (the model is
  `PREFBUFF_ANALYSIS_MODEL`); without the key the request fails and the page shows no analysis. The client's Statistics
  button defaults to HTTPS `/prefbuff/` for a `wss` build and to port 8081 on the page's host for a `ws` build.
  Set `-DCMAKE_PREFBUFF_URL` when configuring a different Prefbuff address.
- `prefadmin/server.py <db> --game-server 127.0.0.1:<admin-port>` (port 9091 by default; `-h` lists the options):
  the admin tool. It reads the database (version 6 at least) and changes anything only through the admin API; without
  the game server it shows the history and answers everything else with 503. An administrator logs in with their game
  name and password. An announcement and the message of the maintenance are written in all three languages of the game
  (`LocalizedText`; the server refuses one that lacks a language), and the client shows the one it is in. The events
  and the log have the English one. Every POST needs the header `X-Prefadmin: 1` and the page's `Origin`. Its content
  security policy has a nonce, so the page can't use inline handlers; whatever players or administrators wrote goes
  through `esc()`.
- `prefnotify.py <db>` (`-h` lists the options): tells a Telegram chat what happens in the game, with the bot and the
  chat from the environment (`TELEGRAM_BOT_TOKEN`, `TELEGRAM_CHAT_ID`; its docstring has the setup).
  `scripts/deploy.sh` installs it as the optional service `preferans-prefnotify`, which runs only when
  `<deployment>/prefnotify.env` exists (asked for under sudo; more options of the tool go into its
  `PREFNOTIFY_OPTIONS` line) and never fails a deployment. It only reads the database, every `--poll` seconds when the
  data has changed, and tells what is new since it started: the events of `EVENT_CATEGORIES` (sign-ups, renames,
  deleted accounts, the server's starts, stops and maintenance), the sessions (a player is offline, and then
  online again, only after `--online-quiet` seconds without a connection, 3 minutes by default) and the games, which
  `user_games` has from their start. When it starts, it also tells the latest stop of the server of the last 10 minutes
  (`RESTART_WINDOW`) and the events after it: a deployment stops it before the server, and the server's start may be
  written before it watches again.
  A new `event_kind` that should be told goes into `EVENT_CATEGORIES` and `describe_event`; something that isn't in
  the database when it happens needs the server to write it first.
- `prefhttp.py <directory> [--host] [--port]` (127.0.0.1:8000 by default): serves the client's files for a local run
  (`run.sh` uses it) with `Cache-Control: no-cache`, as nginx does on the deployment. With `python3 -m http.server`,
  which doesn't send it, a tab that reloads after a new build may get the old client from the cache of the browser.
- `indexnow.py`: see Web pages under Rules for changes.
