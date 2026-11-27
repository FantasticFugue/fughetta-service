export module markdown;
import std;
import json;

namespace markdown {
namespace {
auto get(const json::value& value, std::string_view name) -> const json::value& {
    static const json::value empty;
    if (const auto* object = std::get_if<json::object>(&value.get()); object) {
        if (auto field = object->find(name); field != object->end())
            return field->second;
    }
    return empty;
}
auto text(const json::value& value, std::string_view name) -> std::string_view {
    const auto* result = std::get_if<std::string>(&get(value, name).get());
    return result ? std::string_view{*result} : std::string_view{};
}
auto rows(const json::value& value, std::string_view name) -> const json::array& {
    static const json::array empty;
    const auto* result = std::get_if<json::array>(&get(value, name).get());
    return result ? *result : empty;
}
auto number(const json::value& value, std::string_view name, std::uint64_t otherwise = 0) -> std::uint64_t {
    const auto& field = get(value, name).get();
    if (const auto* count = std::get_if<std::uint64_t>(&field))
        return *count;
    if (const auto* count = std::get_if<std::int64_t>(&field); count && *count >= 0)
        return static_cast<std::uint64_t>(*count);
    return otherwise;
}
auto flag(const json::value& value, std::string_view name) -> bool { return get(value, name) == json::value{true}; }

auto one_line(std::string_view value, bool table = false) -> std::string {
    std::string result;
    for (const auto ch : value) {
        if (table && ch == '|')
            result += '\\';
        result += ch == '\n' || ch == '\r' ? ' ' : ch;
    }
    return result;
}

void field(std::string& line, std::string_view value, std::string_view label = {}) {
    if (value.empty())
        return;
    if (!line.empty())
        line += " · ";
    line += label;
    line += one_line(value);
}

auto header(const json::value& value, std::string_view subject = {}, bool show_receipt = true) -> std::string {
    auto revision = text(value, "version");
    if (revision.empty())
        revision = text(value, "revision");
    std::string line{subject.empty() ? text(value, "worldline") : subject};
    if (!revision.empty()) {
        if (!line.empty())
            line += ' ';
        line += revision;
    }
    field(line, text(value, "handle"), "handle ");
    if (show_receipt && text(value, "receipt") != text(value, "operation_id"))
        field(line, text(value, "receipt"), "receipt ");
    return line;
}

void block(std::string& out, std::string_view body, std::string_view language = {}) {
    std::size_t width = 3, run = 0;
    for (const auto ch : body) {
        run = ch == '`' ? run + 1 : 0;
        width = std::max(width, run + 1);
    }
    const std::string fence(width, '`');
    out += "\n\n" + fence + std::string{language} + '\n';
    out += body;
    if (!body.ends_with('\n'))
        out += '\n';
    out += fence;
}

auto numbered(std::string_view source, std::uint64_t line) -> std::string {
    std::string out;
    while (!source.empty()) {
        const auto newline = source.find_first_of("\r\n");
        out += std::format("{}│ {}\n", line++, source.substr(0, newline));
        if (newline == std::string_view::npos)
            break;
        source.remove_prefix(newline + (source.substr(newline).starts_with("\r\n") ? 2 : 1));
    }
    return out;
}

auto position(const json::value& location) -> std::string {
    const auto path = text(get(location, "source"), "path");
    const auto line = number(get(location, "position"), "line");
    return line ? std::format("{}:{}", path, line) : std::string{path};
}

auto display_name(const json::value& value) -> std::string_view {
    const auto qualified = text(value, "qualified_name");
    return qualified.empty() ? text(value, "name") : qualified;
}

struct signature_types {
    std::map<std::string_view, const json::value*> records;

    auto spelling(std::string_view id, unsigned remaining = 4) const -> std::string {
        auto record = records.find(id);
        if (record == records.end() || !remaining)
            return "?";
        const auto& value = *record->second;
        if (auto name = text(value, "name"); !name.empty())
            return one_line(name);
        const auto kind = text(value, "kind");
        const auto& arguments = rows(value, "arguments");
        if (arguments.size() == 1) {
            if (const auto* child = std::get_if<std::string>(&arguments.front().get())) {
                auto base = spelling(*child, remaining - 1);
                if (kind == "pointer")
                    return base + '*';
                if (kind == "reference")
                    return base + '&';
                if (kind == "nullable")
                    return base + '?';
                if (kind == "alias")
                    return base;
            }
        }
        return kind.empty() ? "?" : one_line(kind);
    }

    auto declaration(const json::value& symbol, std::string_view type) const -> std::string {
        auto name = one_line(display_name(symbol));
        const auto found = records.find(type);
        if (found == records.end())
            return name;
        const auto& value = *found->second;
        if (text(value, "kind") != "function")
            return name + ": " + spelling(type);
        const auto& groups = rows(value, "parameter_groups");
        if (groups.empty())
            name += "()";
        for (const auto& group : groups) {
            name += '(';
            auto separator = std::string_view{};
            for (const auto& parameter : rows(group, "parameters")) {
                name += separator;
                name += spelling(text(parameter, "type"));
                separator = ", ";
            }
            name += ')';
        }
        if (auto result = text(value, "return_type"); !result.empty())
            name += " → " + spelling(result);
        return name;
    }
};

auto guidance(std::string_view code) -> std::string_view {
    if (code == "outcome_unknown")
        return "Retry with the same operation_id to recover its result.";
    if (code == "scope_conflict")
        return "Coordinate with the listed session or edit outside the held scope.";
    if (code == "stale_scope" || code == "observation_required" || code == "source_conflict" || code == "text_not_found")
        return "Read the affected source at the reported revision before retrying.";
    if (code == "ambiguous_edit" || code == "ambiguous_observation")
        return "Select a single scope or source range before retrying.";
    if (code == "dependency_conflict")
        return "Inspect the listed contributions and reverse them first, or set include_dependents to true on reverse.";
    if (code == "session_not_found")
        return "Open a session from a new read, or use an explicit observed revision.";
    if (code == "not_found" || code == "missing_objects")
        return "Check the project, revision and selected name or path.";
    if (code == "invalid_argument" || code == "invalid_record")
        return "Correct the arguments shown above and retry.";
    return "Inspect the reported failure before retrying.";
}

void scope_locations(std::string& out, const json::value& value) {
    const auto& feedback = get(value, "conflict_source");
    auto selection = header(feedback);
    field(selection, text(feedback, "operation_id"), "operation ");
    if (!selection.empty())
        out += "\n\n" + selection;
    for (const auto& location : rows(feedback, "ranges")) {
        const auto& range = get(location, "range");
        out += "\n- " + one_line(text(range, "path"));
        if (auto start = number(location, "start_line"))
            out += std::format(":{}-{}", start, number(location, "end_line", start));
        field(out, text(location, "version"));
        field(out, text(location, "scope"));
        field(out, text(location, "session"), "session ");
        field(out, text(location, "intent"));
        field(out, text(location, "type"));
        field(out, text(location, "contribution"));
    }
}

void locks(std::string& out, const json::array& locked) {
    if (locked.empty())
        return;
    const bool acquired = !text(locked.front(), "status").empty();
    out += acquired ? "\n\n| Scope | Session | Intent | Status |\n| --- | --- | --- | --- |" : "\n\n| Scope | Session | Intent |\n| --- | --- | --- |";
    for (const auto& row : locked) {
        out += std::format("\n| {} | {} | {} |", one_line(text(row, "scope"), true), one_line(text(row, "session"), true), one_line(text(row, "note"), true));
        if (acquired)
            out += " " + one_line(text(row, "status"), true) + " |";
    }
}

template <bool Read> auto source(std::string_view tool, const json::value& value) -> std::string {
    auto out = header(value, text(value, "path"), tool != "source_edit");
    if (out.empty())
        out = tool;
    field(out, text(value, "from"), "from ");
    field(out, text(value, "reach"), "reach ");
    if (flag(value, "clamped"))
        out += std::format("\n\nRequested end_line exceeds the file's {} lines.", number(value, "total_lines"));
    if (const auto* body = std::get_if<std::string>(&get(value, "text").get()); body)
        block(out, numbered(*body, number(value, "start_line", 1)));
    else if (flag(value, "unchanged"))
        out += "\n\nThe file contents match the supplied digest.";
    else if (text(value, "kind") == "binary")
        out += std::format("\n\nBinary file ({} bytes).", number(value, "size"));
    if (const auto diff = text(value, "diff"); !diff.empty())
        block(out, diff, "diff");
    if (!rows(value, "entries").empty()) {
        out += "\n\n| Contribution | Tool | Intent |\n| --- | --- | --- |";
        for (const auto& row : rows(value, "entries"))
            out += std::format("\n| {} | {} | {} |", text(row, "id"), text(row, "tool"), one_line(text(row, "intent"), true));
    }
    const auto& overview = get(value, "history_overview");
    if (flag(value, "truncated") && std::holds_alternative<json::object>(overview.get())) {
        out += std::format("\n\n{} contributions in the selected history", number(overview, "matches"));
        for (const auto& group : rows(overview, "groups")) {
            auto filter = get(value, "filter").to_object().value_or(json::object{});
            filter["first"] = text(group, "first");
            filter["last"] = text(group, "last");
            const json::object next{{"action", "history"}, {"version", text(value, "version")}, {"filter", filter}};
            out += std::format("\n- {} contributions · {}", number(group, "matches"), json::write(next));
        }
    }
    if constexpr (Read)
        for (const auto& file : rows(value, "files"))
            out += "\n- " + one_line(text(file, "path")) + (text(file, "kind") == "directory" ? "/" : "");
    else if (text(value, "diff").empty())
        for (const auto& change : rows(value, "changes")) {
            auto path = text(get(change, "after"), "path");
            if (path.empty())
                path = text(get(change, "before"), "path");
            out += std::format("\n- {} {}", text(change, "type"), one_line(path));
        }
    if (flag(value, "no_changes"))
        out += "\n\nNo changes to publish.";
    if (flag(value, "truncated"))
        out += "\n\nThe response was limited. Narrow the requested range to read more.";
    const auto& validation = get(value, "validation");
    if (const auto status = text(validation, "status"); !status.empty()) {
        out += "\n\nValidation " + one_line(status);
        field(out, text(validation, "revision"));
        field(out, text(validation, "contribution"));
        field(out, text(validation, "message"));
        for (const auto& row : rows(validation, "diagnostics")) {
            const auto& location = get(row, "location");
            out += std::format("\n{}:{}: {}: {}", one_line(position(location)), number(get(location, "position"), "column"), text(row, "severity"),
                               one_line(text(row, "message")));
        }
        for (const auto& row : rows(validation, "build_diagnostics"))
            out += std::format("\n{}:{}:{}: {}: {}", one_line(text(row, "file")), number(row, "line"), number(row, "column"), text(row, "severity"),
                               one_line(text(row, "message")));
    }
    locks(out, rows(value, "active_locks"));
    return out;
}

auto scopes(const json::value& value) -> std::string {
    auto out = header(value);
    if (out.empty())
        out = "Scopes";
    locks(out, rows(value, "locks"));
    for (const auto group : {"holding_handles", "handles"})
        if (const auto& members = rows(value, group); !members.empty()) {
            out += group == std::string_view{"handles"} ? "\n\nHandles without locks" : "\n\nHandles holding locks";
            out += "\n\n| Session | Parent | Idle seconds |\n| --- | --- | --- |";
            for (const auto& member : members)
                out += std::format("\n| {} | {} | {} |", text(member, "id"), text(member, "parent"), number(member, "idle_seconds"));
        }
    for (const auto& release : rows(value, "releases")) {
        out += std::format("\n- {} {}", text(release, "status"), one_line(text(release, "symbol")));
        field(out, text(get(release, "lock"), "session"), "session ");
        field(out, text(release, "next"));
    }
    for (const auto& close : rows(value, "closures")) {
        out += std::format("\n- {} {}", text(close, "status"), text(close, "session"));
        field(out, header(close));
        field(out, text(close, "reason"));
        if (auto released = number(close, "released_locks"))
            field(out, std::to_string(released), "released locks ");
    }
    return out;
}

auto semantic_group_line(const json::value& group) -> std::string {
    return std::format("\n- {} records · {}", number(group, "matches"), json::write(get(group, "select")));
}
inline constexpr std::string_view covered_prefix = "\n- Covered ";

template <bool Inspect> auto semantic(std::string_view tool, const json::value& value) -> std::string {
    auto out = header(value);
    if (out.empty())
        out = tool;
    field(out, text(value, "status"));
    field(out, text(value, "configuration"), "analysis ");
    if (auto message = text(value, "message"); !message.empty())
        out += "\n\n" + one_line(message);
    if (const auto& overview = get(value, "overview"); std::holds_alternative<json::object>(overview.get())) {
        out += std::format("\n\n{} matching records · {} covered ranges · {} missing ranges", number(overview, "matches"), number(overview, "covered_ranges"),
                           number(overview, "missing_ranges"));
        for (const auto& scope : rows(overview, "covered"))
            out += std::string{covered_prefix} + json::write(scope);
        const auto& groups = rows(overview, "groups");
        for (const auto& group : groups)
            out += semantic_group_line(group);
        if (flag(overview, "export_available"))
            out += "\nUse export_all to retrieve the full matching records.";
        return out;
    }
    if (const auto& artifact = get(value, "artifact"); std::holds_alternative<json::object>(artifact.get())) {
        out += std::format("\n\n{} matching records · {} · {}", number(artifact, "rows"), text(artifact, "name"), text(artifact, "download"));
        if (const auto count = rows(get(value, "coverage"), "missing").size())
            out += std::format("\n{} coverage ranges are missing.", count);
    }

    struct edge_facts {
        std::map<std::string_view, std::string_view> names;
        std::map<std::string_view, const json::value*> locations, edges;
    };
    const auto gather = [&](const json::value& facts, edge_facts& index) {
        auto& [names, locations, edges] = index;
        for (const auto& item : rows(facts, "items"))
            names[text(item, "symbol_id")] = display_name(item);
        for (const auto& symbol : rows(facts, "symbols"))
            names[text(symbol, "id")] = display_name(symbol);
        for (const auto& reference : rows(facts, "references")) {
            locations[text(reference, "id")] = &get(reference, "location");
            edges[text(reference, "id")] = &reference;
        }
        for (const auto& occurrence : rows(facts, "occurrences"))
            locations[text(occurrence, "id")] = &get(occurrence, "location");
        for (const auto& relation : rows(facts, "relations"))
            edges[text(relation, "id")] = &relation;
    };
    edge_facts current;
    gather(value, current);
    std::map<std::string_view, edge_facts> by_revision;
    for (const auto& facts : rows(get(value, "comparison"), "evidence"))
        gather(facts, by_revision[text(facts, "view")]);
    const auto candidate_location = [](const json::value& item) {
        const auto& definitions = rows(item, "definitions");
        const auto& declarations = rows(item, "declarations");
        if (definitions.empty() && declarations.empty())
            return std::string{};
        const auto& at = definitions.empty() ? declarations.front() : definitions.front();
        auto target = position(at);
        if (auto column = number(get(at, "position"), "column"); column && !target.empty())
            target += ':' + std::to_string(column);
        return target;
    };
    const auto edge = [&](const edge_facts& facts, std::string_view from, std::string_view to, std::string_view evidence) {
        const auto& [names, locations, edges] = facts;
        const auto show_name = [&](std::string_view id) {
            const auto found = names.find(id);
            return found != names.end() && !found->second.empty() ? found->second : id;
        };
        const auto at = [&](std::string_view id) {
            const auto found = locations.find(id);
            return found == locations.end() ? std::string{} : position(*found->second);
        };
        auto location = at(evidence);
        if (const auto found = edges.find(evidence); found != edges.end()) {
            const auto& row = *found->second;
            if (const auto caller = text(row, "from"); !caller.empty())
                from = caller;
            auto callee = text(row, "to");
            if (callee.empty())
                callee = text(row, "target");
            if (!callee.empty())
                to = callee;
            for (const auto link : {"reference", "occurrence"})
                if (location.empty())
                    location = at(text(row, link));
            if (location.empty())
                location = position(get(get(get(row, "ownership"), "origin"), "location"));
        }
        out += std::format("\n- {} → {}", one_line(show_name(from)), one_line(show_name(to)));
        if (!location.empty())
            out += " (" + one_line(location) + ')';
    };
    if constexpr (Inspect) {
        signature_types types;
        std::map<std::string_view, std::string_view> surface_owners;
        for (const auto& type : rows(value, "types")) {
            types.records.try_emplace(text(type, "id"), &type);
            if (auto owner = text(type, "declaration"), name = text(type, "name"); !owner.empty() && !name.empty())
                surface_owners.try_emplace(owner, name);
        }
        std::map<std::pair<std::string_view, std::string_view>, const json::value*> symbols;
        std::map<std::string_view, std::set<std::string>> surface;
        for (const auto& row : rows(value, "symbols")) {
            symbols.try_emplace(std::pair{text(row, "id"), text(get(row, "ownership"), "context")}, &row);
            if (auto owner = surface_owners.find(text(row, "owner")); owner != surface_owners.end())
                surface[owner->second].insert(types.declaration(row, text(row, "type")));
        }
        for (const auto& item : rows(value, "items")) {
            const auto symbol = symbols.find({text(item, "symbol_id"), text(item, "context")});
            block(out, types.declaration(symbol == symbols.end() ? item : *symbol->second, text(item, "type_id")));
            if (auto at = candidate_location(item); !at.empty())
                out += "\n" + one_line(at);
            if (const auto context = text(item, "context"); text(value, "status") == "ambiguous" && !context.empty())
                out += "\nContext " + one_line(context);
            if (auto body = text(item, "source"); !body.empty())
                block(out, body);
        }
        if (!surface.empty()) {
            out += "\n\nType surface";
            for (const auto& [owner, members] : surface) {
                out += "\n- " + one_line(owner);
                for (const auto& member : members)
                    out += "\n  - " + member;
            }
        }
        for (auto group : {"producers", "consumers"})
            if (!rows(value, group).empty()) {
                out += group == std::string_view{"producers"} ? "\n\nProducers" : "\n\nConsumers";
                for (const auto& row : rows(value, group))
                    out += "\n- " + types.declaration(row, text(row, "type"));
            }
    } else if (text(value, "status") == "ambiguous")
        for (const auto& item : rows(value, "items")) {
            out += "\n- " + one_line(display_name(item));
            field(out, candidate_location(item));
            field(out, text(item, "context"), "context ");
        }
    for (const auto& row : rows(value, "diagnostics")) {
        const auto& location = get(row, "location");
        out += std::format("\n{}:{}: {}: {}", one_line(position(location)), number(get(location, "position"), "column"), text(row, "severity"),
                           one_line(text(row, "message")));
    }
    for (const auto& role : rows(value, "relations"))
        edge(current, text(role, "from"), text(role, "to"), text(role, "id"));
    if (rows(value, "relations").empty())
        for (const auto& row : rows(value, "references"))
            edge(current, text(row, "from"), text(row, "target"), text(row, "id"));
    for (const auto& path : rows(value, "impact")) {
        const auto found = by_revision.find(text(path, "view"));
        const auto& index = found == by_revision.end() ? current : found->second;
        for (const auto& step : rows(path, "steps"))
            edge(index, text(get(step, "from"), "symbol_id"), text(get(step, "to"), "symbol_id"), text(step, "evidence"));
    }
    for (const auto& row : rows(get(value, "comparison"), "reanalysis")) {
        const auto& unit = get(row, "unit");
        out += std::format("\n- Reanalyze {}/{}", one_line(text(unit, "project")), one_line(text(unit, "name")));
    }
    return out;
}

auto execution(const json::value& value, bool error) -> std::string {
    auto status = text(value, "status");
    if (status.empty())
        status = text(get(value, "analysis"), "status");
    if (status.empty())
        status = error ? "failed" : "succeeded";
    auto out = std::string{status};
    field(out, header(value));
    field(out, text(value, "view"), "view ");
    field(out, text(value, "job"), "job ");
    if (auto progress = text(value, "progress"); !progress.empty())
        out += "\n\n" + one_line(progress);
    if (const auto& retry = get(value, "retry"); std::holds_alternative<json::object>(retry.get())) {
        out += "\n\nCall execute again with these arguments.";
        block(out, json::write(retry), "json");
    }
    for (const bool successful : {false, true})
        for (const auto& configuration : rows(value, "results")) {
            if (flag(configuration, "ok") != successful)
                continue;
            out += std::format("\n\n{} {}", successful ? "Passed" : "Failed", one_line(text(configuration, "configuration")));
            if (auto message = text(configuration, "error"); !message.empty())
                out += "\n" + one_line(message);
            for (const auto& step : rows(configuration, "steps")) {
                const auto name = text(step, "name");
                if (!name.empty())
                    out += "\n" + one_line(name);
                if (auto log = text(step, "output"); !log.empty())
                    block(out, log);
                field(out, text(step, "log_digest"), "log ");
                field(out, text(step, "log_error"));
            }
            for (const auto& file : rows(configuration, "exports")) {
                out += "\n- Export " + one_line(text(file, "path"));
                field(out, text(file, "digest"));
                field(out, text(file, "delivery_error"));
            }
        }
    return out;
}
} // namespace
} // namespace markdown

export namespace markdown {
auto failure(const json::value& value) -> std::string {
    const auto code = text(value, "code");
    auto out = std::format("error {}: {}\n{}", code.empty() ? "failed" : code, one_line(text(value, "message")), guidance(code));
    scope_locations(out, value);
    return out;
}

auto source_read(const json::value& value) -> std::string { return source<true>("source_read", value); }
auto source_change(std::string_view tool, const json::value& value) -> std::string { return source<false>(tool, value); }
auto source_search(const json::value& value) -> std::string {
    auto out = header(value);
    out += std::format("\n{} matching lines across {} searched files", number(value, "matches"), number(value, "files"));
    if (const auto& artifact = get(value, "artifact"); std::holds_alternative<json::object>(artifact.get()))
        out += std::format("\n\n{} · {}", text(artifact, "name"), text(artifact, "download"));
    for (const auto& match : rows(value, "items"))
        out += std::format("\n{}:{}: {}", text(match, "path"), number(match, "line"), text(match, "text"));
    if (flag(value, "overview")) {
        out += rows(value, "groups").empty() ? "\n\nUse export_all to retrieve the matching lines." : "\n\nNarrow the search to return individual matches.";
        for (const auto& group : rows(value, "groups")) {
            auto next = get(group, "select").to_object().value_or(json::object{});
            next["query"] = text(get(value, "selection"), "query");
            if (flag(get(value, "selection"), "regex"))
                next["regex"] = true;
            next["worldline"] = text(value, "worldline");
            next["version"] = text(value, "version");
            out += std::format("\n- {} lines · {}", number(group, "matches"), json::write(next));
        }
    }
    return out;
}
auto scope_result(const json::value& value) -> std::string { return scopes(value); }
auto symbol_inspect(const json::value& value) -> std::string { return semantic<true>("symbol_inspect", value); }
auto symbol_query(std::string_view tool, const json::value& value) -> std::string { return semantic<false>(tool, value); }
auto symbol_group(const json::value& group) -> std::string { return semantic_group_line(group); }
auto symbol_coverage_cost(const json::value& scope) -> std::size_t {
    const auto encoded = json::write(scope);
    constexpr auto prefix_size = covered_prefix.size() + 1;
    return encoded.size() + prefix_size + json::write(encoded).size() - 2;
}
auto execute(const json::value& value, bool error) -> std::string { return execution(value, error); }
} // namespace markdown
