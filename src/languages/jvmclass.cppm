module;
#include <zip.h>
// JVM class files: constant pools, attributes, nested JAR archives and
// generic signatures. Nothing here knows about readers or the protocol.
export module jvmclass;
import std;
import number;
import constants;
import content;
import json;
import records;

export namespace jvm {
struct bytes {
    std::string_view data;
    std::size_t position = 0;
    auto take(std::size_t count) -> std::string_view {
        if (position > data.size() || count > data.size() - position)
            throw std::invalid_argument("truncated JVM artifact");
        auto out = data.substr(position, count);
        position += count;
        return out;
    }
    auto u1() -> std::uint8_t { return static_cast<unsigned char>(take(1)[0]); }
    auto u2() -> std::uint16_t {
        auto a = u1();
        return (a << 8) | u1();
    }
    auto u4() -> std::uint32_t {
        auto a = u2();
        return (std::uint32_t{a} << 16) | u2();
    }
};
struct pool_entry {
    std::uint8_t tag = 0;
    std::string text;
    std::uint16_t first = 0, second = 0;
};
inline auto pool_text(std::string_view encoded) -> std::string {
    // CONSTANT_Utf8 stores modified UTF-8 (NUL and UTF-16 surrogates),
    // while the public records and their JSON transport use UTF-8.
    bytes input{encoded};
    std::string out;
    auto append = [&](std::uint32_t value) {
        if (value < 0x80)
            out += static_cast<char>(value);
        else if (value < 0x800) {
            out += static_cast<char>(0xc0 | (value >> 6));
            out += static_cast<char>(0x80 | (value & 63));
        } else if (value < 0x10000) {
            out += static_cast<char>(0xe0 | (value >> 12));
            out += static_cast<char>(0x80 | ((value >> 6) & 63));
            out += static_cast<char>(0x80 | (value & 63));
        } else {
            out += static_cast<char>(0xf0 | (value >> 18));
            out += static_cast<char>(0x80 | ((value >> 12) & 63));
            out += static_cast<char>(0x80 | ((value >> 6) & 63));
            out += static_cast<char>(0x80 | (value & 63));
        }
    };
    std::optional<std::uint32_t> high;
    while (input.position < input.data.size()) {
        std::uint32_t value = input.u1();
        unsigned remaining = 0;
        if ((value & 0xe0) == 0xc0) {
            remaining = 1;
            value &= 31;
        } else if ((value & 0xf0) == 0xe0) {
            remaining = 2;
            value &= 15;
        } else if (value >= 0x80)
            throw std::invalid_argument("invalid JVM modified UTF-8");
        while (remaining--) {
            const auto next = input.u1();
            if ((next & 0xc0) != 0x80)
                throw std::invalid_argument("invalid JVM modified UTF-8 continuation");
            value = (value << 6) | (next & 63);
        }
        if (high) {
            if (value >= 0xdc00 && value <= 0xdfff) {
                append(0x10000 + ((*high - 0xd800) << 10) + value - 0xdc00);
                high.reset();
                continue;
            }
            append(0xfffd);
            high.reset();
        }
        if (value >= 0xd800 && value <= 0xdbff)
            high = value;
        else
            append(value >= 0xdc00 && value <= 0xdfff ? 0xfffd : value);
    }
    if (high)
        append(0xfffd);
    return out;
}
struct annotation {
    std::string descriptor;
    bool visible = false;
    std::map<std::string, json::value, std::less<>> values{};
};
struct call {
    std::uint32_t offset = 0;
    std::string owner, name, descriptor;
    bool dynamic = false;
    std::uint8_t opcode = 0;
};
struct member {
    std::string name, descriptor, signature{};
    std::uint16_t flags = 0;
    bool method = false;
    std::optional<std::string> constant{};
    std::vector<call> calls{};
    std::map<std::uint32_t, std::uint32_t> lines{};
    std::vector<annotation> annotations{};
};
struct object {
    std::string name, parent{}, source{}, debug{};
    std::uint16_t flags = 0;
    std::vector<std::string> interfaces{};
    std::vector<member> members{};
    std::string entry{}, value{};
    std::string signature{};
    std::vector<annotation> annotations{};
};
inline auto read(std::string_view data) -> object {
    bytes in{data};
    if (in.u4() != 0xcafebabe)
        throw std::invalid_argument("artifact is not a JVM class");
    in.u2();
    in.u2();
    std::vector<pool_entry> pool(in.u2());
    for (std::size_t i = 1; i < pool.size(); ++i) {
        auto& p = pool[i];
        p.tag = in.u1();
        switch (p.tag) {
        case 1: {
            auto n = in.u2();
            p.text = pool_text(in.take(n));
            break;
        }
        case 3:
        case 4:
            p.text = std::to_string(in.u4());
            break;
        case 5:
        case 6: {
            const auto high = in.u4();
            p.text = std::to_string((std::uint64_t{high} << 32) | in.u4());
            ++i;
            break;
        }
        case 7:
        case 8:
        case 16:
        case 19:
        case 20:
            p.first = in.u2();
            break;
        case 9:
        case 10:
        case 11:
        case 12:
        case 17:
        case 18:
            p.first = in.u2();
            p.second = in.u2();
            break;
        case 15:
            p.first = in.u1();
            p.second = in.u2();
            break;
        default:
            throw std::invalid_argument("unknown JVM constant pool tag");
        }
    }
    auto utf = [&](std::uint16_t index) -> std::string {
        const auto& p = pool.at(index);
        if (p.tag != 1)
            throw std::invalid_argument("JVM name does not refer to UTF8");
        return p.text;
    };
    auto klass = [&](std::uint16_t index) -> std::string { return index ? utf(pool.at(index).first) : ""; };
    // JVMS 4.7.16.1: preserve the discriminant, including nested annotation
    // and array values, instead of flattening annotation text.
    auto annotation_value = [&](auto&& self, bytes& source, char tag) -> json::value {
        std::map<std::string, json::value, std::less<>> value{{"tag", std::string(1, tag)}};
        if (tag == '@') {
            value["descriptor"] = utf(source.u2());
            std::map<std::string, json::value, std::less<>> members;
            const auto count = source.u2();
            for (unsigned i = 0; i < count; ++i) {
                const auto name = utf(source.u2());
                members[name] = self(self, source, source.u1());
            }
            value["values"] = json::to_value(members);
        } else if (tag == '[') {
            std::vector<json::value> elements;
            const auto count = source.u2();
            for (unsigned i = 0; i < count; ++i)
                elements.push_back(self(self, source, source.u1()));
            value["elements"] = json::to_value(elements);
        } else if (tag == 'e') {
            value["descriptor"] = utf(source.u2());
            value["name"] = utf(source.u2());
        } else if (tag == 'c' || tag == 's')
            value["value"] = utf(source.u2());
        else {
            const auto& constant = pool.at(source.u2());
            const auto bits = std::stoull(constant.text);
            auto floating = [](auto number) {
                std::array<char, 64> buffer;
                const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), number);
                return std::string{buffer.data(), result.ptr};
            };
            switch (tag) {
            case 'B':
            case 'C':
            case 'S':
            case 'I':
                value["value"] = std::int64_t{std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(bits))};
                break;
            case 'J':
                value["value"] = std::bit_cast<std::int64_t>(bits);
                break;
            case 'Z':
                value["value"] = bits != 0;
                break;
            // Text retains NaN/infinity without producing invalid JSON numbers.
            case 'F':
                value["value"] = floating(std::bit_cast<float>(static_cast<std::uint32_t>(bits)));
                break;
            case 'D':
                value["value"] = floating(std::bit_cast<double>(bits));
                break;
            default:
                throw std::invalid_argument("invalid JVM annotation value tag");
            }
        }
        return json::to_value(value);
    };
    auto annotations = [&](bytes& source, bool visible, std::vector<annotation>& output) {
        const auto count = source.u2();
        for (unsigned i = 0; i < count; ++i) {
            annotation row{.descriptor = utf(source.u2()), .visible = visible};
            const auto members = source.u2();
            for (unsigned j = 0; j < members; ++j) {
                const auto name = utf(source.u2());
                row.values[name] = annotation_value(annotation_value, source, source.u1());
            }
            output.push_back(std::move(row));
        }
    };
    auto attributes = [&](bytes& source, auto&& consume) {
        auto count = source.u2();
        for (unsigned i = 0; i < count; ++i) {
            auto name = utf(source.u2());
            auto size = source.u4();
            bytes value{source.take(size)};
            consume(name, value);
        }
    };
    object out;
    out.flags = in.u2();
    out.name = klass(in.u2());
    out.parent = klass(in.u2());
    auto interfaces = in.u2();
    for (unsigned i = 0; i < interfaces; ++i)
        out.interfaces.push_back(klass(in.u2()));
    for (bool method : {false, true}) {
        auto count = in.u2();
        for (unsigned i = 0; i < count; ++i) {
            member m;
            m.method = method;
            m.flags = in.u2();
            m.name = utf(in.u2());
            m.descriptor = utf(in.u2());
            attributes(in, [&](const std::string& name, bytes& value) {
                if (name == "Signature")
                    m.signature = utf(value.u2());
                if (name == "RuntimeVisibleAnnotations" || name == "RuntimeInvisibleAnnotations")
                    annotations(value, name == "RuntimeVisibleAnnotations", m.annotations);
                if (name == "ConstantValue") {
                    const auto& constant = pool.at(value.u2());
                    m.constant = std::to_string(constant.tag) + ":" + (constant.tag == 8 ? utf(constant.first) : constant.text);
                }
                if (name != "Code")
                    return;
                value.u2();
                value.u2();
                auto size = value.u4();
                bytes code{value.take(size)};
                while (code.position < code.data.size()) {
                    auto offset = code.position;
                    auto op = code.u1();
                    if (op >= 0xb6 && op <= 0xba) {
                        const auto& ref = pool.at(code.u2());
                        const auto& signature = pool.at(ref.second);
                        m.calls.push_back({static_cast<std::uint32_t>(offset), op == 0xba ? "" : klass(ref.first), utf(signature.first), utf(signature.second),
                                           op == 0xba, op});
                        if (op == 0xb9 || op == 0xba)
                            code.take(2);
                    } else if (op == 0xaa || op == 0xab) {
                        code.take((4 - code.position % 4) % 4);
                        code.u4();
                        if (op == 0xaa) {
                            auto low = static_cast<std::int32_t>(code.u4()), high = static_cast<std::int32_t>(code.u4());
                            if (high < low)
                                throw std::invalid_argument("invalid JVM tableswitch");
                            code.take((static_cast<std::uint64_t>(std::int64_t{high} - low) + 1) * 4);
                        } else {
                            auto pairs = code.u4();
                            code.take(std::uint64_t{pairs} * 8);
                        }
                    } else if (op == 0xc4) {
                        auto widened = code.u1();
                        code.take(widened == 0x84 ? 4 : 2);
                    } else {
                        std::size_t count = 0;
                        if (op == 0x10 || op == 0x12 || (op >= 0x15 && op <= 0x19) || (op >= 0x36 && op <= 0x3a) || op == 0xa9 || op == 0xbc)
                            count = 1;
                        else if (op == 0x11 || op == 0x13 || op == 0x14 || op == 0x84 || (op >= 0x99 && op <= 0xa8) || (op >= 0xb2 && op <= 0xb5) ||
                                 op == 0xbb || op == 0xbd || op == 0xc0 || op == 0xc1 || op == 0xc6 || op == 0xc7)
                            count = 2;
                        else if (op == 0xc5)
                            count = 3;
                        else if (op == 0xc8 || op == 0xc9)
                            count = 4;
                        code.take(count);
                    }
                }
                auto exceptions = value.u2();
                value.take(std::size_t{exceptions} * 8);
                attributes(value, [&](const std::string& name, bytes& nested) {
                    if (name == "LineNumberTable") {
                        auto count = nested.u2();
                        for (unsigned i = 0; i < count; ++i) {
                            auto pc = nested.u2();
                            m.lines[pc] = nested.u2();
                        }
                    }
                });
            });
            out.members.push_back(std::move(m));
        }
    }
    attributes(in, [&](const std::string& name, bytes& value) {
        if (name == "SourceFile")
            out.source = utf(value.u2());
        else if (name == "SourceDebugExtension")
            out.debug = value.data;
        else if (name == "Signature")
            out.signature = utf(value.u2());
        else if (name == "RuntimeVisibleAnnotations" || name == "RuntimeInvisibleAnnotations")
            annotations(value, name == "RuntimeVisibleAnnotations", out.annotations);
    });
    out.entry = out.name + ".class";
    out.value = content::hash_of(data).str();
    return out;
}
} // namespace jvm

namespace jvm {
inline auto archive_classes(std::string_view data, unsigned release, const std::map<std::string, const object*, std::less<>>* previous,
                            std::uint64_t& remaining, bool allow_nested = true) -> std::vector<object> {
    auto parse = [&](std::string_view bytes) {
        const auto value = content::hash_of(bytes).str();
        if (previous)
            if (const auto found = previous->find(value); found != previous->end())
                return *found->second;
        return read(bytes);
    };
    std::vector<object> out;
    if (data.size() >= 4 && static_cast<unsigned char>(data[0]) == 0xca) {
        auto& parsed = out.emplace_back(parse(data));
        parsed.entry = parsed.name + ".class";
        return out;
    }
    zip_error_t error;
    zip_error_init(&error);
    struct error_guard {
        zip_error_t& error;
        ~error_guard() { zip_error_fini(&error); }
    } cleanup{error};
    std::unique_ptr<zip_source_t, decltype(&zip_source_free)> source{zip_source_buffer_create(data.data(), data.size(), 0, &error), zip_source_free};
    if (!source)
        throw std::invalid_argument(zip_error_strerror(&error));
    std::unique_ptr<zip_t, decltype(&zip_discard)> archive{zip_open_from_source(source.get(), ZIP_RDONLY, &error), zip_discard};
    if (!archive)
        throw std::invalid_argument(zip_error_strerror(&error));
    (void)source.release();
    const auto count = zip_get_num_entries(archive.get(), 0);
    if (count < 0)
        throw std::invalid_argument("invalid JVM archive directory");

    std::map<std::string, std::pair<unsigned, object>, std::less<>> selected;
    for (zip_int64_t i = 0; i < count; ++i) {
        zip_stat_t entry;
        zip_stat_init(&entry);
        if (zip_stat_index(archive.get(), i, ZIP_FL_ENC_RAW, &entry) != 0 || !(entry.valid & ZIP_STAT_NAME))
            throw std::invalid_argument("invalid JVM archive directory entry");
        const std::string physical_entry{entry.name};
        const auto nested = allow_nested && (physical_entry == "classes.jar" || (physical_entry.starts_with("libs/") && physical_entry.ends_with(".jar")));
        if (!nested && !physical_entry.ends_with(".class"))
            continue;
        constexpr auto required = ZIP_STAT_SIZE | ZIP_STAT_ENCRYPTION_METHOD | ZIP_STAT_COMP_METHOD;
        if ((entry.valid & required) != required || entry.encryption_method != ZIP_EM_NONE)
            throw std::invalid_argument("JVM archive entry is encrypted or missing metadata");
        if (entry.comp_method != ZIP_CM_STORE && entry.comp_method != ZIP_CM_DEFLATE)
            throw std::invalid_argument("unknown JVM archive compression method");

        auto name = std::string_view{physical_entry};
        unsigned version = 0;
        constexpr std::string_view prefix = "META-INF/versions/";
        if (name.starts_with(prefix)) {
            auto slash = name.find('/', prefix.size());
            if (slash == std::string::npos)
                continue;
            if (!release)
                throw std::invalid_argument("multi-release JAR requires an explicit java_release");
            const auto number = name.substr(prefix.size(), slash - prefix.size());
            const auto parsed = util::parse_number<unsigned>(number);
            if (!parsed)
                throw std::invalid_argument("invalid JAR release directory");
            version = *parsed;
            if (version > release)
                continue;
            name.remove_prefix(slash + 1);
        }
        if (auto found = selected.find(name); found != selected.end() && found->second.first > version)
            continue;
        if (entry.size > remaining)
            throw std::length_error("JVM archive data exceeds analysis budget");
        remaining -= entry.size;
        std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file{zip_fopen_index(archive.get(), i, 0), zip_fclose};
        if (!file)
            throw std::invalid_argument("cannot open JVM archive entry");
        std::string output(static_cast<std::size_t>(entry.size), '\0');
        for (std::size_t read = 0; read < output.size();) {
            const auto size = zip_fread(file.get(), output.data() + read, output.size() - read);
            if (size <= 0)
                throw std::invalid_argument("invalid compressed JVM archive entry");
            read += static_cast<std::size_t>(size);
        }
        char end;
        if (zip_fread(file.get(), &end, 1) != 0 || zip_fclose(file.release()) != 0)
            throw std::invalid_argument("invalid compressed JVM archive entry");
        if (nested) {
            for (auto& parsed : archive_classes(output, release, previous, remaining, false)) {
                parsed.entry = physical_entry + "!" + parsed.entry;
                out.push_back(std::move(parsed));
            }
            continue;
        }
        auto parsed = parse(output);
        parsed.entry = physical_entry;
        selected.insert_or_assign(std::string{name}, std::pair{version, std::move(parsed)});
    }
    for (auto& [_, entry] : selected)
        out.push_back(std::move(entry.second));
    std::ranges::sort(out, {}, &object::name);
    const auto duplicate = std::ranges::adjacent_find(out, {}, &object::name);
    if (duplicate != out.end())
        throw std::invalid_argument("duplicate JVM class in artifact: " + duplicate->name);
    return out;
}
} // namespace jvm

export namespace jvm {
inline auto classes(std::string_view data, unsigned release = 0, const std::map<std::string, const object*, std::less<>>* previous = nullptr)
    -> std::vector<object> {
    auto remaining = constants::semantic_object_bytes;
    return archive_classes(data, release, previous, remaining);
}
} // namespace jvm

export namespace jvm {
// Class signatures use scoped type variables, parameterized owners and
// wildcard bounds. IDs include the declaring class so T in unrelated
// classes never aliases the same record.
struct class_signature {
    std::string_view input;
    std::string owner;
    std::map<std::string, semantic::records::type, std::less<>>& types;
    std::size_t at = 0;

    auto peek() const -> char { return at < input.size() ? input[at] : '\0'; }
    void take(char expected) {
        if (peek() != expected)
            throw std::invalid_argument("invalid JVM class Signature");
        ++at;
    }
    auto save(semantic::records::type row, std::size_t begin) -> std::string {
        row.id = owner + ":signature:" + std::string{input.substr(begin, at - begin)};
        row.domain = "jvm";
        auto id = row.id;
        types.try_emplace(id, std::move(row));
        return id;
    }
    auto type() -> std::string {
        const auto begin = at;
        const auto code = peek();
        if (!code)
            throw std::invalid_argument("truncated JVM class Signature");
        ++at;
        semantic::records::type row;
        if (code == 'T') {
            const auto end = input.find(';', at);
            if (end == std::string_view::npos)
                throw std::invalid_argument("unterminated JVM type variable");
            row.kind = semantic::type_kind::make<"parameter">();
            row.name = std::string{input.substr(at, end - at)};
            row.binder = owner;
            at = end + 1;
        } else if (code == '[') {
            row.kind = semantic::type_kind::make<"array">();
            row.arguments = {type()};
        } else if (code == 'L') {
            std::string name;
            std::optional<std::string> enclosing;
            for (;;) {
                const auto start = at;
                while (peek() && peek() != '<' && peek() != '.' && peek() != ';')
                    ++at;
                if (at == start)
                    throw std::invalid_argument("missing JVM class Signature name");
                if (!name.empty())
                    name += '$';
                name += input.substr(start, at - start);
                row = {};
                row.kind = semantic::type_kind::make<"named">();
                row.name = name;
                row.declaration = name;
                if (enclosing)
                    row.elements.push_back(*enclosing);
                if (peek() == '<') {
                    ++at;
                    row.kind = semantic::type_kind::make<"application">();
                    while (peek() != '>') {
                        const auto argument = at;
                        if (peek() == '*' || peek() == '+' || peek() == '-') {
                            const auto variance = input[at++];
                            semantic::records::type wildcard;
                            wildcard.kind = semantic::type_kind::make<"parameter">();
                            wildcard.qualifiers = {"wildcard"};
                            if (variance == '+')
                                wildcard.upper_bound = type();
                            else if (variance == '-')
                                wildcard.lower_bound = type();
                            row.arguments.push_back(save(std::move(wildcard), argument));
                        } else
                            row.arguments.push_back(type());
                    }
                    take('>');
                }
                if (peek() != '.')
                    break;
                enclosing = save(row, begin);
                ++at;
            }
            take(';');
        } else {
            static const std::map<char, std::string> names{{'Z', "boolean"}, {'B', "byte"}, {'C', "char"},  {'S', "short"},
                                                           {'I', "int"},     {'J', "long"}, {'F', "float"}, {'D', "double"}};
            const auto found = names.find(code);
            if (found == names.end())
                throw std::invalid_argument("invalid JVM class Signature type");
            row.kind = semantic::type_kind::make<"primitive">();
            row.name = found->second;
        }
        return save(std::move(row), begin);
    }
    auto parse() -> std::string {
        semantic::records::type declared{
            .id = owner + ":signature", .domain = "jvm", .kind = semantic::type_kind::make<"named">(), .name = owner, .declaration = owner};
        if (peek() == '<') {
            ++at;
            while (peek() != '>') {
                const auto end = input.find(':', at);
                if (end == std::string_view::npos)
                    throw std::invalid_argument("missing JVM type parameter bound");
                auto name = std::string{input.substr(at, end - at)};
                at = end;
                const auto id = owner + ":signature:T" + name + ";";
                semantic::records::type parameter{.id = id,
                                                  .domain = "jvm",
                                                  .kind = semantic::type_kind::make<"parameter">(),
                                                  .name = name,
                                                  .binder = owner,
                                                  .parameter_index = declared.type_parameters.size()};
                take(':');
                if (peek() != ':' && peek() != '>')
                    parameter.constraints.push_back(type());
                while (peek() == ':') {
                    ++at;
                    parameter.constraints.push_back(type());
                }
                types.insert_or_assign(id, std::move(parameter));
                declared.type_parameters.push_back(id);
            }
            take('>');
        }
        do {
            declared.constraints.push_back(type());
        } while (at < input.size());
        auto id = declared.id;
        types.emplace(id, std::move(declared));
        return id;
    }
};
} // namespace jvm
