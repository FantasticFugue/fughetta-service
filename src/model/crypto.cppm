module codec;
import content;
import sodium;
import std;

namespace nodes {
auto random_bytes(std::size_t n) -> std::string {
    content::initialize_sodium();
    std::string out(n, '\0');
    randombytes_buf(out.data(), out.size());
    return out;
}

auto digest_of(std::string_view bytes) -> std::string { return content::hash_of(bytes).str(); }
}
