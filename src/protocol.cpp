#include "protocol.hpp"

#include <cctype>
#include <exception>

namespace {

// Removes and returns everything up to the first space. The space goes too.
std::string_view take_word(std::string_view& rest) {
    std::size_t space = rest.find(' ');
    std::string_view word = rest.substr(0, space);
    rest.remove_prefix(space == std::string_view::npos ? rest.size() : space + 1);
    return word;
}

std::string upper(std::string_view word) {
    std::string out(word);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

bool one_word(std::string_view s) {
    return !s.empty() && s.find(' ') == std::string_view::npos;
}

Reply run(Store& store, std::string_view line) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);  // telnet sends \r\n
    if (line.empty()) return {"ERR empty command"};

    std::string_view rest = line;
    const std::string command = upper(take_word(rest));

    if (command == "SET") {
        const std::size_t space = rest.find(' ');
        if (space == std::string_view::npos || space == 0) return {"ERR usage: SET key value"};
        store.set(std::string(rest.substr(0, space)), std::string(rest.substr(space + 1)));
        return {"OK"};
    }
    if (command == "GET") {
        if (!one_word(rest)) return {"ERR usage: GET key"};
        return {store.get(std::string(rest)).value_or("NIL")};
    }
    if (command == "DEL") {
        if (!one_word(rest)) return {"ERR usage: DEL key"};
        return {store.del(std::string(rest)) ? "OK" : "NIL"};
    }
    if (command == "SIZE") return {std::to_string(store.size())};
    if (command == "PING") return {"PONG"};
    if (command == "COMPACT") {
        store.compact();
        return {"OK"};
    }
    if (command == "QUIT") return {"BYE", true};
    return {"ERR unknown command"};
}

}  // namespace

Reply execute(Store& store, std::string_view line) {
    try {
        return run(store, line);
    } catch (const std::exception& e) {
        return {std::string("ERR ") + e.what()};
    }
}
