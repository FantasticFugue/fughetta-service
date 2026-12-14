module;
#include <stdint.h>

export module compiler:bridge;
import std;
export import semantics;

namespace compiler {
enum class entry : uint8_t { absent, file, directory };
enum class product : uint8_t { interface_data, snapshot, object, error };

struct input {
    entry kind{};
    std::string_view bytes{};
};

struct location {
    std::string_view path{};
    uint32_t line{}, column{}, offset{};
};

struct request {
    std::span<const std::string> arguments{};
    std::string_view path{};
    bool interface_unit{}, emit{}, snapshot{}, index_symbols{}, building_preamble{};
    uint32_t preamble_bytes{};
};

struct session;
struct fragments;
auto output_fragments(session& sink) -> fragments&;
void partition(std::string_view bitcode, fragments& result);
export struct encoder;
export auto serialize(const encoder& unit) -> std::string;
void fragment(fragments& result, std::string_view linkage, std::string_view ir, std::shared_ptr<const encoder> encode);
void defines(fragments& result, std::string_view name);
void reject(fragments& result, std::string_view message);
void lookup(session& sink, std::string_view snapshot, std::string_view name);
struct instantiation;
using deferred = std::shared_ptr<instantiation>;
void constrain(session& sink, std::string_view snapshot, std::string_view name, std::string_view arguments, deferred& definition);
void instantiate(deferred pending);
struct emission;
void opened(session& sink, std::string_view path);
auto load(session& sink, std::string_view path) -> input;
void diagnose(session& sink, location at, uint32_t begin, uint32_t end, semantics::level severity, std::string_view message);
void reference(session& sink, std::string_view path, uint32_t offset);
void define(session& sink, std::string_view linkage, location at);
void occurrence(session& sink, location at, std::string_view usr, std::string_view name, std::string_view type, std::string_view role);
void write(session& sink, product kind, std::string_view bytes);
void write(emission& sink, product kind, std::string_view bytes);
void generate(std::string_view bitcode, emission& result);
void external(emission& result, std::string_view name);
void archive(std::string_view path, std::span<const std::string_view> objects, emission& result);
auto compile(session& sink, request job) -> bool;
}
