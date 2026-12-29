#pragma once
#include <string>
#include <string_view>

#include "store.hpp"

struct Reply {
    std::string text;    // without the newline
    bool close = false;  // true after QUIT
};

// Runs one command line (without its newline) against the store. Never throws
// for bad input or a failed write: the reply starts with "ERR" instead.
Reply execute(Store& store, std::string_view line);
