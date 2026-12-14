export module semantics;
import std;
import engine;
import json;

export namespace semantics {
enum class level : std::uint8_t { error, warning, information, note, help };

struct diagnostic {
    std::string path{};
    std::uint64_t line{}, column{}, offset{}, end{};
    level severity{};
    std::string message{};
    friend auto operator==(const diagnostic&, const diagnostic&) -> bool = default;
};

struct definition {
    std::string linkage, path{};
    std::uint64_t offset{};
};

struct specialization {
    std::string origin, arguments, linkage;
};

struct occurrence {
    std::string path;
    std::uint64_t line{}, column{};
    std::string identity{}, name{}, type{}, role{};
    std::uint64_t offset{};
};

struct lines {
    std::uint64_t first{}, last{};
};

struct selection {
    std::string path;
    std::string name{};
    lines range{};
    bool emit{};
    std::string manifest{};
    std::optional<std::string> identity{};
};

using selected = engine::outcome<std::vector<occurrence>, diagnostic>;
struct matches {
    std::vector<std::string> identities{};
    std::vector<occurrence> occurrences{};
};
using resolution = engine::outcome<matches, diagnostic>;

inline auto declaration_offsets(std::span<const occurrence> symbols) -> std::map<std::string_view, std::vector<std::uint64_t>> {
    std::map<std::string_view, std::vector<std::uint64_t>> offsets;
    for (const auto& symbol : symbols)
        if (!symbol.path.empty() && symbol.role != "reference")
            offsets[symbol.path].push_back(symbol.offset);
    return offsets;
}

class symbol_index {
    using names = std::map<std::string_view, std::vector<std::string_view>>;
    std::map<std::string_view, names> named_;
    std::map<std::string_view, std::multimap<std::uint64_t, std::string_view>> lines_;
    std::map<std::string_view, std::vector<std::reference_wrapper<const occurrence>>> occurrences_;

public:
    template <class frontend, class facts> symbol_index(std::type_identity<frontend>, const facts& data) {
        const auto symbols = [&](const occurrence& item) {
            occurrences_[item.identity].push_back(std::cref(item));
            lines_[item.path].emplace(item.line, item.identity);
            auto& names = named_[item.path];
            names[item.name].push_back(item.identity);
            if constexpr (requires { frontend::matches(item.name, item.name); }) {
                const auto name = std::string_view{item.name};
                for (auto pos = name.find("::"); pos != name.npos; pos = name.find("::", pos + 2)) {
                    const auto suffix = name.substr(pos + 2);
                    if (frontend::matches(name, suffix))
                        names[suffix].push_back(item.identity);
                }
            }
        };
        if constexpr (requires { data.symbols(); })
            for (const auto& item : data.symbols())
                symbols(item);
        else
            for (const auto& item : data.symbols)
                symbols(item);
    }

    auto select(const selection& query) const -> matches {
        matches found;
        if (query.identity) {
            if (auto at = occurrences_.find(*query.identity); at != occurrences_.end())
                for (const auto& item : at->second)
                    found.occurrences.push_back(item.get());
            return found;
        }
        std::set<std::string_view> ids;
        if (!query.name.empty()) {
            if (auto path = named_.find(query.path); path != named_.end())
                if (auto at = path->second.find(query.name); at != path->second.end())
                    ids.insert_range(at->second);
        } else if (auto path = lines_.find(query.path); path != lines_.end()) {
            for (auto at = path->second.lower_bound(query.range.first); at != path->second.end() && at->first <= query.range.last; ++at)
                ids.insert(at->second);
        }
        for (auto id : ids)
            found.identities.emplace_back(id);
        return found;
    }
};

struct index_cache {
    std::shared_ptr<engine::resident<symbol_index>> index = std::make_shared<engine::resident<symbol_index>>();
    index_cache() = default;
    index_cache(const index_cache&) {}
    auto operator=(const index_cache&) -> index_cache& {
        index = std::make_shared<engine::resident<symbol_index>>();
        return *this;
    }
};

template <class frontend, class facts> auto select(const engine::outcome<facts, diagnostic>& checked, const selection& query) -> resolution {
    if (!checked.value)
        return {.diagnostics = checked.diagnostics};
    const auto index =
        checked.value->index.get().index->demand([&] { return std::make_shared<const symbol_index>(std::type_identity<frontend>{}, *checked.value); });
    resolution result{.value = index->select(query)};
    if (!query.identity)
        result.diagnostics = checked.diagnostics;
    return result;
}
}
