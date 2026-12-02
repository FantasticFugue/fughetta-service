import std;
import boost.ut;
import selector;

namespace {
using namespace boost::ut;

auto refused(std::string_view text) -> bool {
    try {
        static_cast<void>(selector::parse(text));
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

const auto selector_suite = [] {
    "revisions"_test = [] {
        expect(selector::parse("@12") == selector::parsed{selector::revisions{12, 12}});
        expect(selector::parse("@8..@12") == selector::parsed{selector::revisions{8, 12}});
        expect(refused("@12..@8"));
        expect(refused("@0"));
        expect(refused("@"));
        expect(refused("@x"));
        expect(refused("@8..12"));
        expect(refused("@8.."));
        expect(refused("@9223372036854775808"));
    };
    "names"_test = [] {
        // Three listed words joined by hyphens are a handle; any other valid name is a direction.
        expect(selector::parse("abandon-ability-able") == selector::parsed{selector::handle{"abandon-ability-able"}});
        expect(selector::parse("try") == selector::parsed{selector::direction{"try"}});
        expect(selector::parse("abandon-ability") == selector::parsed{selector::direction{"abandon-ability"}});
        expect(selector::parse("abandon-ability-able-zoo") == selector::parsed{selector::direction{"abandon-ability-able-zoo"}});
        expect(selector::parse("Abandon-ability-able") == selector::parsed{selector::direction{"Abandon-ability-able"}});
        expect(refused(""));
        expect(refused("main"));
        expect(refused("#3"));
        expect(refused("a b"));
        expect(refused(std::string(65, 'a')));
    };
    "direction names"_test = [] {
        expect(!selector::direction_refusal("try-2.b_c"));
        expect(selector::direction_refusal("abandon-ability-able").has_value());
        expect(selector::direction_refusal("main").has_value());
        expect(selector::direction_refusal("").has_value());
        expect(selector::direction_refusal("x/y").has_value());
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"selector">{selector_suite};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
