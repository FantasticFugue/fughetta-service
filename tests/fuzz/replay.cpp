import launch;
import mcp;
import tools;
import codec;
import engine;
#include "decode.hpp"

int main(int argc, char** argv) try {
    test::require(argc == 3, "usage: decoder-replay-test <mcp|event|causal> <input>");
    const auto input = test::slurp(argv[2]);
    const std::string_view kind{argv[1]};
    if (kind == "mcp")
        decoder::tool_call(input);
    else if (kind == "event")
        decoder::event(input);
    else if (kind == "causal")
        decoder::causal(input);
    else
        throw std::invalid_argument("unknown decoder");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
