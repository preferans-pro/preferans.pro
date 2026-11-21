<div align="center">

<a href="https://preferans.pro"><img src="client/resources/images/title.png" width="50%"></a>

![Preferans](https://repository-images.githubusercontent.com/1111279870/c43d87f8-c852-40dd-8c5e-9e579ed8603b)

Web Multiplayer Card Game in C++
--------------------------------

</div>

The server is implemented using `Boost.Beast` (for `WebSocket`) and
`Boost.Asio` for networking, using `stdexec` for structured concurrency. The
client is compiled to `WebAssembly` via `Emscripten`, using `WebSockets` for
communication. Rendering is handled with `raylib`/`raylib-cpp`, and the GUI is
built with `raygui`. Both server and client use `Protobuf` for message
serialization. Voice communication between players is implemented using
`WebRTC`.

### Docker

```
git submodule update --init --recursive
xhost +local:docker
DOCKER_BUILDKIT=0 docker build --pull --tag preferans .
```

#### Linux

```
docker run --privileged -ti -e DISPLAY=$DISPLAY \
    -v /tmp/.X11-unix:/tmp/.X11-unix \
    -v $HOME:$HOME -w $PWD --network host --name preferans preferans
```

#### macOS

```
docker run --privileged -ti -e DISPLAY=host.docker.internal:0 \
    -v /tmp/.X11-unix:/tmp/.X11-unix \
    -v $HOME:$HOME -w $PWD -p 8000:8000 -p 8080:8080 -p 8081:8081 --name preferans preferans
```

### Build

```
./build.sh [<host>] [(ws | wss)] [<ws-port>] [(Debug | Release)]
```
Example:
```
./build.sh
```
Equivalent to:
```
./build.sh 0.0.0.0 ws 8080 Debug
```
For Release:
```
./build.sh preferans.pro wss 8080 Release
```

### Add User

```
cmake --build <build> --target pref-cli
./<build>/bin/pref-cli ./server/data/game.db add --user <name> <password>
```

### Add Friends

A player invites friends to their party (up to 3 players, who then play
together), and players see each other's stats in Prefbuff only if they are
friends. Friendship is mutual and can only be managed with `pref-cli`. A
player without a party finds a game with FIND MATCH, which seats solo players
together whoever they are.

```
./<build>/bin/pref-cli ./server/data/game.db add --friend <id> <friend-id>
./<build>/bin/pref-cli ./server/data/game.db show --friends <id>
./<build>/bin/pref-cli ./server/data/game.db remove --friend <id> <friend-id>
```

### Seasons

The rating (MMR) is counted per season. Starting a new season finishes the current one and everyone begins
from zero MMR again. Every player with 10 games in a finished season at least is in a league by their place: the
winner is Champion, then Diamond (the top 2%), Platinum (10%), Gold (30%), Silver (60%) and Bronze. The badge next
to the name is the league of the latest season the player was ranked in, with a crown for each season won.

```
./<build>/bin/pref-cli ./server/data/game.db add --season     # finish the current season, start a new one
./<build>/bin/pref-cli ./server/data/game.db show --seasons   # seasons with their standings and leagues
./<build>/bin/pref-cli ./server/data/game.db remove --season  # undo: merge the latest season into the previous one
```

### Run

```
./run.sh [<ip-address>] [<http-port>] [<ws-port>] \
    [--cert=<fullchain.pem> --key=<privkey.pem> --dh=<ssl-dhparams.pem>]
```
Example:
```
./run.sh
```
Equivalent to:
```
./run.sh 0.0.0.0 8000 8080
```
For Release:
* Obtain and install your TLS certificates using [Certbot Instructions | Certbot](https://certbot.eff.org/instructions?ws=nginx&os=pip) and [configure](server/config/preferans.pro) Nginx accordingly.
* Start the HTTPS server:
```
nginx
```
* Start the WebSocket and HTTP server:
```
nohup ./<build>/bin/server <ip-address> 8080 ./server/data/game.db \
    --admin-port=9090 \
    --cert=/path/to/fullchain.pem \
    --key=/path/to/privkey.pem \
    --dh=/path/to/ssl-dhparams.pem &
```
```
python3 ./tools/prefbuff/server.py ./server/data/game.db \
    --host 127.0.0.1 --port 8081  > prefbuff.log 2>&1 &
```
* Start Prefadmin, the admin web tool (served by Nginx at `/prefadmin/`). Its administrators are users of the game
  made so with `pref-cli <data> add --admin <id>` (with the server stopped), who log in with their name and password:
```
python3 ./tools/prefadmin/server.py ./server/data/game.db \
    --host 127.0.0.1 --port 9091 --game-server 127.0.0.1:9090 > prefadmin.log 2>&1 &
```

### Data

The data is an SQLite database (`./server/data/game.db`), created when it is missing. Back it up with
`sqlite3 ./server/data/game.db ".backup <copy>"`.

### Test

Requires a Debug build.

#### Catch2

```
cmake --build <build> --target test_server
./<build>/bin/test_server
```

#### Pytest

```
cmake --build <build> --target server pref-cli
./tests/run-tests.sh
```

#### Address Sanitizer

Also runs UBSan and LeakSan.

```
cmake -S server -B build-asan-server -GNinja -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON
cmake --build build-asan-server --target test_server server
./build-asan-server/bin/test_server
```

#### Thread Sanitizer

```
cmake -S server -B build-tsan-server -GNinja -DCMAKE_BUILD_TYPE=Debug -DENABLE_THREAD_SANITIZER=ON
cmake --build build-tsan-server --target test_server server
./build-tsan-server/bin/test_server
```

#### Benchmark

Hidden from the normal runs, so build it optimized. `many tables` seats the tables and plays a deal each;
`many full games` plays whole games.
```
cmake -S server -B build-bench-server -GNinja -DCMAKE_BUILD_TYPE=Debug "-DCMAKE_CXX_FLAGS_DEBUG=-O2 -g -DNDEBUG"
cmake --build build-bench-server --target test_server
./build-bench-server/bin/test_server "[.benchmark]"      # both
./build-bench-server/bin/test_server "many full games"   # one
```
The size is set by the environment: `PREF_BENCH_TABLES` (1024), `PREF_BENCH_GAMES` (games per table in
`many full games`, 2), `PREF_BENCH_HISTORY_GAMES` (1000), `PREF_BENCH_THREADS` (as many as the machine has).

Big run (about 10 minutes, under 3 GB of memory):
```
PREF_BENCH_TABLES=32768 PREF_BENCH_HISTORY_GAMES=100000 PREF_BENCH_GAMES=1 \
    ./build-bench-server/bin/test_server "many full games"
```

### Dependencies

* [boost.asio](https://www.boost.org/doc/libs/latest/doc/html/boost_asio.html)
* [boost.beast](https://www.boost.org/doc/libs/latest/libs/beast/doc/html/index.html)
* [botan](https://botan.randombit.net/)
* [cmake](https://cmake.org)
* [date](https://howardhinnant.github.io/date/date.html)
* [docopt](http://docopt.org/)
* [emscripten](https://emscripten.org)
* [fmt](https://fmt.dev)
* [gsl](https://github.com/microsoft/GSL)
* [openssl](https://www.openssl.org/)
* [protobuf](https://protobuf.dev)
* [range-v3](https://ericniebler.github.io/range-v3/)
* [raygui](https://github.com/raysan5/raygui)
* [raylib-cpp](https://robloach.github.io/raylib-cpp/)
* [raylib](https://www.raylib.com)
* [spdlog](https://gabime.github.io/spdlog/)
* [sqlite](https://sqlite.org) and [SQLiteCpp](https://github.com/SRombauts/SQLiteCpp)
* [stdexec](https://github.com/NVIDIA/stdexec)
* [wasm](https://webassembly.org)
* [webrtc](https://webrtc.org/)

### License

[![License: AGPL v3](https://img.shields.io/badge/License-AGPL_v3-blue.svg)](LICENSE)

The main source code of this project is licensed under AGPL-3.0-only.
Bundled assets keep their original licenses and are **not** covered by AGPL.

- **Cards**: atlas  - [CC0](client/resources/cards/atlas/LICENSE), poker - [Public Domain](client/resources/cards/poker/LICENSE), simple - [CC0](client/resources/cards/simple/LICENSE)
- **Fonts**: [DejaVu / Font Awesome Free (OFL)](client/resources/fonts/LICENSE)
- **Shell**: [MIT](client/resources/html/LICENSE)
- **Styles**: [zlib / AGPL-3.0-only](client/resources/styles/LICENSE)

© 2025 Oleksandr Kozlov — AGPL-3.0-only
