import std;
import boost.ut;
import json;
import nodes;
import protocol;
import semantic;
import tools;
import constants;
namespace {
using namespace boost::ut;
static constexpr auto cases = [] {
    "path names a directory, a glob, a file, a line range or a symbol"_test = [] {
        using tools::locations::form;
        const auto parsed = [](std::string_view text) { return tools::locations::parse(text); };
        for (const auto root : {"", ".", "/", "./"})
            expect(parsed(root).kind == form::directory && parsed(root).path.empty() && parsed(root).spelled() == "/") << root;
        const auto directory = parsed("./src/gateway/");
        expect(directory.kind == form::directory && directory.path == "src/gateway" && directory.spelled() == "src/gateway/");
        expect(directory.covers("src/gateway/a.cppm") && directory.covers("src/gateway/deep/b.cppm") && !directory.covers("src/gatewayx/a.cppm") &&
               !directory.covers("src/gateway"));
        const auto glob = parsed("src/*.cppm");
        expect(glob.kind == form::glob && glob.covers("src/a.cppm") && !glob.covers("src/a.cpp"));
        const auto file = parsed("src/a.cpp");
        expect(file.kind == form::file && file.path == "src/a.cpp" && file.covers("src/a.cpp") && !file.covers("src/a.cppm"));
        const auto range = parsed("src/a.cpp:120-180");
        expect(range.kind == form::lines && range.path == "src/a.cpp" && range.first == 120u && range.last == 180u && range.spelled() == "src/a.cpp:120-180");
        const auto line = parsed("src/a.cpp:7");
        expect(line.kind == form::lines && line.first == 7u && line.last == 7u && line.spelled() == "src/a.cpp:7");
        const auto symbol = parsed("src/a.cpp#parse");
        expect(symbol.kind == form::symbol && symbol.path == "src/a.cpp" && symbol.symbol == "parse" && symbol.scope_ref() == "src/a.cpp#parse");
        // A colon not followed by a line range belongs to the file name.
        expect(parsed("notes:draft").kind == form::file && parsed("notes:draft").path == "notes:draft");
    };

    "path refuses what does not name a place in the project"_test = [] {
        const auto refused = [](std::string_view text) {
            try {
                tools::locations::parse(text);
            } catch (const tools::tool_error& e) {
                return e.code == "invalid_argument" && std::string_view{e.what()}.contains(text);
            }
            return false;
        };
        for (const auto text : {"/etc/passwd", "src/../a.cpp", "src//a.cpp", "src/./a.cpp", "a.cpp:0", "a.cpp:9-3", "#parse", "a.cpp#", "../"})
            expect(refused(text)) << text;
    };

    "a missing path suggests the nearest known paths"_test = [] {
        const std::vector<std::string> known{"src/gateway/surface.cppm", "src/gateway/source.cppm", "src/core/surface.cppm", "tests/a.cpp", "src/gateway/"};
        const auto same_name = tools::locations::nearby(known, "src/surface.cppm");
        expect(same_name.size() >= 2u && same_name[0].ends_with("surface.cppm") && same_name[1].ends_with("surface.cppm"));
        const auto typo = tools::locations::nearby(known, "src/gateway/surfase.cppm");
        expect(!typo.empty() && typo.front() == "src/gateway/surface.cppm");
        expect(tools::locations::nearby(known, "completely/unrelated/name.txt").empty());
        expect(tools::locations::nearby(known, "src/gateway/surface.cppm", 1).size() == 1u);
    };

    "resolution uses the queried symbol among projected declarations"_test = [] {
        semantic::result selected;
        selected.items.resize(1);
        const semantic::ownership ownership{.owner_unit = "main.cpp", .context = "analysis"};
        selected.symbols = {{.id = "other", .ownership = ownership, .language = "cpp", .domain = "source", .name = "Other", .kind = std::string{"type"}},
                            {.id = "target",
                             .ownership = ownership,
                             .language = "cpp",
                             .domain = "source",
                             .name = "call",
                             .qualified_name = "api::call",
                             .kind = std::string{"function"}}};
        selected.occurrences = {{.id = "main.cpp:call",
                                 .ownership = ownership,
                                 .symbol = "target",
                                 .location = {.source = semantic::place{"main.cpp", 4, 8}},
                                 .roles = {semantic::role::make<"declaration">()}}};
        const auto target = tools::language_query::resolve_target(selected, {.symbol_id = "target"}, true);
        expect(target.has_value() >> fatal);
        expect(target->name.text == "api::call" && target->name.kind == "function" && target->occurrence->begin == 4_u);
        selected.symbols.pop_back();
        expect(!tools::language_query::resolve_target(selected, {.symbol_id = "target"}, true));
    };

    "source range replies preserve Unicode positions and byte-limited output"_test = [] {
        nodes::file_view file{.id = "text-file", .path = "text", .kind = content::kind::text, .digest = {}, .text = "a😀é\nZ", .encoding = "utf8"};
        std::string joined;
        std::uint64_t offset = 0;
        do {
            auto result = tools::source_operations::render_read(file, offset, {}, 5);
            expect(result.total_scalars == 5u && result.text->size() <= 5u && !result.data_base64);
            expect(*result.next_offset > offset);
            joined += *result.text;
            offset = *result.next_offset;
        } while (offset < 5);
        expect(joined == file.text);
        auto limited = tools::source_operations::render_read(file, 1, std::numeric_limits<std::uint64_t>::max(), 3);
        expect(limited.text == std::string{} && limited.count == 0u && limited.next_offset == 1u && limited.truncated == true);
        auto empty = tools::source_operations::render_read(file, 2, 0, 100);
        expect(empty.text == std::string{} && empty.count == 0u && empty.next_offset == 2u && empty.truncated == false);
        auto end = tools::source_operations::render_read(file, 5, 1, 100);
        expect(end.text == std::string{} && end.total_scalars == 5u && end.truncated == false);
        expect(throws<tools::tool_error>([&] { tools::source_operations::render_read(file, 6, 1, 32); }));
        auto whole = tools::source_operations::render_read(file, {}, {}, 0);
        expect(whole.text == file.text && !whole.offset && !whole.truncated);
        const auto second_line = tools::source_operations::line_window{2, 100};
        auto line = tools::source_operations::render_read(file, {}, {}, constants::read_minimum_bytes, second_line);
        auto cached = tools::source_operations::render_read(file, {}, {}, constants::read_minimum_bytes, second_line, true);
        expect(line.clamped == true && cached.clamped == true && line.truncated == false);
        expect(line.text == "Z" && line.start_line == 2u && line.end_line == 2u && line.total_lines == 2u && line.offset == 4u && line.count == 1u);
        expect(throws<tools::tool_error>([&] { tools::source_operations::render_read(file, {}, {}, 32, tools::source_operations::line_window{3, 3}); }));
        expect(cached.unchanged == true && !cached.text && cached.offset == line.offset && cached.count == line.count);
        file.text = std::string(255, 'a') + "😀";
        for (unsigned i = 0; i < 300; ++i)
            file.text += "é";
        file.text += 'Z';
        auto boundary = tools::source_operations::render_read(file, 256, 3, 6);
        expect(boundary.text == "ééé" && boundary.count == 3u && boundary.total_scalars == 557u);
        auto tail = tools::source_operations::render_read(file, 556, 10, 10);
        expect(tail.text == "Z" && tail.next_offset == 557u && tail.truncated == false);
        file.text.clear();
        expect(tools::source_operations::render_read(file, 0, {}, 10).text == std::string{});
        file.kind = content::kind::binary;
        file.text = "00ff";
        file.encoding = "hex";
        auto binary = tools::source_operations::render_read(file, {}, {}, 0);
        expect(binary.data_base64 == "AP8=" && binary.size == 2u && !binary.text);
        expect(throws<tools::tool_error>([&] { tools::source_operations::render_read(file, 0, 1, 32); }));
    };
    "replace finds its old text once within the window and edits by Unicode scalar"_test = [] {
        nodes::node_reply observed;
        observed.files.push_back({.id = "f-file", .path = "f", .kind = content::kind::text, .digest = {}, .text = "é{ret 1}\né{ret 1}\n"});
        const std::map<std::string, semantic::place, std::less<>> located{{"second", {"f", 9, 18}}, {"elsewhere", {"g", 0, 1}}};
        auto edits = [&](std::string_view changes) { return tools::edits_of(json::read<std::vector<tools::change>>(changes).value(), observed, {}, located); };
        auto scoped = edits(R"([{"kind":"replace","path":"f","old_text":"ret 1","new_text":"ret 2","scope":"second"}])");
        expect(fatal(scoped.size() == 1u));
        expect(scoped[0].kind == nodes::edit_kind::edit && scoped[0].offset == 11u && scoped[0].count == 5u && scoped[0].text == "ret 2");
        auto windowed = edits(R"([{"kind":"replace","path":"f","old_text":"ret 1","new_text":"","offset":0,"count":9}])");
        expect(windowed[0].offset == 2u && windowed[0].count == 5u);
        expect(edits(R"([{"kind":"replace","path":"f","old_text":"é","new_text":"e","offset":9}])")[0].offset == 9u);
        auto refused = [&](std::string_view changes, std::string_view reason) {
            try {
                edits(changes);
            } catch (const tools::tool_error& e) {
                return std::string_view{e.what()}.contains(reason);
            }
            return false;
        };
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"ret 1","new_text":"x"}])", "more than once"));
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"ret 9","new_text":"x"}])", "does not occur"));
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"ret 1","new_text":"x","offset":0,"count":4}])", "does not occur"));
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"","new_text":"x"}])", "non-empty"));
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"ret","new_text":"x","scope":"elsewhere"}])", "is in g"));
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"ret","new_text":"x","scope":"unknown"}])", "resolved"));
        expect(refused(R"([{"kind":"replace","path":"f","old_text":"ret","new_text":"x","scope":"second","offset":0}])", "choose scope or offset"));
        expect(refused(R"([{"kind":"replace","path":"absent","old_text":"ret","new_text":"x"}])", "absent from the observed revision"));
        observed.files.front().text = "a {\n    x();\n      y();\n}\n";
        auto indented = edits(R"([{"kind":"replace","path":"f","old_text":"x();\n  y();","new_text":"x();\n  z();"}])").front();
        expect(indented.offset == 4u && indented.count == 19u && indented.text == "    x();\n      z();");
    };
    "preparation errors retain a bounded diagnostic tail"_test = [] {
        jobs::build_report report;
        report.steps.push_back({.name = "configure", .exit_code = 2, .output = std::string(5000, 'x') + "missing compiler"});
        auto result = tools::prepared({}, {}, "v", report);
        expect(result.status == "failed" && result.error.contains("configure") && result.error.contains("exit code 2"));
        expect(result.error.contains("truncated=true") && result.error.ends_with("missing compiler") && result.error.size() < 4200u);
    };
    "whole-file changes require explicit content and respect the fields of their operation"_test = [] {
        nodes::node_reply observed;
        observed.files.push_back({.id = "f", .path = "f", .kind = content::kind::text, .digest = {}, .text = "kept"});
        const auto edits = [&](std::string_view input) { return tools::edits_of(json::read<std::vector<tools::change>>(input).value(), observed, {}); };
        expect(throws<tools::tool_error>([&] { edits(R"([{"kind":"write","path":"f","new_text":"replacement"}])"); }));
        expect(throws<tools::tool_error>([&] { edits(R"([{"kind":"create","path":"new","text":"","data_base64":""}])"); }));
        expect(throws<tools::tool_error>([&] { edits(R"([{"kind":"remove","path":"f","text":""}])"); }));
        expect(!json::read<std::vector<tools::change>, json::strict>(R"([{"kind":"write","path":"f","text":"kept","data_base64":null}])"));
        const auto accepted = edits(R"([{"kind":"write","path":"f","text":""},{"kind":"create","path":"bin","data_base64":"AP8=","executable":true}])");
        expect(fatal(accepted.size() == 2u));
        expect(accepted.front().kind == nodes::edit_kind::write && accepted.front().text.empty());
        expect(accepted.back().kind == nodes::edit_kind::binary_create && accepted.back().text == "00ff" && accepted.back().executable);
    };
};
} // namespace
auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"tools-units">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
