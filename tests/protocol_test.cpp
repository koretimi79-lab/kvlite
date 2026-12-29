#include <gtest/gtest.h>

#include "protocol.hpp"

TEST(Protocol, BasicCommands) {
    Store store({});
    EXPECT_EQ(execute(store, "SET name koretimi").text, "OK");
    EXPECT_EQ(execute(store, "GET name").text, "koretimi");
    EXPECT_EQ(execute(store, "SIZE").text, "1");
    EXPECT_EQ(execute(store, "DEL name").text, "OK");
    EXPECT_EQ(execute(store, "DEL name").text, "NIL");
    EXPECT_EQ(execute(store, "GET name").text, "NIL");
    EXPECT_EQ(execute(store, "PING").text, "PONG");
    EXPECT_EQ(execute(store, "COMPACT").text, "OK");
}

TEST(Protocol, ValuesMayContainSpacesOrBeEmpty) {
    Store store({});
    execute(store, "SET k two  words ");
    EXPECT_EQ(execute(store, "GET k").text, "two  words ");
    EXPECT_EQ(execute(store, "SET k ").text, "OK");
    EXPECT_EQ(execute(store, "GET k").text, "");
}

TEST(Protocol, AcceptsLowercaseAndWindowsLineEndings) {
    Store store({});
    EXPECT_EQ(execute(store, "set k v\r").text, "OK");
    EXPECT_EQ(execute(store, "get k\r").text, "v");
}

TEST(Protocol, BadInputGetsAnErrorReply) {
    Store store({});
    for (const char* line : {"", "\r", " ", "FLY me", "SET", "SET k", "SET  v", "GET", "GET a b",
                             "DEL", "DEL a b", "SETX a b", "GET \x01"}) {
        std::string reply = execute(store, line).text;
        if (std::string_view(line) == "GET \x01") EXPECT_EQ(reply, "NIL");
        else EXPECT_EQ(reply.substr(0, 4), "ERR ") << "input: '" << line << "'";
    }
    EXPECT_EQ(store.size(), 0u);
}

TEST(Protocol, OnlyQuitCloses) {
    Store store({});
    EXPECT_TRUE(execute(store, "QUIT").close);
    EXPECT_FALSE(execute(store, "nonsense").close);
}
