export module syntax:grammar;
import treesitter;
import kernel;
import difference;
import content;
import std;

namespace syntax {
struct scope_rule {
    std::string_view node_type, kind;
    bool function = false;
    bool outermost = false;
};

struct view;
struct function_scope;

export enum class language_id : std::uint8_t {
    unknown,
    cpp,
    rust,
    lean,
    python,
    javascript,
    typescript,
    tsx,
    kotlin,
    java,
    c_sharp,
    scala,
    fsharp,
    fsharp_signature
};

class kinds {
    std::vector<TSSymbol> symbols_;

public:
    kinds() = default;
    kinds(const TSLanguage* language, std::span<const std::string_view> names) {
        for (const auto name : names | std::views::filter([](std::string_view name) { return !name.empty(); }))
            for (const bool named : {true, false})
                if (const auto symbol = ts_language_symbol_for_name(language, name.data(), static_cast<std::uint32_t>(name.size()), named))
                    symbols_.push_back(symbol);
    }
    kinds(const TSLanguage* language, std::initializer_list<std::string_view> names)
        : kinds(language, std::span<const std::string_view>{names.begin(), names.size()}) {}

    auto contains(TSSymbol symbol) const -> bool { return std::ranges::contains(symbols_, symbol); }
    auto operator()(TSNode node) const -> bool { return !ts_node_is_null(node) && contains(ts_node_symbol(node)); }
};

auto field_of(const TSLanguage* language, std::string_view name) -> TSFieldId {
    return ts_language_field_id_for_name(language, name.data(), static_cast<std::uint32_t>(name.size()));
}

struct grammar_spec {
    language_id id;
    std::span<const std::string_view> extensions;
    std::reference_wrapper<const TSLanguage*()> language;
    std::span<const scope_rule> scopes;
    std::span<const std::string_view> comments;
    std::string_view body_type{};
    std::optional<std::reference_wrapper<std::string_view(TSNode, const scope_rule&, std::string_view)>> scope_name{};
    std::optional<std::reference_wrapper<TSNode(TSNode)>> function_body{};
    std::span<const std::string_view> opaque_nodes{};
    std::optional<std::reference_wrapper<std::uint32_t(TSNode)>> directive_end{};
    std::optional<std::reference_wrapper<bool(std::string_view)>> reusable_comment{};
    std::string_view comment_sensitive_sequence{};
    std::span<const std::string_view> wrappers{};
    std::optional<std::reference_wrapper<bool(TSNode)>> outermost{};
    std::optional<std::reference_wrapper<bool(const view&, const function_scope&, const view&, const function_scope&)>> private_body{};
    std::optional<std::reference_wrapper<std::string_view(TSNode)>> body_contract{};
    std::optional<std::reference_wrapper<bool(TSNode, const scope_rule&, std::string_view, std::vector<std::string_view>&)>> declared_names{};
    bool module_units = false;
};

inline constexpr std::string_view generic_comments[]{"comment"};
inline constexpr std::string_view line_and_block_comments[]{"line_comment", "block_comment"};
inline constexpr std::string_view import_names[]{"preproc_include", "import_declaration", "import_statement", "import_from_statement",    "import_header",
                                                 "import_list",     "using_directive",    "use_declaration",  "extern_crate_declaration", "open_decl"};
inline constexpr std::string_view prefix_names[]{"module_declaration", "global_module_fragment", "package_declaration", "package_header", "preproc_call",
                                                 "preproc_def",        "preproc_function_def"};

struct node_kinds {
    kinds comment, opaque, wrapper, body, import, import_prefix, macro_definition, statement, string, inner_attribute, exported, module, module_import;

    node_kinds(const grammar_spec& spec, const TSLanguage* language)
        : comment(language, spec.comments), opaque(language, spec.opaque_nodes), wrapper(language, spec.wrappers), body(language, {spec.body_type}),
          import(language, import_names), import_prefix(language, std::array<std::span<const std::string_view>, 3>{import_names, spec.comments, prefix_names} |
                                                                      std::views::join | std::ranges::to<std::vector>()),
          macro_definition(language, {"preproc_def", "preproc_function_def"}), statement(language, {"expression_statement"}), string(language, {"string"}),
          inner_attribute(language, {"inner_attribute_item"}), exported(language, {"export_declaration"}), module(language, {"module_declaration"}),
          module_import(language, {"import_declaration"}) {}
};

struct node_fields {
    TSFieldId name, body, partition;

    explicit node_fields(const TSLanguage* language)
        : name(field_of(language, "name")), body(field_of(language, "body")), partition(field_of(language, "partition")) {}
};

struct grammar : grammar_spec {
    node_kinds nodes;
    node_fields fields;
    std::vector<std::pair<kinds, std::reference_wrapper<const scope_rule>>> rules;

    explicit grammar(const grammar_spec& spec) : grammar_spec(spec), nodes(spec, spec.language()), fields(spec.language()) {
        for (const auto& rule : spec.scopes)
            rules.emplace_back(kinds{spec.language(), {rule.node_type}}, std::cref(rule));
    }

    auto rule_for(TSNode node) const -> std::optional<std::reference_wrapper<const scope_rule>> {
        if (ts_node_is_null(node))
            return std::nullopt;
        const auto symbol = ts_node_symbol(node);
        const auto found = std::ranges::find_if(rules, [&](const auto& entry) { return entry.first.contains(symbol); });
        return found == rules.end() ? std::nullopt : std::optional{found->second};
    }
};

using tree_ptr = std::unique_ptr<TSTree, decltype(&ts_tree_delete)>;

struct source {
    std::string_view plain{};
    std::optional<std::reference_wrapper<const crdt::visible_text>> pieces{};
    auto size() const { return pieces ? pieces->get().size() : plain.size(); }
    auto text() const { return pieces ? pieces->get().text() : plain; }
    auto chunk(std::size_t offset) const -> std::string_view {
        if (pieces)
            return pieces->get().chunk(offset);
        return offset < plain.size() ? plain.substr(offset) : std::string_view{};
    }
};

auto parse(const grammar& config, source input, const tree_ptr& previous = tree_ptr{nullptr, ts_tree_delete}) -> tree_ptr {
    tree_ptr tree{nullptr, ts_tree_delete};
    if (!std::in_range<std::uint32_t>(input.size()))
        return tree;
    thread_local const std::unique_ptr<TSParser, decltype(&ts_parser_delete)> parser{ts_parser_new(), ts_parser_delete};
    if (parser && ts_parser_set_language(parser.get(), config.language())) {
        TSInput reader{.payload = &input,
                       .read = [](void* payload, std::uint32_t offset, TSPoint, std::uint32_t* count) -> const char* {
                           const auto bytes = static_cast<const source*>(payload)->chunk(offset);
                           *count = static_cast<std::uint32_t>(bytes.size());
                           return bytes.data();
                       },
                       .encoding = TSInputEncodingUTF8,
                       .decode = nullptr};
        tree.reset(ts_parser_parse(parser.get(), previous.get(), reader));
    }
    return tree;
}

auto same_bytes(const source& left, std::size_t at, const source& right, std::size_t from, std::size_t count) -> bool {
    while (count) {
        const auto a = left.chunk(at), b = right.chunk(from);
        const auto step = std::min({a.size(), b.size(), count});
        if (step == 0 || (a.data() != b.data() && a.substr(0, step) != b.substr(0, step)))
            return false;
        at += step;
        from += step;
        count -= step;
    }
    return true;
}

[[noreturn]] void misplaced_edit() { throw std::out_of_range("expected ordered syntax edits within the source"); }

auto transforms(const source& before, const source& after, std::span<const difference::replacement> edits) -> bool {
    std::size_t old_pos = 0, new_pos = 0;
    for (const auto& e : edits | std::views::reverse) {
        if (e.start < old_pos || e.start > e.end || e.end > before.size())
            misplaced_edit();
        const auto kept = e.start - old_pos;
        if (new_pos + kept + e.text.size() > after.size() || !same_bytes(before, old_pos, after, new_pos, kept) ||
            !same_bytes(source{e.text}, 0, after, new_pos + kept, e.text.size()))
            return false;
        old_pos = e.end;
        new_pos += kept + e.text.size();
    }
    return after.size() - new_pos == before.size() - old_pos && same_bytes(before, old_pos, after, new_pos, before.size() - old_pos);
}

class cursor {
    TSTreeCursor position_;
    bool active_ = true;

public:
    explicit cursor(TSNode root) : position_(ts_tree_cursor_new(root)) {}
    cursor(const cursor&) = delete;
    auto operator=(const cursor&) -> cursor& = delete;
    ~cursor() { ts_tree_cursor_delete(&position_); }

    auto node() const -> TSNode { return ts_tree_cursor_current_node(&position_); }
    explicit operator bool() const { return active_; }

    void next(bool descend = true) {
        if (descend && ts_tree_cursor_goto_first_child(&position_))
            return;
        do {
            if (ts_tree_cursor_goto_next_sibling(&position_))
                return;
        } while (ts_tree_cursor_goto_parent(&position_));
        active_ = false;
    }
};

auto slice(std::string_view text, TSNode node) -> std::string_view {
    const auto begin = ts_node_start_byte(node);
    return text.substr(begin, ts_node_end_byte(node) - begin);
}

template <class visitor_type> void each_field(TSNode node, TSFieldId id, visitor_type&& visit) {
    if (!id)
        return;
    auto position = ts_tree_cursor_new(node);
    if (ts_tree_cursor_goto_first_child(&position)) {
        do {
            if (ts_tree_cursor_current_field_id(&position) == id && !visit(ts_tree_cursor_current_node(&position)))
                break;
        } while (ts_tree_cursor_goto_next_sibling(&position));
    }
    ts_tree_cursor_delete(&position);
}

auto field(TSNode node, TSFieldId id) -> TSNode {
    auto child = ts_node_child_by_field_id(node, id);
    if (ts_node_is_null(child) || !ts_node_is_extra(child))
        return child;
    child = {};
    each_field(node, id, [&](TSNode candidate) {
        if (ts_node_is_extra(candidate))
            return true;
        child = candidate;
        return false;
    });
    return child;
}

auto named_child(TSNode node, const kinds& type) -> TSNode {
    for (std::uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
        const auto child = ts_node_named_child(node, i);
        if (type(child))
            return child;
    }
    return {};
}

auto named_scope(TSNode name, std::string_view text) -> std::string_view {
    return ts_node_is_null(name) || ts_node_is_missing(name) ? std::string_view{} : slice(text, name);
}

inline constexpr std::string_view single_directive_names[]{"preproc_def", "preproc_function_def", "preproc_include", "preproc_call", "#else", "#endif"};

struct preprocessor {
    kinds single, conditional, defined;
    TSFieldId condition, name;

    explicit preprocessor(const TSLanguage* language, std::span<const std::string_view> singles = {})
        : single(language,
                 std::array<std::span<const std::string_view>, 2>{single_directive_names, singles} | std::views::join | std::ranges::to<std::vector>()),
          conditional(language, {"preproc_if", "preproc_elif", "preproc_if_in_attribute_list"}), defined(language, {"preproc_ifdef", "preproc_elifdef"}),
          condition(field_of(language, "condition")), name(field_of(language, "name")) {}
};

auto preprocessor_directive_end(const preprocessor& words, TSNode node) -> std::uint32_t {
    if (words.single(node))
        return ts_node_end_byte(node);

    TSNode argument{};
    if (words.conditional(node))
        argument = ts_node_child_by_field_id(node, words.condition);
    else if (words.defined(node))
        argument = ts_node_child_by_field_id(node, words.name);
    else
        return 0;
    const auto end = ts_node_is_null(argument) || ts_node_is_missing(argument) ? ts_node_child(node, 0) : argument;
    return ts_node_is_null(end) ? 0 : ts_node_end_byte(end);
}

auto c_style_reusable_comment(std::string_view text) -> bool {
    if ((!text.starts_with("//") && !text.starts_with("/*")) || text.starts_with("///") || text.starts_with("/**") || text.starts_with("//>"))
        return false;
    return !text.contains('@') && !text.contains('#') && !text.contains(':');
}

auto complete_function_body(const grammar& config, TSNode node) -> TSNode {
    const auto body = config.function_body ? config.function_body->get()(node) : field(node, config.fields.body);
    const bool complete =
        !ts_node_is_null(body) && !ts_node_is_missing(body) && !ts_node_has_error(body) && (config.body_type.empty() || config.nodes.body(body));
    return complete ? body : TSNode{};
}

auto touches(std::size_t begin, std::size_t end, std::size_t first, std::size_t last) -> bool {
    return begin == end ? first < begin && begin < last : begin < last && first < end;
}

auto descendant(TSNode root, std::size_t begin, std::size_t end) -> TSNode {
    return ts_node_descendant_for_byte_range(root, static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(end));
}

auto has_word(std::string_view text, std::string_view word) -> bool {
    const auto identifier = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    for (auto at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1))
        if ((at == 0 || !identifier(text[at - 1])) && (at + word.size() == text.size() || !identifier(text[at + word.size()])))
            return true;
    return false;
}

auto contains_type(TSNode node, const kinds& type, const kinds& skip = {}) -> bool {
    if (ts_node_is_null(node))
        return false;
    for (cursor walk{node}; walk;) {
        const auto current = walk.node();
        if (type(current))
            return true;
        walk.next(!skip(current));
    }
    return false;
}

struct cpp_prefix {
    std::unordered_map<std::string_view, std::uint32_t> declarations;
    std::vector<std::uint32_t> includes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> modules;
};

struct view {
    const grammar& config;
    TSNode root;
    std::string_view text;
    bool header = false;
    bool module_interface = false;
    mutable std::optional<cpp_prefix> prefix{};

    auto comment(TSNode node) const -> bool { return config.nodes.comment(node); }
    auto reusable(TSNode comment) const -> bool { return config.reusable_comment.value_or(c_style_reusable_comment)(slice(text, comment)); }
};

struct function_scope {
    TSNode node, body;
    bool provable;
};

auto unconditional_private_body(const view&, const function_scope&, const view&, const function_scope&) -> bool { return true; }
}
