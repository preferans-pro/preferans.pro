# TODO

## Play cards on mouse release

**What:** When the player presses the mouse button on a card, wait until they release it to play. Play the card
under the pointer at release, even if it is a different card from the one they pressed. If the pointer is not over
any card at release, cancel without playing a card.

**Where:** `client/src/client.cpp`.

## Try statically linked binaries

**What:** Try to build the server and pref-cli as fully static binaries, with no runtime dependencies (no shared
libraries of Boost, protobuf, absl, SQLite, Argon2, OpenSSL, fmt, spdlog or the C/C++ runtime), so a deployment needs
only the file. Find out which installed packages lack static libraries (and whether to build them from source), how
glibc's static linking (NSS, `getaddrinfo`) behaves or whether musl is needed, and check the result with `ldd` and
`file`, the Catch2 tests and pytest.

**Where:** `server/CMakeLists.txt` (`find_package` of the dependencies, the link options), `build.sh`.
