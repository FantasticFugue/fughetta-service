#include <sqlite3.h>
import launch;
import archive;
import codec;
import content;
import engine;
import kernel;
import nodestore;
import semantic;

namespace {
using nodes::node_reply;
using nodes::node_request;
using namespace nodes::persistence;

struct property_failure : std::runtime_error {
    std::string property;
    explicit property_failure(std::string name, std::string detail = {})
        : std::runtime_error(detail.empty() ? name : name + ": " + detail), property(std::move(name)) {}
};

void property(bool holds, std::string_view name) {
    if (!holds)
        throw property_failure(std::string{name});
}

auto operation(std::string_view name) -> std::string { return content::hash_of(name).str(); }

auto request(nodes::local_node& node, node_request in) -> node_reply {
    in.owner = node.node_id();
    return node.call(in);
}
auto good(nodes::local_node& node, node_request in) -> node_reply {
    auto reply = request(node, in);
    if (reply.code != "ok")
        throw property_failure("accepted " + in.action, reply.code + ": " + reply.reason);
    return reply;
}
auto read(nodes::local_node& node, std::string revision = {}) -> std::string {
    return good(node, {.action = "read", .revision = std::move(revision), .target = "text"}).files.at(0).text;
}

struct choice_sequence {
    std::span<const unsigned> remaining;
    auto take(unsigned n) -> unsigned {
        if (remaining.empty())
            return 0;
        auto result = remaining.front() % n;
        remaining = remaining.subspan(1);
        return result;
    }
};
struct generated_edit {
    std::size_t offset;
    std::size_t count;
    std::string text;

    auto edit() const -> nodes::edit { return {.kind = nodes::edit_kind::edit, .path = "text", .text = text, .offset = offset, .count = count}; }
};

class text_model {
    struct character {
        std::size_t id;
        char value;
    };
    std::vector<character> visible_;
    std::size_t next_;

public:
    explicit text_model(std::string_view text) : next_(text.size()) {
        for (std::size_t i = 0; i < text.size(); ++i)
            visible_.push_back({i, text[i]});
    }

    void apply(const generated_edit& edit) {
        auto start = std::ranges::find(visible_, edit.offset, &character::id);
        property(start != visible_.end(), "reference edit sees its observed character anchor");
        const auto position = visible_.erase(start, start + static_cast<std::ptrdiff_t>(edit.count));
        std::vector<character> inserted;
        for (char c : edit.text)
            inserted.push_back({next_++, c});
        visible_.insert(position, inserted.begin(), inserted.end());
    }

    auto text() const -> std::string {
        std::string result;
        for (auto [id, c] : visible_) {
            result += c;
            (void)id;
        }
        return result;
    }
};
struct event {
    std::string id;
    nodes::value body;
    std::vector<std::string> parents;
};

auto load_events(const std::filesystem::path& root) -> std::vector<event> {
    database db{root / "repository.sqlite"};
    statement rows{db, "SELECT o.id, o.data FROM events e JOIN objects o ON o.id = e.event_id ORDER BY e.seq"};
    std::vector<event> result;
    while (rows.next()) {
        auto body = nodes::codec::decode(nodes::archive::unpack(rows.data(1)));
        auto parents = nodes::string_list(body.at("parents"));
        result.push_back({rows.data(0), std::move(body), std::move(parents)});
    }
    return result;
}

auto replay_events(std::span<const event> events, const std::vector<std::string>& heads, choice_sequence& choices, bool reversed,
                   std::vector<std::string>& order) -> std::tuple<std::vector<std::string>, std::string, std::vector<std::string>, std::vector<std::string>> {
    nodes::kernel replica;
    std::set<std::string> delivered;
    while (delivered.size() < events.size()) {
        std::vector<std::reference_wrapper<const event>> ready;
        for (const auto& event : events)
            if (!delivered.contains(event.id) && std::ranges::all_of(event.parents, [&](const auto& parent) { return delivered.contains(parent); }))
                ready.push_back(std::cref(event));
        property(!ready.empty(), "event order respects causal dependencies");
        const auto chosen = choices.take(static_cast<unsigned>(ready.size()));
        const auto& event = ready[reversed ? ready.size() - 1 - chosen : chosen].get();
        replica.add(event.id, event.body);
        order.push_back(event.id);
        replica.add(event.id, event.body);
        order.push_back(event.id);
        delivered.insert(event.id);
    }
    auto frontier = replica.frontier(heads);
    auto result = replica.project(frontier);
    std::vector<std::string> tree;
    for (const auto& [id, file] : result.files)
        tree.push_back(id + " " + file->path + " " + file->text);
    return {std::move(frontier), nodes::state_digest(result), result.conflicts, std::move(tree)};
}

struct evidence {
    std::string initial;
    std::vector<generated_edit> edits;
    std::vector<std::string> observations;
    std::map<std::string, std::vector<std::string>> parents, effect_dependencies;
    std::vector<std::string> first_order, second_order;
};

void trial(std::span<const unsigned> input, const std::filesystem::path& parent, evidence& out) {
    choice_sequence choices{input};
    out.initial = "aaaa{1111}bbbb{2222}";
    generated_edit a{5 + choices.take(3), choices.take(2), "UV"};
    generated_edit b{15 + choices.take(3), choices.take(2), "WX"};
    if (b.count && choices.take(2))
        b.text.clear();
    out.edits = {a, b};
    test::scratch tmp{"source-properties", parent};
    const auto root = tmp.dir / "workspace";
    std::filesystem::create_directory(root);
    nodes::local_node node{root};
    good(node, {.action = "initialize", .genesis_nonce = operation("properties")});
    auto base = good(node, {.action = "apply",
                            .operation = operation("seed"),
                            .edits = {{.kind = nodes::edit_kind::create, .path = "text", .text = out.initial},
                                      {.kind = nodes::edit_kind::create, .path = "overlap", .text = "abcdef\n"}}});
    using scope_kind = decltype(semantic::records::scope::kind);
    const semantic::ownership owner{.owner_unit = "text", .context = "replay", .origin = {.provider = "replay", .kind = "source"}};
    good(node, {.action = "scope_register",
                .revision = base.version,
                .analyzed_scopes = {
                    {.id = "unit", .ownership = owner, .location = {.source = semantic::place{"text", 0, 20}}, .kind = scope_kind::make<"translation_unit">()},
                    {.id = "first", .ownership = owner, .location = {.source = semantic::place{"text", 0, 10}}, .kind = scope_kind::make<"function">()},
                    {.id = "second", .ownership = owner, .location = {.source = semantic::place{"text", 10, 20}}, .kind = scope_kind::make<"function">()}}});
    const auto parent_session = good(node, {.action = "session_observe", .revision = base.version}).coordination.get().session;
    const auto child = good(node, {.action = "session_observe", .revision = base.version, .parent = parent_session}).coordination.get().session;
    out.observations = {base.version, base.version};
    const auto left =
        good(node, {.action = "apply", .session = parent_session, .operation = operation("left"), .expected = base.frontier, .edits = {a.edit()}});
    text_model only_a{out.initial};
    only_a.apply(a);
    property(read(node) == only_a.text(), "a committed edit is immediately visible");
    good(node, {.action = "apply", .session = child, .operation = operation("right"), .expected = base.frontier, .edits = {b.edit()}});
    auto both = only_a;
    both.apply(b);
    property(read(node) == both.text(), "old observations preserve independent edits");
    good(node, {.action = "session_close", .session = child, .end_reason = "completed"});
    good(node, {.action = "session_close", .session = parent_session, .end_reason = "completed"});
    property(read(node) == both.text(), "closing handles preserves committed edits");
    property(read(node, base.version) == out.initial, "the observed revision stays readable");
    const auto merged = good(node, {.action = "inspect"});
    auto stale = request(node, {.action = "apply",
                                .operation = operation("stale"),
                                .expected = base.frontier,
                                .edits = {{.kind = nodes::edit_kind::edit, .path = "text", .text = "S", .offset = 8, .count = 1}}});
    if (stale.code != "stale_scope")
        throw property_failure("old observation into a modified enclosing scope is stale", stale.code + ": " + stale.reason);
    property(good(node, {.action = "inspect"}).frontier == merged.frontier, "a refused edit leaves the project head unchanged");
    const auto reversed = good(node, {.action = "reverse", .operation = operation("reverse"), .expected = merged.frontier, .target = left.frontier.front()});
    text_model only_b{out.initial};
    only_b.apply(b);
    property(read(node, reversed.version) == only_b.text(), "reversing A leaves B's independent edit");
    const auto redone = good(node, {.action = "redo", .operation = operation("redo"), .expected = reversed.frontier, .target = left.frontier.front()});
    property(read(node, redone.version) == both.text() && redone.source_digest == merged.source_digest, "redo restores projection");

    generated_edit c{a.offset + 1, 1, "q"};
    out.edits.push_back(c);
    out.observations.push_back(redone.version);
    const auto dependent = good(node, {.action = "apply", .operation = operation("dependent"), .expected = redone.frontier, .edits = {c.edit()}});
    const auto refusal =
        request(node, {.action = "reverse", .operation = operation("reverse-dependent"), .expected = dependent.frontier, .target = left.frontier.front()});
    property(refusal.code == "dependency_conflict", "reference to inserted characters prevents reverse");
    property(good(node, {.action = "inspect"}).frontier == dependent.frontier, "refused reverse leaves frontier unchanged");

    auto overlap_base = std::string{"abcdef\n"};
    const auto shared_anchor = 1 + choices.take(4);
    auto first_text = overlap_base;
    first_text.insert(shared_anchor, "X");
    auto second_text = overlap_base;
    second_text.insert(shared_anchor, "Y");
    const auto anchor = good(node, {.action = "apply",
                                    .operation = operation("anchor-a"),
                                    .expected = dependent.frontier,
                                    .edits = {{.kind = nodes::edit_kind::write, .path = "overlap", .text = first_text}}});
    const auto overlap = request(node, {.action = "apply",
                                        .operation = operation("anchor-b"),
                                        .expected = dependent.frontier,
                                        .edits = {{.kind = nodes::edit_kind::write, .path = "overlap", .text = second_text}}});
    const auto feedback = overlap.coordination.get().conflict_source;
    property(overlap.code == "source_conflict" && feedback && !feedback->ranges.empty() && feedback->ranges.front().type == "text_overlap" &&
                 good(node, {.action = "inspect"}).frontier == anchor.frontier,
             "two replacements of the same text anchor overlap");
    const auto& heads = anchor.frontier;
    const auto events = load_events(root);
    for (const auto& event : events) {
        out.parents.emplace(event.id, event.parents);
        out.effect_dependencies.emplace(event.id, nodes::string_list(event.body.at("dependencies")));
    }
    auto first_choices = choices;
    auto second_choices = choices;
    const auto first_replica = replay_events(events, heads, first_choices, false, out.first_order);
    const auto second_replica = replay_events(events, heads, second_choices, true, out.second_order);
    property(out.first_order != out.second_order, "independent contributions arrive in different orders");
    property(first_replica == second_replica, "causal permutations including duplicates converge");
}

auto replay(std::span<const unsigned> input, const std::filesystem::path& root, evidence& details) -> std::string {
    try {
        trial(input, root, details);
        return {};
    } catch (const property_failure& failure) {
        return failure.property;
    }
}

void run(std::uint64_t seed, std::vector<unsigned> input, const std::filesystem::path& root) {
    evidence details;
    std::string failure, detail;
    try {
        trial(input, root, details);
        return;
    } catch (const property_failure& error) {
        failure = error.property;
        detail = error.what();
    }
    for (std::size_t i = 0; i < input.size();) {
        auto reduced = input;
        reduced.erase(reduced.begin() + static_cast<std::ptrdiff_t>(i));
        evidence candidate;
        try {
            if (replay(reduced, root, candidate) == failure) {
                input = std::move(reduced);
                details = std::move(candidate);
                continue;
            }
        } catch (const std::exception&) { // NOLINT(bugprone-empty-catch)
            // A different node failure cannot replace the original property failure.
        }
        ++i;
    }
    const auto file = root / std::format("crdt-{}.json", seed);
    test::spit(file, json::write(json::object{{"seed", seed},
                                              {"property", failure},
                                              {"detail", detail},
                                              {"choices", json::to_value(input)},
                                              {"initial", details.initial},
                                              {"edits", json::to_value(details.edits)},
                                              {"observations", json::to_value(details.observations)},
                                              {"parents", json::to_value(details.parents)},
                                              {"dependencies", json::to_value(details.effect_dependencies)},
                                              {"first_order", json::to_value(details.first_order)},
                                              {"second_order", json::to_value(details.second_order)}}));
    throw property_failure(failure, detail + " (" + file.string() + ")");
}
} // namespace

int main(int argc, char** argv) try {
    test::require(argc >= 2, "usage: source-replay-test <seed count or case file>");
    const auto root = std::filesystem::path{REPLAY_BUILD_ROOT};
    if (std::filesystem::is_regular_file(argv[1])) {
        struct persisted {
            std::uint64_t seed;
            std::vector<unsigned> choices;
        };
        auto input = test::decode<persisted>(test::slurp(argv[1]));
        run(input.seed, std::move(input.choices), root);
    } else {
        const auto first = argc >= 3 ? std::stoull(argv[2]) : 0;
        for (std::uint64_t offset = 0, count = std::stoull(argv[1]); offset < count; ++offset) {
            const auto seed = first + offset;
            std::mt19937_64 generator{seed};
            std::vector<unsigned> choices(24);
            for (auto& choice : choices)
                choice = static_cast<unsigned>(generator());
            run(seed, std::move(choices), root);
        }
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
