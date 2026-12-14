export module tools:locations;
import std;
import content;
import mnemonic;
import tool;

export namespace tools::locations {
enum class form : std::uint8_t { directory, glob, file, lines, symbol };

struct location {
    form kind;
    std::string path;
    std::uint64_t first = 0, last = 0;
    std::string symbol{};

    auto scope_ref() const -> std::string { return path + '#' + symbol; }
    auto spelled() const -> std::string {
        switch (kind) {
        case form::directory:
            return path.empty() ? std::string{"/"} : path + '/';
        case form::lines:
            return first == last ? std::format("{}:{}", path, first) : std::format("{}:{}-{}", path, first, last);
        case form::symbol:
            return scope_ref();
        default:
            return path;
        }
    }
    auto covers(std::string_view file) const -> bool {
        switch (kind) {
        case form::directory:
            return path.empty() || (file.starts_with(path) && file.size() > path.size() && file[path.size()] == '/');
        case form::glob:
            return content::glob(path, file);
        default:
            return file == path;
        }
    }
};

[[noreturn]] void refuse(std::string_view spelled, std::string_view why) {
    throw tool_error(error_code::invalid_argument, std::format("expected path {:?} to {}", spelled, why));
}

auto digits(std::string_view text) -> std::optional<std::uint64_t> {
    if (text.empty() || text.size() > 9 || !std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    std::uint64_t value = 0;
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

void check_segments(std::string_view spelled, std::string_view path) {
    if (path.starts_with('/'))
        refuse(spelled, "be relative to the project root");
    for (const auto segment : path | std::views::split('/')) {
        const auto name = std::string_view{segment};
        if (name.empty() || name == "." || name == "..")
            refuse(spelled, "have no empty, . or .. segments");
    }
}

auto parse(std::string_view spelled) -> location {
    auto text = spelled;
    if (text.empty() || text == "." || text == "/" || text == "./")
        return {.kind = form::directory, .path = {}};
    if (text.starts_with("./"))
        text.remove_prefix(2);
    if (const auto hash = text.find('#'); hash != std::string_view::npos) {
        const auto file = text.substr(0, hash), name = text.substr(hash + 1);
        if (file.empty() || name.empty())
            refuse(spelled, "name a file and a symbol, as in src/a.cpp#parse");
        check_segments(spelled, file);
        return {.kind = form::symbol, .path = std::string{file}, .symbol = std::string{name}};
    }
    if (text.ends_with('/')) {
        text.remove_suffix(1);
        check_segments(spelled, text);
        return {.kind = form::directory, .path = std::string{text}};
    }
    if (const auto colon = text.rfind(':'); colon != std::string_view::npos) {
        const auto range = text.substr(colon + 1);
        const auto dash = range.find('-');
        const auto first = digits(range.substr(0, dash));
        const auto last = dash == std::string_view::npos ? first : digits(range.substr(dash + 1));
        if (first && last) {
            if (*first == 0)
                refuse(spelled, "start at line 1 or later");
            if (*last < *first)
                refuse(spelled, std::format("end at line {} or later, not line {}", *first, *last));
            const auto file = text.substr(0, colon);
            check_segments(spelled, file);
            return {.kind = form::lines, .path = std::string{file}, .first = *first, .last = *last};
        }
    }
    check_segments(spelled, text);
    if (text.find_first_of("*?[") != std::string_view::npos)
        return {.kind = form::glob, .path = std::string{text}};
    return {.kind = form::file, .path = std::string{text}};
}

auto nearby(const std::vector<std::string>& known, std::string_view wanted, std::size_t most = 5) -> std::vector<std::string> {
    const auto name_of = [](std::string_view p) { return p.substr(p.rfind('/') + 1); };
    const auto name = name_of(wanted);
    const auto reach = std::max<std::size_t>(3, wanted.size() / 3);
    std::vector<std::pair<std::size_t, std::string_view>> ranked;
    for (const auto& path : known) {
        const auto score = name_of(path) == name ? 0 : mnemonic::distance(wanted, path) + 1;
        if (score <= reach + 1)
            ranked.emplace_back(score, path);
    }
    std::ranges::sort(ranked);
    std::vector<std::string> out;
    for (const auto& [_, path] : ranked | std::views::take(most))
        out.emplace_back(path);
    return out;
}
}
