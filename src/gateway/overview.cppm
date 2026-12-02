export module overview;
import std;
import json;
import markdown;

export namespace overview {
struct anchor {
    std::string project, path;
    std::uint64_t line = 0, column = 0;
    std::string name;
    std::optional<std::string> context{};
    auto operator<=>(const anchor&) const = default;
};
struct bounds {
    anchor first, last;

    static auto location(const anchor& value) { return std::tie(value.project, value.path, value.line, value.column, value.name); }
    auto ordered() const -> bool {
        return location(first) < location(last) || (location(first) == location(last) && (!first.context || !last.context || first.context <= last.context));
    }
    auto contains(const anchor& value) const -> bool {
        const auto at = location(value);
        const auto context = value.context ? std::string_view{*value.context} : std::string_view{};
        return (location(first) < at || (location(first) == at && (!first.context || *first.context <= context))) &&
               (at < location(last) || (at == location(last) && (!last.context || context <= *last.context)));
    }
};

namespace detail {
auto field(const json::value& row, std::string_view name) -> const json::value& {
    static const json::value empty;
    if (const auto* object = std::get_if<json::object>(&row.get()))
        if (const auto found = object->find(name); found != object->end())
            return found->second;
    return empty;
}
auto text(const json::value& row, std::string_view name) -> std::string_view {
    const auto* value = std::get_if<std::string>(&field(row, name).get());
    return value ? std::string_view{*value} : std::string_view{};
}
auto number(const json::value& row, std::string_view name) -> std::uint64_t {
    const auto& value = field(row, name).get();
    if (const auto* v = std::get_if<std::uint64_t>(&value))
        return *v;
    if (const auto* v = std::get_if<std::int64_t>(&value); v && *v > 0)
        return static_cast<std::uint64_t>(*v);
    return 0;
}
auto rows(const json::value& row, std::string_view name) -> const json::array& {
    static const json::array empty;
    const auto* values = std::get_if<json::array>(&field(row, name).get());
    return values ? *values : empty;
}
auto rows(json::object& row, std::string_view name) -> json::array* {
    const auto f = row.find(name);
    return f == row.end() ? nullptr : std::get_if<json::array>(&f->second.get());
}
auto coordinate(const json::value& location, std::string_view fallback) -> anchor {
    auto project = text(location, "project");
    auto path = text(field(location, "source"), "path");
    if (path.empty())
        path = text(field(location, "artifact"), "path");
    const auto& position = field(location, "position");
    return {std::string{project.empty() ? fallback : project}, std::string{path}, number(position, "line"), number(position, "column"), {}};
}
auto item_location(const json::value& row) -> const json::value* {
    for (auto field : {"definitions", "declarations"})
        if (const auto& locations = rows(row, field); !locations.empty())
            return &locations.front();
    return nullptr;
}
struct facts {
    std::map<std::string_view, const json::value*, std::less<>> locations;
    std::map<std::string_view, const json::value*, std::less<>> relations;
    std::map<std::string_view, std::string_view, std::less<>> names, callers;

    void add(const json::value& evidence) {
        for (const auto& row : rows(evidence, "items")) {
            const auto id = text(row, "symbol_id");
            names.try_emplace(id, text(row, "name"));
            if (const auto* location = item_location(row))
                locations.try_emplace(id, location);
        }
        for (const auto& row : rows(evidence, "symbols")) {
            const auto name = text(row, "qualified_name");
            if (!name.empty())
                names.insert_or_assign(text(row, "id"), name);
        }
        for (auto field : {"references", "occurrences"})
            for (const auto& row : rows(evidence, field))
                locations.try_emplace(text(row, "id"), &detail::field(row, "location"));
        for (const auto& row : rows(evidence, "references"))
            callers.try_emplace(text(row, "id"), text(row, "from"));
        for (const auto& row : rows(evidence, "relations")) {
            const auto id = text(row, "id");
            callers.try_emplace(id, text(row, "from"));
            relations.try_emplace(id, &row);
        }
    }
    auto at(std::string_view id) const -> const json::value* {
        const auto found = locations.find(id);
        if (found != locations.end())
            return found->second;
        if (const auto relation = relations.find(id); relation != relations.end()) {
            const auto& row = *relation->second;
            for (const auto link : {"reference", "occurrence"})
                if (const auto source = locations.find(text(row, link)); source != locations.end())
                    return source->second;
            const auto& origin = detail::field(detail::field(row, "ownership"), "origin");
            const auto& location = detail::field(origin, "location");
            if (std::holds_alternative<json::object>(location.get()))
                return &location;
        }
        return nullptr;
    }
    auto name(std::string_view id) const -> std::string_view {
        const auto found = names.find(id);
        return found == names.end() ? std::string_view{} : found->second;
    }
};
auto row_anchor(std::string_view kind, const json::value& row, const facts& index, std::string_view project) -> anchor {
    const json::value* location = &field(row, "location");
    auto name = text(row, "name");
    if (kind == "items")
        location = item_location(row);
    else if (kind == "diagnostics")
        name = text(row, "code");
    else if (kind == "references")
        name = index.name(text(row, "from"));
    else if (kind == "relations") {
        location = index.at(text(row, "id"));
        if (!location)
            location = index.at(text(row, "from"));
        name = index.name(text(row, "from"));
    } else if (kind == "impact") {
        const auto& steps = rows(row, "steps");
        const auto target = text(field(row, "target"), "symbol_id");
        const auto evidence = steps.empty() ? std::string_view{} : text(steps.back(), "evidence");
        location = index.at(evidence);
        if (!location)
            location = index.at(target);
        const auto caller = index.callers.find(evidence);
        name = index.name(caller == index.callers.end() || caller->second.empty() ? target : caller->second);
    } else if (kind == "changes" || kind == "duplicate_types" || kind == "degraded_types") {
        const auto subject = text(field(row, "subject"), "symbol_id");
        if (const auto* origin = index.at(subject); origin && !std::holds_alternative<json::object>(location->get()))
            location = origin;
        if (name.empty())
            name = index.name(subject);
    } else if (kind == "reanalysis") {
        const auto& unit = field(row, "unit");
        auto owner = text(unit, "project");
        auto path = text(unit, "kind") == "file" ? text(unit, "name") : std::string_view{};
        for (const auto& input : rows(row, "inputs"))
            if (text(input, "kind") == "file") {
                path = text(input, "name");
                break;
            }
        return {std::string{owner.empty() ? project : owner}, std::string{path}, 0, 0, std::string{text(unit, "name")}};
    } else if (kind == "topology") {
        const auto& modules = rows(row, "modules");
        if (!modules.empty()) {
            const auto& module = modules.front();
            return {std::string{text(module, "project")}, std::string{text(module, "file")}, 0, 0, std::string{text(module, "name")}};
        }
    }
    auto value = location ? coordinate(*location, project) : anchor{.project = std::string{project}, .path = {}, .name = {}};
    value.name = name;
    auto context = text(row, "context");
    if (context.empty())
        context = text(field(row, "ownership"), "context");
    if (context.empty())
        context = text(field(row, "target"), "context");
    if (context.empty())
        context = text(field(row, "subject"), "context");
    if (!context.empty())
        value.context = context;
    return value;
}
struct endpoints {
    std::set<std::string, std::less<>> symbols, evidence;

    void add(const json::value& row) {
        auto insert = [](auto& to, std::string_view id) {
            if (!id.empty())
                to.emplace(id);
        };
        for (auto field : {"symbol_id", "symbol", "from", "to", "target", "semantic_owner"})
            insert(symbols, text(row, field));
        for (auto field : {"subject", "target", "seed", "from", "to"})
            insert(symbols, text(detail::field(row, field), "symbol_id"));
        for (auto field : {"id", "reference", "occurrence", "evidence"})
            insert(evidence, text(row, field));
        for (const auto& step : rows(row, "steps"))
            add(step);
        for (const auto& candidate : rows(row, "candidates"))
            if (const auto* id = std::get_if<std::string>(&candidate.get()))
                insert(symbols, *id);
    }
    void prune(json::object& result, std::string_view primary) const {
        auto origins = evidence;
        if (auto* relations = rows(result, "relations"))
            for (const auto& row : *relations)
                if (evidence.contains(text(row, "id"))) {
                    origins.emplace(text(row, "reference"));
                    origins.emplace(text(row, "occurrence"));
                }
        auto remove = [&](std::string_view field, auto relevant) {
            if (field != primary)
                if (auto* values = rows(result, field))
                    std::erase_if(*values, [&](const auto& row) { return !relevant(row); });
        };
        remove("items", [&](const auto& row) { return symbols.contains(text(row, "symbol_id")); });
        remove("symbols", [&](const auto& row) { return symbols.contains(text(row, "id")); });
        remove("occurrences", [&](const auto& row) { return origins.contains(text(row, "id")) || symbols.contains(text(row, "symbol")); });
        remove("references", [&](const auto& row) { return origins.contains(text(row, "id")); });
        remove("relations", [&](const auto& row) { return evidence.contains(text(row, "id")); });
        remove("scopes", [&](const auto& row) { return symbols.contains(text(row, "semantic_owner")); });
    }
};

inline constexpr std::array<std::string_view, 17> detail_fields{
    "items",        "symbols", "types",       "producers", "consumers",  "references",        "relations",      "occurrences",
    "typed_ranges", "scopes",  "diagnostics", "impact",    "comparison", "artifact_receipts", "shard_receipts",
};

using distribution = std::map<anchor, std::uint64_t>;

void restrict_coverage(json::value& result, std::string_view project, const bounds& range) {
    auto& root = std::get<json::object>(result.get());
    const auto field = root.find("coverage");
    if (field == root.end())
        return;
    auto& coverage = std::get<json::object>(field->second.get());
    json::array projects;
    for (const auto& snapshot : rows(result, "snapshots"))
        projects.emplace_back(text(snapshot, "project"));
    if (projects.empty())
        projects.emplace_back(project);
    const auto lower = std::tie(range.first.project, range.first.path);
    const auto upper = std::tie(range.last.project, range.last.path);
    const bool single_file = lower == upper && !range.first.path.empty();
    const bool single_context = bounds::location(range.first) == bounds::location(range.last) && range.first.context && !range.first.context->empty() &&
                                range.first.context == range.last.context;
    const auto restrict = [&](json::array& scopes, bool missing) {
        json::array clipped;
        for (auto& row : scopes) {
            const auto& extent = missing ? detail::field(row, "scope") : row;
            const auto& owners = rows(extent, "projects");
            const auto& files = rows(extent, "files");
            const auto& contexts = rows(extent, "contexts");
            if (single_context && !contexts.empty() && !std::ranges::contains(contexts, json::value{*range.first.context}))
                continue;
            for (const auto& owner : owners.empty() ? projects : owners) {
                const auto& name = std::get<std::string>(owner.get());
                if (name < range.first.project || range.last.project < name)
                    continue;
                json::array selected;
                for (const auto& file : files) {
                    const auto pair = std::tie(name, std::get<std::string>(file.get()));
                    if (lower <= pair && pair <= upper)
                        selected.push_back(file);
                }
                if (!files.empty() && selected.empty())
                    continue;
                if (single_file && missing && std::ranges::contains(rows(row, "excluded_files"), json::value{range.first.path}))
                    continue;
                if (single_file && files.empty())
                    selected.emplace_back(range.first.path);
                auto narrowed = row;
                auto& object = std::get<json::object>(narrowed.get());
                auto& scope = missing ? std::get<json::object>(object["scope"].get()) : object;
                scope["projects"] = json::array{owner};
                scope["files"] = std::move(selected);
                if (single_context)
                    scope["contexts"] = json::array{*range.first.context};
                clipped.push_back(std::move(narrowed));
            }
        }
        scopes = std::move(clipped);
    };
    if (auto* available = rows(coverage, "available"))
        restrict(*available, false);
    if (auto* missing = rows(coverage, "missing"); missing && !missing->empty()) {
        restrict(*missing, true);
        if (missing->empty() && text(result, "status") == "partial" && text(result, "code").empty()) {
            root["status"] = "complete";
            root["stale"] = false;
        }
    }
}

auto collect(json::value& result, std::string_view project, std::string_view primary, const std::optional<bounds>& range) -> distribution {
    auto& root = std::get<json::object>(result.get());
    distribution counts;
    const auto field = text(result, "status") == "ambiguous" ? std::string_view{"items"} : primary;
    facts common;
    std::map<std::string_view, facts, std::less<>> by_revision;
    if (field == "references" || field == "relations" || field == "impact") {
        common.add(result);
        for (const auto& evidence : rows(detail::field(result, "comparison"), "evidence")) {
            common.add(evidence);
            by_revision[text(evidence, "view")].add(evidence);
        }
    }
    endpoints kept;
    std::vector<std::pair<json::array*, std::vector<bool>>> filters;
    auto scan = [&](json::object& object, std::string_view name) {
        if (auto* records = rows(object, name)) {
            std::vector<bool> keep;
            if (range)
                keep.reserve(records->size());
            for (const auto& record : *records) {
                const auto index = by_revision.find(text(record, "view"));
                auto key = row_anchor(name, record, index == by_revision.end() ? common : index->second, project);
                const bool include = !range || range->contains(key);
                if (range)
                    keep.push_back(include);
                if (include) {
                    ++counts[std::move(key)];
                    if (range)
                        kept.add(record);
                }
            }
            if (range)
                filters.emplace_back(records, std::move(keep));
        }
    };
    scan(root, field);
    json::object* comparison = nullptr;
    if (field == "impact")
        if (const auto found = root.find("comparison"); found != root.end())
            comparison = std::get_if<json::object>(&found->second.get());
    if (comparison)
        for (const auto name : {"changes", "reanalysis", "duplicate_types", "topology", "degraded_types"})
            scan(*comparison, name);
    if (range) {
        for (const auto& [records, keep] : filters) {
            std::size_t row = 0;
            std::erase_if(*records, [&](const auto&) { return !keep[row++]; });
        }
        kept.prune(root, field);
        if (comparison)
            if (auto* evidence = rows(*comparison, "evidence"))
                std::erase_if(*evidence, [&](auto& row) {
                    auto& object = std::get<json::object>(row.get());
                    kept.prune(object, {});
                    return std::ranges::none_of(object, [](const auto& entry) {
                        const auto* records = std::get_if<json::array>(&entry.second.get());
                        return entry.first != "snapshots" && records && !records->empty();
                    });
                });
    }
    return counts;
}

auto total(const distribution& counts) -> std::uint64_t {
    return std::accumulate(counts.begin(), counts.end(), std::uint64_t{0}, [](auto n, const auto& entry) { return n + entry.second; });
}

using partition = std::pair<bounds, std::uint64_t>;
auto split(const distribution& counts) -> std::vector<partition> {
    std::vector<partition> out;
    const auto& first = counts.begin()->first;
    const auto& last = counts.rbegin()->first;
    const bool one_project = first.project == last.project;
    const bool one_file = one_project && first.path == last.path;
    std::size_t common = 0;
    if (one_project && !one_file) {
        const auto end = std::ranges::mismatch(first.path, last.path).in1;
        const auto slash = std::string_view{first.path.begin(), end}.find_last_of('/');
        if (slash != std::string_view::npos)
            common = slash + 1;
    }
    std::string_view previous;
    for (const auto& [key, count] : counts) {
        auto prefix = std::string_view{key.project};
        if (one_project) {
            const auto slash = key.path.find('/', common);
            prefix = std::string_view{key.path}.substr(0, slash == std::string_view::npos ? slash : slash + 1);
        }
        if (out.empty() || one_file || prefix != previous)
            out.emplace_back(bounds{key, key}, count);
        else {
            auto& [range, size] = out.back();
            range.last = key;
            size += count;
        }
        previous = prefix;
    }
    return out;
}

inline constexpr std::array<std::string_view, 9> compact_fields{
    "worldline", "version", "configuration", "status", "code", "handle", "parent", "overview", "artifact",
};
// Where a group of records lies: a line span of one file, else the directory both ends share.
inline auto within(const bounds& range) -> std::string {
    const auto& [first, last] = range;
    if (first.path == last.path)
        return first.line == last.line ? std::format("{}:{}", first.path, first.line) : std::format("{}:{}-{}", first.path, first.line, last.line);
    std::size_t shared = 0;
    for (std::size_t at = 0; at < std::min(first.path.size(), last.path.size()) && first.path[at] == last.path[at]; ++at)
        if (first.path[at] == '/')
            shared = at + 1;
    if (shared == 0)
        return std::format("{} .. {}", first.path, last.path);
    return first.path.substr(0, shared);
}
} // namespace detail

auto wire_bytes(const json::value& value, std::string_view tool, std::uint64_t stop_after = std::numeric_limits<std::uint64_t>::max()) -> std::size_t {
    // Two payload values replace the empty string and object in the MCP tool-result wrapper.
    constexpr auto wrapper = std::string_view{R"({"content":[{"type":"text","text":""}],"isError":false,"structuredContent":{}})"}.size() - 4;
    const auto structured = wrapper + json::write(value).size();
    if (structured > stop_after)
        return structured;
    const auto text = tool == "symbol_inspect" || tool == "symbol" ? markdown::symbol_inspect(value, tool) : markdown::symbol_query(tool, value);
    return structured + json::write(text).size();
}

auto restrict_to(json::value& result, std::string_view project, std::string_view primary, const bounds& range) -> std::uint64_t {
    const auto count = detail::total(detail::collect(result, project, primary, range));
    auto& root = std::get<json::object>(result.get());
    root["range"] = json::to_value(range);
    root["matches"] = count;
    detail::restrict_coverage(result, project, range);
    return count;
}

enum class presentation { details, overview, too_small };

auto present(json::value& result, std::string_view project, std::string_view tool, std::string_view primary, const json::object& follow, std::uint64_t budget,
             bool can_export) -> presentation {
    if (wire_bytes(result, tool, budget) <= budget)
        return presentation::details;

    const auto counts = detail::collect(result, project, primary, std::nullopt);
    const auto total = detail::total(counts);
    auto& root = std::get<json::object>(result.get());
    std::erase_if(root, [](const auto& entry) {
        return std::ranges::contains(detail::detail_fields, entry.first) || entry.first == "observed" || entry.first == "matches";
    });
    json::array coverage;
    std::size_t missing_ranges = 0;
    if (const auto scope = root.find("coverage"); scope != root.end()) {
        auto& object = std::get<json::object>(scope->second.get());
        if (auto* available = detail::rows(object, "available"))
            coverage = std::move(*available);
        if (const auto* missing = detail::rows(object, "missing"))
            missing_ranges = missing->size();
        std::erase_if(object, [](const auto& entry) { return entry.first == "available"; });
    }
    root["overview"] = json::object{{"matches", total},  {"covered_ranges", coverage.size()}, {"missing_ranges", missing_ranges},
                                    {"kind", "records"}, {"covered", json::array{}},          {"groups", json::array{}}};

    std::vector<std::pair<json::value, std::size_t>> suggestions;
    if (counts.size() >= 2) {
        const auto partitions = detail::split(counts);
        constexpr std::size_t max_groups = 8;
        const auto groups = std::min(max_groups, partitions.size());
        for (std::size_t group = 0; group < groups; ++group) {
            const auto first = group * partitions.size() / groups, end = (group + 1) * partitions.size() / groups;
            bounds reduced{partitions[first].first.first, partitions[end - 1].first.last};
            for (auto* anchor : {&reduced.first, &reduced.last})
                if (!anchor->context)
                    anchor->context.emplace();
            const auto hits = std::accumulate(partitions.begin() + first, partitions.begin() + end, std::uint64_t{0},
                                              [](auto n, const auto& entry) { return n + entry.second; });
            if (hits >= total)
                continue;
            json::value suggestion;
            if (follow.empty()) {
                suggestion = json::object{{"matches", hits}, {"within", detail::within(reduced)}};
            } else {
                auto query = follow;
                query["range"] = json::to_value(reduced);
                suggestion = json::object{{"matches", hits}, {"select", std::move(query)}};
            }
            const auto encoded = json::write(suggestion).size() + json::write(markdown::symbol_group(suggestion)).size() - 2;
            suggestions.emplace_back(std::move(suggestion), encoded);
        }
    }
    const auto minimum_group = suggestions.empty() ? 0 : std::ranges::min(suggestions | std::views::values);
    auto size = wire_bytes(result, tool, budget);
    if (size > budget || minimum_group > budget - size) {
        if (const auto scope = root.find("coverage"); scope != root.end())
            if (auto* object = std::get_if<json::object>(&scope->second.get()))
                std::erase_if(*object, [](const auto& entry) { return entry.first == "available" || entry.first == "missing"; });
        size = wire_bytes(result, tool, budget);
    }
    if (size > budget || minimum_group > budget - size) {
        std::erase_if(root, [](const auto& entry) { return !std::ranges::contains(detail::compact_fields, entry.first); });
        size = wire_bytes(result, tool, budget);
    }
    if (size > budget)
        return presentation::too_small;
    auto& overview = std::get<json::object>(root["overview"].get());
    auto& offered = std::get<json::array>(overview["groups"].get());
    auto& covered = std::get<json::array>(overview["covered"].get());
    const auto reserve_group = minimum_group <= budget - size ? minimum_group : 0;
    std::vector<std::size_t> coverage_bytes;
    const auto add_coverage = [&](std::size_t at, std::size_t reserve) {
        auto& extent = coverage[at];
        auto* fields = std::get_if<json::object>(&extent.get());
        if (!fields)
            return false;
        if (at >= coverage_bytes.size()) {
            std::erase_if(*fields, [](const auto& entry) {
                const auto* values = std::get_if<json::array>(&entry.second.get());
                return values && values->empty();
            });
            coverage_bytes.resize(at + 1);
            coverage_bytes[at] = markdown::symbol_coverage_cost(extent);
        }
        const auto bytes = coverage_bytes[at] + !covered.empty();
        if (bytes > budget - size - reserve)
            return false;
        size += bytes;
        covered.push_back(std::move(extent));
        extent = nullptr;
        return true;
    };
    for (std::size_t at = 0; at < coverage.size(); ++at)
        if (add_coverage(at, reserve_group))
            break;
    for (auto& [suggestion, encoded] : suggestions) {
        const auto added = encoded + !offered.empty();
        if (added <= budget - size) {
            size += added;
            offered.push_back(std::move(suggestion));
        }
    }
    constexpr std::size_t max_covered = 8;
    for (std::size_t at = 0; at < coverage.size() && covered.size() < max_covered; ++at)
        add_coverage(at, 0);
    if (offered.empty() && can_export && total) {
        overview["export_available"] = true;
        if (wire_bytes(result, tool, budget) > budget)
            std::erase_if(overview, [](const auto& entry) { return entry.first == "export_available"; });
    }
    return presentation::overview;
}
} // namespace overview
