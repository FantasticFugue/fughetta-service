import std;
import json;
import mcp;
import tools;
import codec;
import engine;
#include "decode.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    decoder::tool_call({reinterpret_cast<const char*>(data), size});
    return 0;
}
