import boost.ut;
import std;
import kernel;
import difference;

auto main() -> int {
    using namespace boost::ut;

    "indexed patches retain exact line boundaries across CRDT splits and joins"_test = [] {
        const std::string original = "a\r\nb\rc\n" + std::string(64, 'q') + "\n1\n2\n3\n4\n5\n6\n7\n8\n尾";
        for (std::size_t at = 0; at <= original.size(); ++at) {
            crdt::text_buffer<std::int32_t> text;
            text.insert(1, {}, original);
            auto edit = text.replacement(2, at, at, "\r\n");
            text.apply(edit);
            const auto view = text.visible();
            auto flat = original;
            flat.insert(at, "\r\n");
            const std::array patch{difference::replacement{flat.size(), flat.size(), "!"}, difference::replacement{at, at + 1, "q"},
                                   difference::replacement{0, 0, "line\n"}};
            expect(difference::unified(*view, patch, "x", "x") == difference::unified(flat, patch, "x", "x"));
            std::vector<std::size_t> starts{0};
            for (std::size_t i = 0; i < flat.size(); ++i)
                if (flat[i] == '\n' || (flat[i] == '\r' && (i + 1 == flat.size() || flat[i + 1] != '\n')))
                    starts.push_back(i + 1);
            if (starts.back() != flat.size())
                starts.push_back(flat.size());
            expect(view->line_count() + 1 == starts.size());
            for (const auto& [line, start] : std::views::enumerate(starts))
                expect(view->line_start(static_cast<std::size_t>(line)) == start);
        }
    };

    "text_buffer RGA converges identically under reversed delivery order"_test = [] {
        using op_id = std::pair<std::uint64_t, std::uint64_t>;
        const op_id base{1, 1};
        const op_id ins_a{2, 1};
        const op_id ins_b{2, 2};

        crdt::text_buffer<op_id> left;
        left.insert(base, std::nullopt, "hello");
        left.insert(ins_a, base, " world");
        left.insert(ins_b, base, " crdt");
        left.erase(base, 0, 1, ins_a);

        crdt::text_buffer<op_id> right;
        right.insert(base, std::nullopt, "hello");
        right.insert(ins_b, base, " crdt");
        right.insert(ins_a, base, " world");
        right.erase(base, 0, 1, ins_a);

        expect(left.materialize() == right.materialize());
        expect(left.materialize() == "ello crdt world");
    };

    "a projection hides filtered writes and restores what they removed"_test = [] {
        crdt::text_buffer<std::uint64_t> text;
        text.insert(1, {}, "hello");
        text.insert(2, 1, " world");
        text.erase(1, 0, 1, 3);
        const auto without = [&](std::uint64_t write) { return std::string{text.visible([=](const std::uint64_t& id) { return id == write; })->text()}; };
        expect(text.materialize() == "ello world");
        expect(without(3) == "hello world");
        expect(without(2) == "ello");
        expect(without(1) == " world");
    };

    "a stored text buffer restores every piece, removal and anchor"_test = [] {
        crdt::text_buffer<std::uint64_t> text;
        text.insert(1, {}, "hello");
        text.insert(2, 1, " world");
        text.erase(1, 0, 1, 3);
        text.apply(text.replacement(4, 2, 4, "LL"));
        crdt::text_buffer<std::uint64_t> restored{text.stored()};
        expect(restored.materialize() == text.materialize());
        expect(std::string{restored.visible([](const std::uint64_t& id) { return id == 3; })->text()} ==
               std::string{text.visible([](const std::uint64_t& id) { return id == 3; })->text()});
        const auto next = text.replacement(5, 0, 3, "J");
        text.apply(next);
        restored.apply(next);
        expect(restored.materialize() == text.materialize());
        text.revert(next);
        restored.revert(next);
        expect(restored.materialize() == text.materialize() && restored.attribute(0, 4).size() == text.attribute(0, 4).size());
    };

    "edits inside inherited runs converge across independent causal delivery orders"_test = [] {
        crdt::text_buffer<std::uint64_t> source;
        source.insert(0, {}, "return 41;");
        auto replace = source.replacement(1, 8, 9, "2");
        auto prefix = source.replacement(2, 0, 0, "    ");
        auto left = source, right = source;
        left.apply(replace);
        left.apply(prefix);
        right.apply(prefix);
        right.apply(replace);
        expect(left.materialize() == "    return 42;");
        expect(left.materialize() == right.materialize());
        expect(source.materialize() == "return 41;");
    };

    using hit = crdt::attribution_hit<std::int32_t>;
    constexpr auto ins = crdt::attribution_kind::inserted, del = crdt::attribution_kind::deleted;
    const auto same = [](const std::vector<hit>& got, std::vector<hit> want) {
        return std::ranges::equal(got, want,
                                  [](const hit& a, const hit& b) { return a.id == b.id && a.kind == b.kind && a.begin == b.begin && a.end == b.end; });
    };

    "attribution names the edits that inserted a range and never the original text"_test = [&] {
        crdt::text_buffer<std::int32_t> text;
        text.insert(0, {}, "int x = 1;");
        auto edit = text.replacement(1, 8, 9, "42");
        text.apply(edit);
        expect(text.materialize() == "int x = 42;");
        expect(same(text.attribute(0, 4), {}));
        expect(same(text.attribute(8, 9), {{1, ins, 8, 9}}));
        expect(same(text.attribute(6, 11), {{1, ins, 8, 10}, {1, del, 10, 10}}));
        expect(same(text.attribute(8, 10), {{1, ins, 8, 10}, {1, del, 10, 10}}));
        expect(throws<std::out_of_range>([&] { (void)text.attribute(5, 4); }));
        expect(throws<std::out_of_range>([&] { (void)text.attribute(0, 12); }));
    };

    "attribution separates interleaved edits of several authors"_test = [&] {
        crdt::text_buffer<std::int32_t> text;
        text.insert(0, {}, "ab");
        for (auto [id, at, s] : {std::tuple{1, 1, "X"}, {2, 2, "Y"}, {3, 0, "Z"}, {4, 4, "W"}}) {
            auto edit = text.replacement(id, at, at, s);
            text.apply(edit);
        }
        expect(text.materialize() == "ZaXYWb");
        expect(same(text.attribute(0, 6), {{3, ins, 0, 1}, {1, ins, 2, 3}, {2, ins, 3, 4}, {4, ins, 4, 5}}));
        expect(same(text.attribute(3, 4), {{2, ins, 3, 4}}));
    };

    "pure removals are attributed at their position, including at a zero-width point"_test = [&] {
        crdt::text_buffer<std::int32_t> text;
        text.insert(0, {}, "f();\ng();");
        auto removal = text.replacement(5, 3, 4, "");
        text.apply(removal);
        expect(text.materialize() == "f()\ng();");
        expect(same(text.attribute(3, 3), {{5, del, 3, 3}}));
        expect(same(text.attribute(0, 4), {{5, del, 3, 3}}));
        expect(same(text.attribute(4, 8), {}));
        auto added = text.replacement(6, 3, 3, ";;");
        text.apply(added);
        expect(text.materialize() == "f();;\ng();");
        expect(same(text.attribute(3, 3), {{6, ins, 3, 3}}));
        expect(same(text.attribute(5, 5), {{6, ins, 5, 5}, {5, del, 5, 5}}));
    };

    "undoing an edit drops its attribution, redoing restores it, and a later removal owns the removed bytes"_test = [&] {
        crdt::text_buffer<std::int32_t> text;
        text.insert(0, {}, "one");
        auto second = text.replacement(2, 3, 3, " two");
        text.apply(second);
        auto third = text.replacement(3, 7, 7, " three");
        text.apply(third);
        expect(same(text.attribute(0, 13), {{2, ins, 3, 7}, {3, ins, 7, 13}}));
        text.revert(third);
        expect(text.materialize() == "one two");
        expect(same(text.attribute(0, 7), {{2, ins, 3, 7}}));
        text.apply(third);
        expect(same(text.attribute(7, 13), {{3, ins, 7, 13}}));
        auto fourth = text.replacement(4, 3, 7, "");
        text.apply(fourth);
        expect(text.materialize() == "one three");
        expect(same(text.attribute(0, 9), {{4, del, 3, 3}, {3, ins, 3, 9}}));
        text.revert(fourth);
        expect(text.materialize() == "one two three");
        expect(same(text.attribute(3, 7), {{2, ins, 3, 7}}));
        auto fifth = text.replacement(5, 3, 7, "");
        auto sixth = text.replacement(6, 3, 7, "");
        text.apply(fifth);
        text.apply(sixth);
        expect(same(text.attribute(3, 3), {{5, del, 3, 3}, {6, del, 3, 3}, {3, ins, 3, 3}}));
        text.revert(fifth);
        expect(text.materialize() == "one three");
        expect(same(text.attribute(3, 3), {{6, del, 3, 3}, {3, ins, 3, 3}}));
        text.revert(sixth);
        expect(text.materialize() == "one two three");
        text.apply(fifth);
        text.apply(fifth);
        expect(text.materialize() == "one three");
        text.revert(fifth);
        expect(text.materialize() == "one two three");
    };
}
