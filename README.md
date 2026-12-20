<div align="center">

<a href="https://preferans.pro"><img src="client/resources/images/title.png" width="50%"></a>

![Preferans](https://repository-images.githubusercontent.com/1111279870/c43d87f8-c852-40dd-8c5e-9e579ed8603b)

Web Multiplayer Card Game in C++
--------------------------------

**[Play Preferans online](https://preferans.pro/en/)** ·
**[Играть в преферанс онлайн](https://preferans.pro/ru/)** ·
**[Грати в преферанс онлайн](https://preferans.pro/ua/)**

</div>

### Play

[Preferans Pro](https://preferans.pro/) is the classic Preferans card game (Sochi rules, a pool of 10), free to
play online with nothing to download. Play with friends at tables of three or four, find opponents by matchmaking or
practice with bots, climb the seasonal leagues and look through the statistics of your games and deals. The game is in
English, Ukrainian and Russian.

| | English | Українська | Русский |
|---|---|---|---|
| About the game | [Preferans online](https://preferans.pro/en/) | [Преферанс онлайн](https://preferans.pro/ua/) | [Преферанс онлайн](https://preferans.pro/ru/) |
| Rules | [Preferans rules](https://preferans.pro/en/rules/) | [Правила преферансу](https://preferans.pro/ua/rules/) | [Правила преферанса](https://preferans.pro/ru/rules/) |

**Преферанс онлайн бесплатно**: классическая сочинка до 10 на троих или четверых с друзьями, подбор соперников, боты,
сезонные лиги и подробная статистика партий и сдач. Без скачивания и установки.

### About the code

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
./build.sh [(Release | Debug | Bench | ASan | TSan | Dev)] [<host>] [(ws | wss)] [<ws-port>]
```
Example:
```
./build.sh
```
Equivalent to:
```
./build.sh Debug 0.0.0.0 ws 8080
```

Use `./build.sh Dev` to build `Debug`, `Bench`, `ASan` and `TSan` in sequence.

For Release:
```
./build.sh Release preferans.pro wss 8080
```

### Add User

Requires a Debug build.

```
./build-dbg-server/bin/pref-cli server/data/game.db add --user <name> <password>
```

### Run

```
./run.sh [<ip-address>] [<http-port>] [<ws-port>] [<prefbuff-port>] [<admin-api-port>] \
    [<prefadmin-port>] [<fullchain.pem> <privkey.pem> <ssl-dhparams.pem>]
```
Example:
```
./run.sh
```
Equivalent to:
```
./run.sh 0.0.0.0 8000 8080 8081 9090 9091
```

### Deploy on Ubuntu 24.04

Use `scripts/deploy.sh` from the build host. It deploys the static game server
and the Python tools as native systemd services. New VPSes do not need Docker.

```sh
# First release on a clean VPS with DNS and SSH/sudo access ready
./scripts/deploy.sh --domain preferans.pro --email admin@example.com user@vps

# Subsequent releases (repeat --domain if you changed it)
./scripts/deploy.sh user@vps
```

The VPS must accept connections on ports 80, 443 and 8080. Ports 8081, 9090 and
9091 stay on loopback. Updates preserve the existing database and take a
verified backup before starting the new release. Clean restarts and routine
deployments save and restore active parties and games, and open browser tabs
automatically reload onto a new client build and continue playing.

The first deployment (or the first update of an older installation) needs
interactive sudo to configure the host. After that, the deployment user
manages releases and backups without root. A sudoers rule permits only
starting and stopping the Preferans services without a password.
Use `--provision` if you need to reapply the system configuration.

Prefnotify (`tools/prefnotify.py`) tells a Telegram chat when a player signs
up or comes online, a game starts, or the server starts or stops. A run under
sudo asks for its bot token (from @BotFather) and chat ID, both optional, and
keeps them in `prefnotify.env` in the deployment directory; without that file
the service is installed but does not run. An installation made before
Prefnotify asks for sudo once on its next deployment to add the service.

To retest provisioning on a dedicated test VPS, use
`./scripts/deploy.sh --reset user@vps`. It asks for confirmation, takes the site
offline, archives the installation and certificate under `/var/backups`, and
purges the Preferans web and certificate packages. It leaves SSH and Ubuntu
running. Deploy again with `--email` to test certificate issuance, then deploy
once more to test the passwordless update.

### Test

Requires a Debug build.

#### Catch2

```
./build-dbg-server/bin/test_server
```

#### Pytest

```
./tests/run-tests.sh
```

#### Address Sanitizer

Also runs UBSan and LeakSan.

```
./build.sh ASan
./build-asan-server/bin/test_server
```

#### Thread Sanitizer

```
./build.sh TSan
./build-tsan-server/bin/test_server
```

#### Benchmark

Hidden from the normal runs, so build it optimized. `many tables` seats the tables and plays a deal each;
`many full games` plays whole games.

Build the benchmark executable:
```
./build.sh Bench
```
Run both benchmarks:
```
./build-bench-server/bin/test_server "[.benchmark]"
```
Or run either benchmark separately:
```
./build-bench-server/bin/test_server "many full games"
./build-bench-server/bin/test_server "many tables"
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
- **Avatars**: [Public Domain](client/resources/avatars/LICENCE)
- **Emoji**: [Noto Color Emoji (OFL)](client/resources/emoji/LICENSE)
- **Fonts**: [DejaVu / Font Awesome Free (OFL)](client/resources/fonts/LICENSE)
- **Shell**: [MIT](client/resources/html/LICENSE)
- **Sounds**: [CC0 (Signature Sounds and Kenney)](client/resources/sounds/LICENSE)
- **Styles**: [zlib / AGPL-3.0-only](client/resources/styles/LICENSE)

© 2025 Oleksandr Kozlov — AGPL-3.0-only
