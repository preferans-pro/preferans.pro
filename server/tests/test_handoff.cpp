TEST_CASE("a client of another build that is seated is told in the log", "[handoff]")
{
    auto test = TestServer{};
    test.server.buildId = "newbuild";
    addUser(test.server.shared.store.data, "anna");
    const auto log = LogCapture{};
    const auto told = [&] {
        return rng::count_if(log.lines(), [](const LogCapture::Line& line) {
            return line.message.contains("seated with a client of another build");
        });
    };
    // a client that can load itself anew is told to, and isn't seated
    auto& outdated = reconnectClient(test, "anna", "oldbuild");
    CHECK(outdated.session.id == 0);
    CHECK(told() == 0);
    // one of the build of the server
    auto& current = reconnectClient(test, "anna", "newbuild");
    CHECK(current.session.id != 0);
    CHECK(told() == 0);
    // one that doesn't tell its build (it can't load itself anew, or is of before the builds were told) is seated
    auto& silent = reconnectClient(test, "anna");
    CHECK(silent.session.id != 0);
    CHECK(told() == 1);
    // with the table it is seated at first, as every line about a table
    CHECK(rng::any_of(log.lines(), [&](const LogCapture::Line& line) {
        return loggedTableId(line.message) == silent.session.tableId
            and line.message.contains("client build: not told, server build: newbuild, login: token");
    }));
    test.run(test.server.shutdown());
}

