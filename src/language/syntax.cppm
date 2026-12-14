export module syntax;
import treesitter;
import kernel;
import difference;
import content;
import std;
export import :grammar;
import :cpp;
import :rust;
import :python;
import :javascript;
import :kotlin;
import :java;
import :csharp;
import :scala;
import :fsharp;

namespace syntax {
auto grammar_for(std::string_view path) -> std::optional<std::reference_wrapper<const grammar>> {
    const auto name = path.substr(path.find_last_of('/') + 1);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos)
        return std::nullopt;
    const auto extension = name.substr(dot);
    for (const auto languages : {cpp_grammars(), rust_grammars(), python_grammars(), javascript_grammars(), kotlin_grammars(), java_grammars(),
                                 csharp_grammars(), scala_grammars(), fsharp_grammars()})
        for (const auto& entry : languages)
            if (std::ranges::contains(entry.extensions, extension))
                return std::cref(entry);
    return std::nullopt;
}

auto next_reusable_comment(const grammar& config, cursor& walk, std::string_view text) -> TSNode {
    while (walk) {
        const auto node = walk.node();
        const bool comment = config.nodes.comment(node);
        walk.next(!comment);
        if (comment && config.reusable_comment->get()(slice(text, node)))
            return node;
    }
    return {};
}

auto next_line_break(std::string_view& text) -> std::string_view {
    for (auto at = text.find_first_of("\r\n\xe2"); at != std::string_view::npos; at = text.find_first_of("\r\n\xe2")) {
        text.remove_prefix(at);
        if (text.front() == '\r' || text.front() == '\n') {
            const auto length = text.starts_with("\r\n") ? 2u : 1u;
            const auto result = text.substr(0, length);
            text.remove_prefix(length);
            return result;
        }
        if (text.starts_with("\xe2\x80\xa8") || text.starts_with("\xe2\x80\xa9")) {
            const auto result = text.substr(0, 3);
            text.remove_prefix(3);
            return result;
        }
        text.remove_prefix(1);
    }
    return {};
}

auto same_line_breaks(std::string_view before, std::string_view after) -> bool {
    for (;;) {
        const auto line = next_line_break(before);
        if (line != next_line_break(after))
            return false;
        if (line.empty())
            return true;
    }
}

auto same_outside_comments(const grammar& config, TSNode before_root, std::string_view before, TSNode after_root, std::string_view after) -> bool {
    cursor left{before_root}, right{after_root};
    std::uint32_t left_end = 0, right_end = 0;
    for (;;) {
        const auto a = next_reusable_comment(config, left, before);
        const auto b = next_reusable_comment(config, right, after);
        if (ts_node_is_null(a) || ts_node_is_null(b))
            return ts_node_is_null(a) && ts_node_is_null(b) && before.substr(left_end) == after.substr(right_end);
        const auto a_begin = ts_node_start_byte(a), b_begin = ts_node_start_byte(b);
        if (before.substr(left_end, a_begin - left_end) != after.substr(right_end, b_begin - right_end) || ts_node_symbol(a) != ts_node_symbol(b) ||
            !same_line_breaks(slice(before, a), slice(after, b)))
            return false;
        left_end = ts_node_end_byte(a);
        right_end = ts_node_end_byte(b);
    }
}

using token = std::pair<TSSymbol, std::string_view>;

auto next_token(const grammar& config, cursor& walk, std::string_view text) -> std::optional<token> {
    while (walk) {
        const auto node = walk.node();
        if (config.nodes.comment(node)) {
            walk.next(false);
            continue;
        }
        if (ts_node_child_count(node) == 0 || config.nodes.opaque(node)) {
            walk.next(false);
            if (auto spelling = slice(text, node); !spelling.empty())
                return token{ts_node_symbol(node), spelling};
            continue;
        }
        walk.next();
    }
    return std::nullopt;
}

export struct scope {
    std::string id{}, kind, name{};
    std::uint64_t begin = 0, end = 0;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> body{}, name_range{};
};

export struct outline {
    std::vector<scope> scopes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> bodies, directives;
    std::optional<std::uint64_t> import_prefix_end{}, import_insertion_end{};
    bool has_errors = false;

    auto touches_directive(std::uint64_t begin, std::uint64_t end) const -> bool {
        return std::ranges::any_of(directives, [&](const auto& directive) { return begin < directive.second && directive.first < end; });
    }

    auto inside_body(std::uint64_t begin, std::uint64_t end) const -> bool {
        return std::ranges::any_of(bodies, [&](const auto& body) { return body.first < begin && end < body.second; });
    }
};

export auto language_of(std::string_view path) -> language_id {
    if (path.ends_with(".lean"))
        return language_id::lean;
    const auto language = grammar_for(path);
    return language ? language->get().id : language_id::unknown;
}

export auto supports(std::string_view path) -> bool { return grammar_for(path).has_value(); }

export auto tracks_directives(std::string_view path) -> bool {
    const auto config = grammar_for(path);
    return config && config->get().directive_end.has_value();
}

export using difference::replacement;

export enum class change_kind : std::uint8_t { no_op, private_body, imports, declaration, opaque };

export struct affected_scope {
    std::string id, kind, name;
    std::pair<std::size_t, std::size_t> before_bytes{}, after_bytes{};
    bool body_only = false;
};

export struct edit_classification {
    change_kind kind = change_kind::opaque;
    std::vector<affected_scope> scopes{};
};

auto touches_preprocessor(const view& at, std::size_t begin, std::size_t end) -> bool {
    for (cursor walk{at.root}; walk;) {
        const auto node = walk.node();
        const auto first = ts_node_start_byte(node), last = ts_node_end_byte(node);
        if (last < begin || first > end) {
            walk.next(false);
            continue;
        }
        if (at.config.nodes.opaque(node) && touches(begin, end, first, last))
            return true;
        if (at.config.directive_end) {
            const auto close = at.config.directive_end->get()(node);
            if (first < close && touches(begin, end, first, close))
                return true;
        }
        walk.next();
    }
    return false;
}

auto touched_comments_reusable(const view& at, std::size_t begin, std::size_t end) -> bool {
    for (cursor walk{at.root}; walk;) {
        const auto node = walk.node();
        const auto first = ts_node_start_byte(node), last = ts_node_end_byte(node);
        if (last < begin || first > end) {
            walk.next(false);
            continue;
        }
        const bool comment = at.comment(node);
        if (comment && touches(begin, end, first, last) && !at.reusable(node))
            return false;
        walk.next(!comment);
    }
    return true;
}

auto enclosing_comment(const view& at, std::size_t begin, std::size_t end) -> TSNode {
    for (cursor walk{at.root}; walk;) {
        const auto node = walk.node();
        if (ts_node_end_byte(node) < end || ts_node_start_byte(node) >= begin) {
            walk.next(false);
            continue;
        }
        if (at.comment(node))
            return node;
        walk.next();
    }
    return {};
}

struct found_scope {
    std::reference_wrapper<const scope_rule> rule;
    TSNode node, extent;
    std::string_view name;
};

auto describe(const view& at, TSNode node) -> std::optional<found_scope> {
    const auto found = at.config.rule_for(node);
    if (!found)
        return std::nullopt;
    const auto& rule = found->get();
    if (rule.outermost && !at.config.outermost->get()(node))
        return std::nullopt;
    auto name = at.config.scope_name ? at.config.scope_name->get()(node, rule, at.text) : named_scope(field(node, at.config.fields.name), at.text);
    if (name.empty()) {
        if (rule.outermost)
            return std::nullopt;
        name = "anonymous";
    }
    auto extent = node;
    for (auto parent = ts_node_parent(extent); at.config.nodes.wrapper(parent); parent = ts_node_parent(extent))
        extent = parent;
    return found_scope{rule, node, extent, name};
}

auto wrapped_scope(const view& at, TSNode node) -> std::optional<found_scope> {
    while (at.config.nodes.wrapper(node)) {
        TSNode inner{};
        for (std::uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            const auto child = ts_node_named_child(node, i);
            if (at.config.nodes.wrapper(child) || at.config.rule_for(child))
                inner = child;
        }
        if (ts_node_is_null(inner))
            return std::nullopt;
        node = inner;
    }
    return describe(at, node);
}

auto containing_scope(const view& at, std::size_t begin, std::size_t end) -> std::optional<found_scope> {
    for (auto node = descendant(at.root, begin, end); !ts_node_is_null(node); node = ts_node_parent(node)) {
        const auto found = wrapped_scope(at, node);
        if (!found)
            continue;
        const std::size_t first = ts_node_start_byte(found->extent), last = ts_node_end_byte(found->extent);
        if (begin == end ? first < begin && begin < last : first <= begin && end <= last)
            return found;
    }
    return std::nullopt;
}

auto scopes_within(const view& at, TSNode top, std::size_t begin, std::size_t end, std::vector<found_scope>& out) -> bool {
    std::vector<std::pair<std::size_t, std::size_t>> covered;
    cursor walk{top};
    for (walk.next(); walk;) {
        const auto node = walk.node();
        const std::size_t first = ts_node_start_byte(node), last = ts_node_end_byte(node);
        if (!touches(begin, end, first, last)) {
            walk.next(false);
            continue;
        }
        if (at.comment(node)) {
            covered.emplace_back(first, last);
            walk.next(false);
        } else if (const auto found = wrapped_scope(at, node)) {
            out.push_back(*found);
            covered.emplace_back(ts_node_start_byte(found->extent), ts_node_end_byte(found->extent));
            walk.next(false);
        } else
            walk.next();
    }
    return std::ranges::all_of(std::views::iota(begin, end), [&](auto i) {
        return std::string_view{" \t\r\n\f\v"}.contains(at.text[i]) ||
               std::ranges::any_of(covered, [&](const auto& range) { return range.first <= i && i < range.second; });
    });
}

auto attribute(const view& at, std::size_t begin, std::size_t end, std::vector<found_scope>& out) -> bool {
    const auto enclosing = containing_scope(at, begin, end);
    if (begin == end) {
        if (enclosing)
            out.push_back(*enclosing);
        return true;
    }
    std::vector<found_scope> inner;
    if (scopes_within(at, enclosing ? enclosing->extent : at.root, begin, end, inner) && !inner.empty()) {
        out.append_range(inner);
        return true;
    }
    if (enclosing)
        out.push_back(*enclosing);
    return enclosing.has_value();
}

auto outer_function(const view& at, std::size_t begin, std::size_t end) -> std::optional<function_scope> {
    std::optional<function_scope> found;
    for (auto node = descendant(at.root, begin, end); !ts_node_is_null(node); node = ts_node_parent(node)) {
        const auto rule = at.config.rule_for(node);
        if (!rule || !rule->get().function)
            continue;
        const auto body = complete_function_body(at.config, node);
        if (!ts_node_is_null(body)) {
            const std::size_t body_start = ts_node_start_byte(body), body_end = ts_node_end_byte(body);
            const bool braced = body_start < body_end && at.text[body_start] == '{' && at.text[body_end - 1] == '}';
            const bool inside = braced ? (body_start < begin && end < body_end) : (body_start <= begin && end <= body_end);
            if (inside)
                found = function_scope{node, body, true};
            else if (found)
                found->provable = false;
        } else if (found)
            found->provable = false;
    }
    return found;
}

auto private_body(const view& before, const function_scope& old, const view& after, const function_scope& next) -> bool {
    return before.config.private_body && before.config.private_body->get()(before, old, after, next);
}

auto import_statement(const view& at, TSNode node) -> bool {
    const auto spelling = slice(at.text, node);
    return at.config.nodes.import(node) && !spelling.starts_with("export") && !spelling.starts_with("pub");
}

auto in_import_prefix(const view& at, std::size_t begin, std::size_t end, bool& saw_import) -> bool {
    const auto count = ts_node_named_child_count(at.root);
    auto limit = at.text.size();
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto child = ts_node_named_child(at.root, i);
        const auto& nodes = at.config.nodes;
        const bool docstring = nodes.statement(child) && ts_node_named_child_count(child) == 1 && nodes.string(ts_node_named_child(child, 0));
        const bool prefix = (nodes.import_prefix(child) && !nodes.macro_definition(child)) || docstring || nodes.inner_attribute(child);
        if (!prefix) {
            limit = ts_node_start_byte(child);
            break;
        }
    }
    if (end > limit)
        return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto child = ts_node_named_child(at.root, i);
        if (!touches(begin, end, ts_node_start_byte(child), ts_node_end_byte(child)))
            continue;
        if (import_statement(at, child)) {
            saw_import = true;
            continue;
        }
        if (at.comment(child) && at.reusable(child))
            continue;
        return false;
    }
    return true;
}

struct edit_span {
    std::size_t before_begin, before_end, after_begin, after_end;
    auto shift() const -> std::ptrdiff_t {
        return static_cast<std::ptrdiff_t>(after_end - after_begin) - static_cast<std::ptrdiff_t>(before_end - before_begin);
    }
};

export using byte_range = std::pair<std::size_t, std::size_t>;

export struct contract_form;
export struct body_form;

export struct source_slice {
    std::string id, kind, name;
    content::ref<contract_form> contract{};
    content::ref<body_form> body{};
    std::vector<byte_range> origin{};
    bool opaque = false;
    friend auto operator==(const source_slice&, const source_slice&) -> bool = default;
};

export struct module_links {
    std::string provides{};
    std::vector<std::string> imports{};
};

export class parsed_file {
    source source_;
    std::optional<std::reference_wrapper<const grammar>> config_;
    tree_ptr tree_;
    bool header_ = false;
    bool module_interface_ = false;

public:
    parsed_file(std::string_view path, std::string_view text)
        : source_{text}, config_(grammar_for(path)), tree_(config_ ? parse(config_->get(), source_) : tree_ptr{nullptr, ts_tree_delete}),
          header_(cpp_header_extension(path)), module_interface_(cpp_module_extension(path)) {}

    auto changed(std::string_view text, std::span<const replacement> edits,
                 std::optional<std::reference_wrapper<std::optional<affected_scope>>> isolated = {}) const -> parsed_file {
        return changed_source(source{text}, edits, isolated);
    }
    auto changed(const crdt::visible_text& text, std::span<const replacement> edits,
                 std::optional<std::reference_wrapper<std::optional<affected_scope>>> isolated = {}) const -> parsed_file {
        return changed_source(source{.pieces = text}, edits, isolated);
    }

private:
    auto changed_source(source text, std::span<const replacement> edits, std::optional<std::reference_wrapper<std::optional<affected_scope>>> isolated) const
        -> parsed_file {
        if (!transforms(source_, text, edits))
            throw std::logic_error("expected syntax edits to turn the previous source into the next");
        tree_ptr base{tree_ ? ts_tree_copy(tree_.get()) : nullptr, ts_tree_delete};
        if (base && std::in_range<std::uint32_t>(text.size())) {
            auto advance = [](TSPoint p, std::string_view bytes) {
                for (char c : bytes)
                    if (c == '\n') {
                        ++p.row;
                        p.column = 0;
                    } else
                        ++p.column;
                return p;
            };
            std::vector<TSInputEdit> changes;
            changes.reserve(edits.size());
            TSPoint point{};
            std::size_t pos = 0;
            for (const auto& e : edits | std::views::reverse) {
                auto point_at = [&](std::size_t begin, TSPoint start, std::size_t target) {
                    if (!source_.pieces)
                        return advance(start, source_.plain.substr(begin, target - begin));
                    const auto p = source_.pieces->get().point(target);
                    return TSPoint{static_cast<std::uint32_t>(p.row), static_cast<std::uint32_t>(p.column)};
                };
                point = point_at(pos, point, e.start);
                const auto old_end = point_at(e.start, point, e.end);
                changes.push_back({static_cast<std::uint32_t>(e.start), static_cast<std::uint32_t>(e.end), static_cast<std::uint32_t>(e.start + e.text.size()),
                                   point, old_end, advance(point, e.text)});
                point = old_end;
                pos = e.end;
            }
            for (auto& change : changes | std::views::reverse)
                ts_tree_edit(base.get(), &change);
        }
        parsed_file next{text, config_, config_ ? parse(config_->get(), text, base) : tree_ptr{nullptr, ts_tree_delete}, header_, module_interface_};
        if (isolated)
            isolated->get() = isolated_body(base, next, edits);
        return next;
    }

public:
    auto clean() const -> bool { return tree_ && !ts_node_has_error(ts_tree_root_node(tree_.get())); }
    auto shape() const -> std::string {
        std::string out;
        if (!tree_)
            return out;
        auto visit = [&](this auto& self, TSNode n) -> void {
            out += std::format("({} {} {}{}", ts_node_type(n), ts_node_start_byte(n), ts_node_end_byte(n), ts_node_is_missing(n) ? " missing" : "");
            for (std::uint32_t i = 0, count = ts_node_child_count(n); i < count; ++i)
                self(ts_node_child(n, i));
            out += ')';
        };
        visit(ts_tree_root_node(tree_.get()));
        return out;
    }
    auto enclosing_scope(std::size_t begin, std::size_t end) const -> std::pair<std::size_t, std::size_t> {
        if (!tree_)
            return {0, source_.size()};
        auto first = begin, last = end;
        const auto bytes = source_.text();
        while (first < last && std::string_view{" \t\r\n"}.contains(bytes[first]))
            ++first;
        while (first < last && std::string_view{" \t\r\n"}.contains(bytes[last - 1]))
            --last;
        const auto root = ts_tree_root_node(tree_.get());
        for (auto n = ts_node_named_descendant_for_byte_range(root, first, last); !ts_node_is_null(n); n = ts_node_parent(n))
            if (config_->get().rule_for(n))
                return {std::min<std::size_t>(begin, ts_node_start_byte(n)), std::max<std::size_t>(end, ts_node_end_byte(n))};
        return {0, source_.size()};
    }
    auto error_lines(std::size_t most = 5) const -> std::vector<std::uint64_t>;
    auto error_ranges(std::size_t most = 32) const -> std::vector<byte_range> {
        std::vector<byte_range> out;
        each_error([&](TSNode node) {
            out.emplace_back(ts_node_start_byte(node), ts_node_end_byte(node));
            return out.size() < most;
        });
        return out;
    }
    auto errors_within(std::size_t begin, std::size_t end) const -> std::size_t {
        std::size_t count = 0;
        each_error([&](TSNode node) {
            count += ts_node_start_byte(node) <= end && begin <= ts_node_end_byte(node);
            return true;
        });
        return count;
    }
    auto locations() const -> content::hash {
        if (!tree_)
            throw std::invalid_argument("expected a syntax grammar for compiler input");
        const auto text = source_.text();
        const auto& config = config_->get();
        content::sha256 digest;
        for (cursor walk{ts_tree_root_node(tree_.get())}; walk;) {
            const auto node = walk.node();
            if (config.nodes.comment(node) && config.reusable_comment && config.reusable_comment->get()(slice(text, node))) {
                walk.next(false);
                continue;
            }
            if (ts_node_child_count(node) && !config.nodes.opaque(node)) {
                walk.next();
                continue;
            }
            const auto point = ts_node_start_point(node);
            digest.update(std::format("{}:{}:{}:{}:{};", ts_node_symbol(node), ts_node_start_byte(node), ts_node_end_byte(node), point.row, point.column));
            walk.next(false);
        }
        return content::to_hex(digest.finish());
    }

    auto slices() const -> std::vector<source_slice> { return collect(tree_ ? ts_tree_root_node(tree_.get()) : TSNode{}); }
    auto slices(const std::vector<source_slice>& previous, const affected_scope& scope) const -> std::vector<source_slice>;

    auto modules() const -> module_links {
        module_links out;
        if (!tree_ || !config_ || !config_->get().module_units)
            return out;
        const auto root = ts_tree_root_node(tree_.get());
        const auto text = source_.text();
        const auto& config = config_->get();
        std::string primary;
        for (auto i = 0u; i < ts_node_named_child_count(root); ++i) {
            auto node = ts_node_named_child(root, i);
            if (config.nodes.exported(node))
                node = ts_node_named_child(node, 0);
            const bool module = config.nodes.module(node);
            if (!module && !config.nodes.module_import(node))
                continue;
            const auto name = named_scope(field(node, config.fields.name), text);
            const auto partition = named_scope(field(node, config.fields.partition), text);
            if (module) {
                primary = name;
                if (module_interface_ || !partition.empty() || slice(text, node).starts_with("export"))
                    out.provides = primary + std::string{partition};
                else if (!primary.empty())
                    out.imports.push_back(primary);
            } else if (!name.empty())
                out.imports.emplace_back(name);
            else if (!partition.empty())
                out.imports.push_back(primary + std::string{partition});
        }
        return out;
    }

    auto imports_only() const -> bool {
        if (!tree_)
            return false;
        const auto root = ts_tree_root_node(tree_.get());
        if (ts_node_has_error(root))
            return false;
        bool found = false;
        for (auto i = 0u; i < ts_node_named_child_count(root); ++i) {
            const auto child = ts_node_named_child(root, i);
            if (config_->get().nodes.import(child))
                found = true;
            else if (!config_->get().nodes.comment(child))
                return false;
        }
        return found;
    }

    auto analyze(bool include_scopes) const -> outline {
        outline result;
        if (!tree_) {
            result.has_errors = config_.has_value();
            return result;
        }
        if (!include_scopes && !config_->get().directive_end)
            return result;
        const auto root = ts_tree_root_node(tree_.get());
        result.has_errors = ts_node_has_error(root);

        const auto text_ = source_.text();
        std::vector<std::uint32_t> continuation_bytes;
        for (const auto [at, byte] : std::views::enumerate(text_))
            if ((static_cast<unsigned char>(byte) & 0xc0) == 0x80)
                continuation_bytes.push_back(static_cast<std::uint32_t>(at));
        auto scalar_offset = [&](std::uint32_t byte) -> std::uint64_t {
            return byte - (std::ranges::lower_bound(continuation_bytes, byte) - continuation_bytes.begin());
        };

        if (include_scopes) {
            bool has_import = false;
            auto limit = static_cast<std::uint32_t>(text_.size());
            for (auto i = 0u; i < ts_node_named_child_count(root); ++i) {
                const auto child = ts_node_named_child(root, i);
                if (!config_->get().nodes.import_prefix(child)) {
                    limit = ts_node_start_byte(child);
                    break;
                }
                has_import = has_import || config_->get().nodes.import(child);
            }
            if (has_import)
                result.import_prefix_end = scalar_offset(limit);
            result.import_insertion_end = scalar_offset(limit);
        }

        for (cursor walk{root}; walk; walk.next()) {
            const auto node = walk.node();
            if (config_->get().directive_end) {
                const auto begin = ts_node_start_byte(node);
                const auto end = config_->get().directive_end->get()(node);
                if (begin < end)
                    result.directives.emplace_back(scalar_offset(begin), scalar_offset(end));
            }
            if (!include_scopes)
                continue;
            const auto matched = config_->get().rule_for(node);
            if (!matched)
                continue;
            const auto& rule = matched->get();
            const auto body = rule.function ? complete_function_body(config_->get(), node) : TSNode{};
            const bool complete_body = !ts_node_is_null(body);
            if (ts_node_has_error(node) && !complete_body)
                continue;
            const bool outermost = rule.outermost;
            if (outermost && !config_->get().outermost->get()(node))
                continue;
            auto extent = node;
            if (outermost)
                for (auto parent = ts_node_parent(extent); config_->get().nodes.wrapper(parent); parent = ts_node_parent(extent))
                    extent = parent;
            const auto begin = scalar_offset(ts_node_start_byte(extent)), end = scalar_offset(ts_node_end_byte(extent));
            const auto emit = [&](std::string_view name) {
                if (name.empty() && outermost)
                    return;
                const auto label = name.empty() ? std::string_view{"anonymous"} : name;
                scope found{std::format("syntax:{}:{}", rule.kind, label), std::string{rule.kind}, std::string{label}, begin, end};
                if (!name.empty()) {
                    const auto byte = static_cast<std::uint32_t>(name.data() - text_.data());
                    found.name_range = std::pair{scalar_offset(byte), scalar_offset(byte + static_cast<std::uint32_t>(name.size()))};
                }
                if (complete_body) {
                    found.body = std::pair{scalar_offset(ts_node_start_byte(body)), scalar_offset(ts_node_end_byte(body))};
                    result.bodies.push_back(*found.body);
                }
                result.scopes.push_back(std::move(found));
            };
            std::vector<std::string_view> names;
            if (config_->get().declared_names && config_->get().declared_names->get()(node, rule, text_, names))
                std::ranges::for_each(names, emit);
            else
                emit(config_->get().scope_name ? config_->get().scope_name->get()(node, rule, text_)
                                               : named_scope(field(node, config_->get().fields.name), text_));
        }
        return result;
    }

    auto comment_or_whitespace_only(const parsed_file& after) const -> bool {
        if (!tree_ || !after.tree_ || std::addressof(config_->get()) != std::addressof(after.config_->get()))
            return false;
        const auto before_root = ts_tree_root_node(tree_.get());
        const auto after_root = ts_tree_root_node(after.tree_.get());
        if (ts_node_has_error(before_root) || ts_node_has_error(after_root))
            return false;

        const auto text_ = source_.text(), next_text = after.source_.text();
        if (config_->get().reusable_comment) {
            const auto sensitive = config_->get().comment_sensitive_sequence;
            if (!sensitive.empty() && (text_.contains(sensitive) || next_text.contains(sensitive)))
                return false;
            return same_outside_comments(config_->get(), before_root, text_, after_root, next_text);
        }

        cursor left{before_root}, right{after_root};
        for (;;) {
            const auto a = next_token(config_->get(), left, text_);
            const auto b = next_token(config_->get(), right, next_text);
            if (a != b)
                return false;
            if (!a)
                return true;
        }
    }

    auto classify(const parsed_file& after, std::span<const replacement> edits) const -> edit_classification;

private:
    auto isolated_body(const tree_ptr& edited, const parsed_file& after, std::span<const replacement> edits) const -> std::optional<affected_scope>;
    auto collect(TSNode start) const -> std::vector<source_slice>;
    parsed_file(source text, std::optional<std::reference_wrapper<const grammar>> config, tree_ptr tree, bool header, bool module_interface)
        : source_(text), config_(config), tree_(std::move(tree)), header_(header), module_interface_(module_interface) {}

    template <std::predicate<TSNode> Visit> void each_error(Visit&& visit) const {
        if (!tree_)
            return;
        std::vector<TSNode> pending{ts_tree_root_node(tree_.get())};
        while (!pending.empty()) {
            const auto node = pending.back();
            pending.pop_back();
            if (!ts_node_has_error(node))
                continue;
            if (ts_node_is_error(node) || ts_node_is_missing(node)) {
                if (!visit(node))
                    return;
                continue;
            }
            for (auto child = ts_node_child_count(node); child-- > 0;)
                pending.push_back(ts_node_child(node, child));
        }
    }
};

export auto next_line(std::string_view text, std::size_t from) -> std::optional<std::size_t> {
    const auto newline = text.find_first_of("\r\n", from);
    if (newline == std::string_view::npos)
        return std::nullopt;
    return newline + 1 + (text[newline] == '\r' && newline + 1 < text.size() && text[newline + 1] == '\n');
}

export auto line_of(std::string_view text, std::size_t at) -> std::uint64_t {
    std::uint64_t line = 1;
    for (auto next = next_line(text, 0); next && *next <= at; next = next_line(text, *next))
        ++line;
    return line;
}

export auto error_lines(std::string_view path, std::string_view text, std::size_t most = 5) -> std::vector<std::uint64_t> {
    return parsed_file{path, text}.error_lines(most);
}

auto parsed_file::error_lines(std::size_t most) const -> std::vector<std::uint64_t> {
    std::vector<std::uint64_t> out;
    if (most)
        each_error([&](TSNode node) {
            if (const auto line = line_of(source_.text(), ts_node_start_byte(node)); !std::ranges::contains(out, line))
                out.push_back(line);
            return out.size() < most;
        });
    std::ranges::sort(out);
    return out;
}

auto parsed_file::isolated_body(const tree_ptr& edited, const parsed_file& after, std::span<const replacement> edits) const -> std::optional<affected_scope> {
    auto change = classify(after, edits);
    if (change.kind != change_kind::private_body || change.scopes.size() != 1)
        return {};
    auto& scope = change.scopes.front();
    const auto [first, last] = scope.before_bytes;
    if (first != scope.after_bytes.first || source_.size() - last != after.source_.size() - scope.after_bytes.second ||
        std::ranges::any_of(edits, [&](const auto& edit) { return edit.start <= first || edit.end >= last; }))
        return {};
    const auto exact = [](const tree_ptr& tree, byte_range range) {
        auto node = ts_node_named_descendant_for_byte_range(ts_tree_root_node(tree.get()), static_cast<std::uint32_t>(range.first),
                                                            static_cast<std::uint32_t>(range.second));
        return !ts_node_is_null(node) && ts_node_start_byte(node) == range.first && ts_node_end_byte(node) == range.second;
    };
    if (!exact(tree_, scope.before_bytes) || !exact(after.tree_, scope.after_bytes))
        return {};
    std::uint32_t count = 0;
    const auto ranges = ts_tree_get_changed_ranges(edited.get(), after.tree_.get(), &count);
    const std::unique_ptr<void, decltype(&std::free)> owner{ranges, std::free};
    for (const auto& range : std::span{ranges, count})
        if (range.start_byte < first || range.end_byte > scope.after_bytes.second)
            return {};
    return std::move(scope);
}

auto parsed_file::slices(const std::vector<source_slice>& previous, const affected_scope& scope) const -> std::vector<source_slice> {
    const auto item = std::ranges::find_if(previous, [&](const auto& slice) {
        return slice.origin.size() == 1 && slice.origin.front() == scope.before_bytes && slice.kind == scope.kind && slice.name == scope.name;
    });
    if (item == previous.end())
        return slices();
    const auto [first, last] = scope.after_bytes;
    auto changed =
        collect(ts_node_named_descendant_for_byte_range(ts_tree_root_node(tree_.get()), static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(last)));
    if (changed.size() != 2 || !changed.front().origin.empty() || changed.back().id != scope.id || changed.back().contract != item->contract)
        return slices();
    auto result = previous;
    const auto end = scope.before_bytes.second;
    for (auto& symbol : result)
        for (auto& [begin, finish] : symbol.origin)
            if (begin >= end) {
                begin = begin - end + last;
                finish = finish - end + last;
            } else if (finish > first && symbol.id != item->id) {
                if (begin >= first || finish < end || !symbol.body.empty() || !item->id.starts_with(symbol.id + "/"))
                    return slices();
                finish = finish - end + last;
            }
    changed.back().id = item->id;
    result[item - previous.begin()] = std::move(changed.back());
    return result;
}

auto parsed_file::collect(TSNode start) const -> std::vector<source_slice> {
    struct draft {
        source_slice out;
        content::sha256 contract{}, body{};
        bool has_body = false;
    };
    const auto text = source_.text();
    std::deque<draft> drafts;
    std::map<std::string, std::reference_wrapper<draft>, std::less<>> known;
    const auto open = [&](std::string id, std::string_view kind, std::string_view name) -> draft& {
        if (const auto found = known.find(id); found != known.end())
            return found->second;
        auto& created = drafts.emplace_back();
        created.out = {id, std::string{kind}, std::string{name}};
        known.emplace(std::move(id), created);
        return created;
    };
    const auto finish = [&] {
        std::vector<source_slice> out;
        out.reserve(drafts.size());
        for (auto& item : drafts) {
            item.out.contract = content::ref<contract_form>{content::to_hex(item.contract.finish())};
            if (item.has_body)
                item.out.body = content::ref<body_form>{content::to_hex(item.body.finish())};
            out.push_back(std::move(item.out));
        }
        return out;
    };
    auto& module = open("syntax:module", "module", {});
    module.out.opaque = true;
    const auto root = tree_ ? ts_tree_root_node(tree_.get()) : TSNode{};
    if (!tree_)
        return {};

    const view at{config_->get(), root, text, header_, module_interface_};
    struct frame {
        std::reference_wrapper<draft> into;
        std::size_t end;
        byte_range body{};
        bool concealed = false;
        auto encloses(std::size_t first, std::size_t last) const -> bool { return body.first != body.second && body.first <= first && last <= body.second; }
    };
    std::vector<frame> stack;
    bool module_run = false;
    const auto feed = [](content::sha256& digest, TSNode node, std::string_view spelling) {
        const auto symbol = ts_node_symbol(node);
        digest.update(std::as_bytes(std::span{&symbol, 1}));
        digest.update(spelling);
        digest.update(std::string_view{"\0", 1});
    };
    const auto emit = [&](TSNode node) {
        const auto spelling = slice(text, node);
        if (spelling.empty())
            return;
        const std::size_t first = ts_node_start_byte(node), last = ts_node_end_byte(node);
        if (stack.empty()) {
            feed(module.contract, node, spelling);
            if (module_run)
                module.out.origin.back().second = last;
            else
                module.out.origin.emplace_back(first, last);
            module_run = true;
            return;
        }
        bool hidden = false;
        for (auto& scope : stack | std::views::reverse) {
            if (scope.encloses(first, last)) {
                feed(scope.into.get().body, node, spelling);
                hidden = scope.concealed;
            }
            if (!hidden)
                feed(scope.into.get().contract, node, spelling);
        }
    };
    for (cursor walk{start}; walk;) {
        const auto node = walk.node();
        const std::size_t first = ts_node_start_byte(node);
        while (!stack.empty() && stack.back().end <= first)
            stack.pop_back();
        if (at.comment(node)) {
            if (!at.reusable(node))
                emit(node);
            walk.next(false);
            continue;
        }
        const bool wrapped = at.config.nodes.wrapper(ts_node_parent(node));
        const bool local = std::ranges::any_of(stack, [&](const frame& scope) { return scope.concealed && scope.encloses(first, first); });
        if (const auto found = wrapped || local ? std::nullopt : wrapped_scope(at, node)) {
            auto& into =
                open(std::format("{}{}:{}", stack.empty() ? std::string{"syntax:"} : stack.back().into.get().out.id + "/", found->rule.get().kind, found->name),
                     found->rule.get().kind, found->name);
            const std::size_t begin = ts_node_start_byte(found->extent), end = ts_node_end_byte(found->extent);
            into.out.origin.emplace_back(begin, end);
            into.contract.update(std::string_view{"\x1e"});
            frame next{into, end};
            if (const auto body = found->rule.get().function ? complete_function_body(at.config, found->node) : TSNode{}; !ts_node_is_null(body)) {
                const function_scope whole{found->node, body, true};
                next.body = {ts_node_start_byte(body), ts_node_end_byte(body)};
                next.concealed = private_body(at, whole, at, whole);
                into.has_body = true;
                into.body.update(std::string_view{"\x1e"});
                if (next.concealed && at.config.body_contract)
                    into.contract.update(at.config.body_contract->get()(body));
            }
            stack.push_back(next);
            module_run = false;
        }
        if (ts_node_child_count(node) == 0 || at.config.nodes.opaque(node)) {
            emit(node);
            walk.next(false);
        } else
            walk.next();
    }
    return finish();
}

auto parsed_file::classify(const parsed_file& after, std::span<const replacement> edits) const -> edit_classification {
    if (edits.empty())
        return {change_kind::no_op};
    const auto old_text = source_.text(), new_text = after.source_.text();
    std::vector<edit_span> spans;
    spans.reserve(edits.size());
    std::ptrdiff_t shift = 0;
    std::size_t position = 0;
    for (const auto& e : edits | std::views::reverse) {
        if (e.start < position || e.start > e.end || e.end > old_text.size())
            misplaced_edit();
        const auto begin = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(e.start) + shift);
        spans.push_back({e.start, e.end, begin, begin + e.text.size()});
        shift += spans.back().shift();
        position = e.end;
    }
    if (static_cast<std::ptrdiff_t>(old_text.size()) + shift != static_cast<std::ptrdiff_t>(new_text.size()))
        throw std::out_of_range("expected syntax edits to lead to the given text");
    if (!tree_ || !after.tree_ || std::addressof(config_->get()) != std::addressof(after.config_->get()))
        return {};

    const view before{config_->get(), ts_tree_root_node(tree_.get()), old_text, header_, module_interface_};
    const view next{config_->get(), ts_tree_root_node(after.tree_.get()), new_text, after.header_, after.module_interface_};
    const auto same_lines = [&](const edit_span& s) {
        return same_line_breaks(old_text.substr(s.before_begin, s.before_end - s.before_begin), new_text.substr(s.after_begin, s.after_end - s.after_begin));
    };
    if (comment_or_whitespace_only(after) && std::ranges::all_of(spans, [&](const edit_span& s) {
            return same_lines(s) && touched_comments_reusable(before, s.before_begin, s.before_end) &&
                   touched_comments_reusable(next, s.after_begin, s.after_end);
        }))
        return {change_kind::no_op};
    if (!clean() || !after.clean())
        return {};

    const auto moved = [&](std::size_t at) {
        auto result = static_cast<std::ptrdiff_t>(at);
        for (const auto& s : spans)
            if (s.before_end <= at)
                result += s.shift();
        return static_cast<std::size_t>(result);
    };
    edit_classification result{change_kind::no_op};
    const auto record_pair = [&](const found_scope& scope, std::pair<std::size_t, std::size_t> old_range, std::pair<std::size_t, std::size_t> new_range,
                                 bool body_only) {
        auto id = std::format("syntax:{}:{}", scope.rule.get().kind, scope.name);
        for (auto& entry : result.scopes) {
            if (entry.id == id && entry.before_bytes == old_range && entry.after_bytes == new_range) {
                entry.body_only = entry.body_only && body_only;
                return;
            }
        }
        result.scopes.push_back({std::move(id), std::string{scope.rule.get().kind}, std::string{scope.name}, old_range, new_range, body_only});
    };
    const auto combine = [](change_kind a, change_kind b) {
        if (a == change_kind::opaque || b == change_kind::opaque)
            return change_kind::opaque;
        if (a == change_kind::no_op)
            return b;
        if (b == change_kind::no_op)
            return a;
        return a == b ? a : change_kind::declaration;
    };

    for (const auto& s : spans) {
        const auto kind = [&] {
            if (s.before_begin == s.before_end && s.after_begin == s.after_end)
                return change_kind::no_op;
            if (touches_preprocessor(before, s.before_begin, s.before_end) || touches_preprocessor(next, s.after_begin, s.after_end))
                return change_kind::opaque;
            if (same_lines(s)) {
                const auto old_comment = enclosing_comment(before, s.before_begin, s.before_end);
                const auto new_comment = enclosing_comment(next, s.after_begin, s.after_end);
                if (!ts_node_is_null(old_comment) && !ts_node_is_null(new_comment) && ts_node_symbol(old_comment) == ts_node_symbol(new_comment) &&
                    moved(ts_node_start_byte(old_comment)) == ts_node_start_byte(new_comment) &&
                    moved(ts_node_end_byte(old_comment)) == ts_node_end_byte(new_comment) && before.reusable(old_comment) && next.reusable(new_comment))
                    return change_kind::no_op;
            }
            const auto old_function = outer_function(before, s.before_begin, s.before_end);
            const auto new_function = outer_function(next, s.after_begin, s.after_end);
            if (old_function && new_function) {
                const auto old_scope = describe(before, old_function->node), new_scope = describe(next, new_function->node);
                if (old_scope && new_scope && std::addressof(old_scope->rule.get()) == std::addressof(new_scope->rule.get()) &&
                    old_scope->name == new_scope->name && moved(ts_node_start_byte(old_scope->extent)) == ts_node_start_byte(new_scope->extent)) {
                    const bool hidden = old_function->provable && new_function->provable && private_body(before, *old_function, next, *new_function);
                    record_pair(*old_scope, {ts_node_start_byte(old_scope->extent), ts_node_end_byte(old_scope->extent)},
                                {ts_node_start_byte(new_scope->extent), ts_node_end_byte(new_scope->extent)}, hidden);
                    return hidden ? change_kind::private_body : change_kind::declaration;
                }
            }
            bool saw_import = false;
            if (in_import_prefix(before, s.before_begin, s.before_end, saw_import) && in_import_prefix(next, s.after_begin, s.after_end, saw_import) &&
                saw_import)
                return change_kind::imports;
            std::vector<found_scope> old_scopes, new_scopes;
            if (!attribute(before, s.before_begin, s.before_end, old_scopes) || !attribute(next, s.after_begin, s.after_end, new_scopes) ||
                (old_scopes.empty() && new_scopes.empty()))
                return change_kind::opaque;
            std::vector<bool> matched(new_scopes.size(), false);
            for (const auto& scope : old_scopes) {
                const std::pair<std::size_t, std::size_t> old_range{ts_node_start_byte(scope.extent), ts_node_end_byte(scope.extent)};
                std::pair<std::size_t, std::size_t> new_range{};
                auto candidates = std::views::zip(new_scopes, matched);
                const auto found = std::ranges::find_if(candidates, [&](const auto& entry) {
                    const auto& [candidate, taken] = entry;
                    return !taken && std::addressof(candidate.rule.get()) == std::addressof(scope.rule.get()) && candidate.name == scope.name &&
                           moved(old_range.first) == ts_node_start_byte(candidate.extent);
                });
                if (found != candidates.end()) {
                    auto [candidate, taken] = *found;
                    taken = true;
                    new_range = {ts_node_start_byte(candidate.extent), ts_node_end_byte(candidate.extent)};
                }
                record_pair(scope, old_range, new_range, false);
            }
            for (const auto& [scope, taken] : std::views::zip(new_scopes, matched))
                if (!taken)
                    record_pair(scope, {}, {ts_node_start_byte(scope.extent), ts_node_end_byte(scope.extent)}, false);
            return change_kind::declaration;
        }();
        result.kind = combine(result.kind, kind);
    }
    if (result.kind == change_kind::opaque)
        result.scopes.clear();
    return result;
}
}
