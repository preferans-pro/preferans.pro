# TODO

## Add sound feedback to UI controls

**What:** Play short sound effects when players activate buttons and other interactive controls.
Use distinct sounds where they help distinguish different actions.

## Try statically linked binaries

**What:** Try to build the server and pref-cli as fully static binaries, with no runtime dependencies (no shared
libraries of Boost, protobuf, absl, SQLite, Argon2, OpenSSL, fmt, spdlog or the C/C++ runtime), so a deployment needs
only the file. Find out which installed packages lack static libraries (and whether to build them from source), how
glibc's static linking (NSS, `getaddrinfo`) behaves or whether musl is needed, and check the result with `ldd` and
`file`, the Catch2 tests and pytest.

**Where:** `server/CMakeLists.txt` (`find_package` of the dependencies, the link options), `build.sh`.

## Showcase the game and Prefbuff on the landing pages

**What:** Add screenshots of the game and Prefbuff to the English, Ukrainian and Russian landing pages.
Explain what Prefbuff offers and link to it from each page.

**Where:** `client/web/`.
