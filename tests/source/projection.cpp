import std;
import boost.ut;
import content;
import kernel;
import engine;
import nodestore;
import support;

// Projection property: for a random contribution history and a random dependency-closed subset of it, the projection that
// keeps only the subset active reads the same as a history that replays only the subset.
namespace {
using namespace boost::ut;

auto op(std::string_view name) -> std::string { return content::hash_of(name).str(); }
auto good(nodes::local_node& node, nodes::node_request request) -> nodes::node_reply {
    request.owner = node.node_id();
    auto out = node.call(request);
    if (out.code != "ok")
        throw std::runtime_error(request.action + ": " + out.code + ": " + out.reason);
    return out;
}
auto read(nodes::local_node& node) -> std::string { return good(node, {.action = "read", .target = "text"}).files.at(0).text; }

// Every character ever inserted, in document order, with the contribution that inserted it and those that deleted it.
// Contribution 0 creates the file. A contribution depends on the ones whose characters it deletes, as in the kernel.
struct glyph {
    char letter;
    std::size_t by;
    std::vector<std::size_t> deleted_by;
};
struct contribution {
    std::optional<std::size_t> left;
    std::vector<std::size_t> inserted, deleted;
    std::set<std::size_t> dependencies;
    std::string event;
};
struct history {
    std::vector<glyph> glyphs;
    std::vector<std::size_t> order;
    std::vector<contribution> contributions;

    auto visible() const -> std::vector<std::size_t> {
        std::vector<std::size_t> out;
        for (auto id : order)
            if (glyphs[id].deleted_by.empty())
                out.push_back(id);
        return out;
    }
    auto text(const std::set<std::size_t>& active) const -> std::string {
        std::string out;
        for (auto id : order)
            if (active.contains(glyphs[id].by) && std::ranges::none_of(glyphs[id].deleted_by, [&](auto by) { return active.contains(by); }))
                out += glyphs[id].letter;
        return out;
    }
};

auto letters(std::mt19937_64& random, std::size_t count) -> std::string {
    std::string out;
    for (std::size_t i = 0; i < count; ++i)
        out += static_cast<char>('a' + random() % 26);
    return out;
}

// The edits that replay contribution `index` on top of only the subset's earlier members, whose visible characters are `shown`.
auto replay_edits(const history& h, std::size_t index, const std::vector<std::size_t>& shown, const std::map<std::size_t, std::size_t>& rank)
    -> std::vector<nodes::edit> {
    const auto& c = h.contributions[index];
    std::string text;
    for (auto id : c.inserted)
        text += h.glyphs[id].letter;
    const auto at = c.left ? static_cast<std::size_t>(std::ranges::count_if(shown, [&](auto id) { return rank.at(id) <= rank.at(*c.left); })) : 0;
    std::vector<nodes::edit> edits;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        if (!std::ranges::contains(c.deleted, shown[i]))
            continue;
        if (!edits.empty() && edits.back().offset + edits.back().count == i)
            ++edits.back().count;
        else
            edits.push_back({.kind = nodes::edit_kind::edit, .path = "text", .offset = i, .count = 1});
    }
    if (!text.empty()) {
        if (!edits.empty() && edits.front().offset == at)
            edits.front().text = text;
        else
            edits.insert(edits.begin(), {.kind = nodes::edit_kind::edit, .path = "text", .text = text, .offset = at});
    }
    return edits;
}

void check(std::uint64_t seed) {
    std::mt19937_64 random{seed};
    test::scratch tmp{"projection"};
    const auto workspace = tmp.dir / "full", replica = tmp.dir / "subset";
    std::filesystem::create_directories(workspace);
    std::filesystem::create_directories(replica);
    nodes::local_node node{workspace};
    good(node, {.action = "initialize", .genesis_nonce = op("projection")});

    history h;
    const auto initial = letters(random, 8 + random() % 8);
    for (auto letter : initial) {
        h.order.push_back(h.glyphs.size());
        h.glyphs.push_back({letter, 0, {}});
    }
    auto reply = good(node, {.action = "apply", .operation = op("seed"), .edits = {{.kind = nodes::edit_kind::create, .path = "text", .text = initial}}});
    h.contributions.push_back({.event = reply.frontier.front()});
    auto frontier = reply.frontier;

    const auto count = 6 + random() % 10;
    for (std::size_t index = 1; index <= count; ++index) {
        const auto shown = h.visible();
        const auto offset = random() % (shown.size() + 1);
        const auto removed = std::min<std::size_t>(random() % 4, shown.size() - offset);
        auto text = letters(random, random() % 4);
        if (!removed && text.empty())
            text = letters(random, 1);
        contribution c;
        if (offset)
            c.left = shown[offset - 1];
        for (std::size_t i = offset; i < offset + removed; ++i) {
            c.deleted.push_back(shown[i]);
            h.glyphs[shown[i]].deleted_by.push_back(index);
            c.dependencies.insert(h.glyphs[shown[i]].by);
        }
        auto at = c.left ? std::ranges::find(h.order, *c.left) - h.order.begin() + 1 : 0;
        for (auto letter : text) {
            c.inserted.push_back(h.glyphs.size());
            h.order.insert(h.order.begin() + at++, h.glyphs.size());
            h.glyphs.push_back({letter, index, {}});
        }
        reply = good(node, {.action = "apply",
                            .operation = op(std::format("edit-{}", index)),
                            .expected = frontier,
                            .edits = {{.kind = nodes::edit_kind::edit, .path = "text", .text = text, .offset = offset, .count = removed}}});
        c.event = reply.frontier.front();
        frontier = reply.frontier;
        h.contributions.push_back(std::move(c));
        expect(read(node) == h.text([&] {
            std::set<std::size_t> all;
            for (std::size_t i = 0; i <= index; ++i)
                all.insert(i);
            return all;
        }()))
            << "seed " << seed << " edit " << index;
    }

    // A random subset, closed under dependencies; the file's creation is always in it.
    std::set<std::size_t> subset{0};
    for (std::size_t index = count; index >= 1; --index)
        if (subset.contains(index) || random() % 2)
            subset.insert(index), subset.insert(h.contributions[index].dependencies.begin(), h.contributions[index].dependencies.end());
    const auto expected = h.text(subset);

    // Reversing the rest, latest first, never meets an active dependent.
    for (std::size_t index = count; index >= 1; --index) {
        if (subset.contains(index))
            continue;
        reply =
            good(node, {.action = "reverse", .operation = op(std::format("reverse-{}", index)), .expected = frontier, .target = h.contributions[index].event});
        frontier = reply.frontier;
    }
    expect(read(node) == expected) << "seed " << seed << ": projection of the subset";

    std::map<std::size_t, std::size_t> rank;
    for (std::size_t i = 0; i < h.order.size(); ++i)
        rank[h.order[i]] = i;
    nodes::local_node only{replica};
    good(only, {.action = "initialize", .genesis_nonce = op("projection-subset")});
    auto replayed = good(only, {.action = "apply", .operation = op("seed"), .edits = {{.kind = nodes::edit_kind::create, .path = "text", .text = initial}}});
    std::vector<std::size_t> shown(initial.size());
    std::iota(shown.begin(), shown.end(), std::size_t{0});
    std::ranges::sort(shown, {}, [&](auto id) { return rank.at(id); });
    for (auto index : subset) {
        if (!index)
            continue;
        replayed = good(
            only,
            {.action = "apply", .operation = op(std::format("replay-{}", index)), .expected = replayed.frontier, .edits = replay_edits(h, index, shown, rank)});
        const auto& c = h.contributions[index];
        std::erase_if(shown, [&](auto id) { return std::ranges::contains(c.deleted, id); });
        shown.insert(shown.end(), c.inserted.begin(), c.inserted.end());
        std::ranges::sort(shown, {}, [&](auto id) { return rank.at(id); });
    }
    expect(read(only) == expected) << "seed " << seed << ": replay of only the subset";
}

const auto cases = [] {
    "projecting a dependency-closed subset equals replaying only that subset"_test = [] {
        for (std::uint64_t seed = 1; seed <= 40; ++seed)
            check(seed);
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"projection">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
