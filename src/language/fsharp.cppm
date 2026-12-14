export module syntax:fsharp;
import treesitter;
import std;
import :grammar;

namespace syntax {
inline constexpr std::string_view fsharp_single_directives[]{"compiler_directive_decl", "fsi_directive_decl", "preproc_line"};

struct fsharp_vocabulary {
    std::array<kinds, 3> lefts;
    std::array<kinds, 4> identifiers;
    kinds identifier, function_or_value_defn, preproc_if;
    TSFieldId name, body;
    preprocessor directives;

    explicit fsharp_vocabulary(const TSLanguage* language)
        : lefts{kinds{language, {"function_declaration_left"}}, kinds{language, {"value_declaration_left"}}, kinds{language, {"type_name"}}},
          identifiers{kinds{language, {"identifier"}}, kinds{language, {"op_identifier"}}, kinds{language, {"active_pattern"}},
                      kinds{language, {"long_identifier"}}},
          identifier(language, {"identifier"}), function_or_value_defn(language, {"function_or_value_defn"}), preproc_if(language, {"preproc_if"}),
          name(field_of(language, "name")), body(field_of(language, "body")), directives(language, fsharp_single_directives) {}
};

auto fsharp_words(TSNode node) -> const fsharp_vocabulary& {
    static const fsharp_vocabulary implementation{tree_sitter_fsharp()}, signature{tree_sitter_fsharp_signature()};
    return ts_node_language(node) == tree_sitter_fsharp_signature() ? signature : implementation;
}

auto fsharp_scope_name(TSNode node, const scope_rule&, std::string_view text) -> std::string_view {
    const auto& words = fsharp_words(node);
    auto name = field(node, words.name);
    if (!ts_node_is_null(name))
        return named_scope(name, text);

    for (const auto& type : words.lefts) {
        const auto left = named_child(node, type);
        if (ts_node_is_null(left))
            continue;
        for (const auto& identifier : words.identifiers) {
            name = named_child(left, identifier);
            if (!ts_node_is_null(name))
                return named_scope(name, text);
        }
    }
    return named_scope(named_child(node, words.identifier), text);
}

auto fsharp_function_body(TSNode node) -> TSNode {
    const auto& words = fsharp_words(node);
    if (words.function_or_value_defn(node) && ts_node_is_null(named_child(node, words.lefts.front())))
        return {};
    return field(node, words.body);
}

auto fsharp_directive_end(TSNode node) -> std::uint32_t {
    const auto& words = fsharp_words(node);
    if (words.preproc_if(node)) {
        TSNode condition{};
        each_field(node, words.directives.condition, [&](TSNode child) {
            condition = child;
            return true;
        });
        if (!ts_node_is_null(condition))
            return ts_node_end_byte(condition);
    }
    return preprocessor_directive_end(words.directives, node);
}

auto fsharp_reusable_comment(std::string_view text) -> bool {
    return text.starts_with("(*") ? !text.contains('@') && !text.contains('#') && !text.contains(':') : c_style_reusable_comment(text);
}

auto fsharp_grammars() -> std::span<const grammar> {
    static constexpr std::string_view fsharp_extensions[]{".fs", ".fsx", ".fsscript"};
    static constexpr std::string_view fsharp_signature_extensions[]{".fsi"};
    static constexpr scope_rule fsharp_scopes[]{{"function_or_value_defn", "binding", true},
                                                {"method_or_prop_defn", "member", true},
                                                {"member_defn", "member"},
                                                {"anon_type_defn", "type"},
                                                {"record_type_defn", "record"},
                                                {"union_type_defn", "union"},
                                                {"enum_type_defn", "enum"},
                                                {"interface_type_defn", "interface"},
                                                {"type_abbrev_defn", "type"},
                                                {"named_module", "module"},
                                                {"module_defn", "module"},
                                                {"namespace", "namespace"}};
    static const grammar grammars[]{grammar{{.id = language_id::fsharp,
                                             .extensions = fsharp_extensions,
                                             .language = tree_sitter_fsharp,
                                             .scopes = fsharp_scopes,
                                             .comments = line_and_block_comments,
                                             .scope_name = fsharp_scope_name,
                                             .function_body = fsharp_function_body,
                                             .directive_end = fsharp_directive_end,
                                             .reusable_comment = fsharp_reusable_comment}},
                                    grammar{{.id = language_id::fsharp_signature,
                                             .extensions = fsharp_signature_extensions,
                                             .language = tree_sitter_fsharp_signature,
                                             .scopes = fsharp_scopes,
                                             .comments = line_and_block_comments,
                                             .scope_name = fsharp_scope_name,
                                             .directive_end = fsharp_directive_end,
                                             .reusable_comment = fsharp_reusable_comment}}};
    return grammars;
}
}
