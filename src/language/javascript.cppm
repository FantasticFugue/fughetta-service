export module syntax:javascript;
import treesitter;
import std;
import :grammar;

namespace syntax {
struct javascript_vocabulary {
    kinds variable_declarator, method_definition, class_body, public_field_definition;
    TSFieldId name, type, return_type;

    explicit javascript_vocabulary(const TSLanguage* language)
        : variable_declarator(language, {"variable_declarator"}), method_definition(language, {"method_definition"}), class_body(language, {"class_body"}),
          public_field_definition(language, {"public_field_definition"}), name(field_of(language, "name")), type(field_of(language, "type")),
          return_type(field_of(language, "return_type")) {}
};

auto javascript_words(TSNode node) -> const javascript_vocabulary& {
    static const javascript_vocabulary javascript{tree_sitter_javascript()}, typescript{tree_sitter_typescript()}, tsx{tree_sitter_tsx()};
    const auto language = ts_node_language(node);
    return language == tree_sitter_typescript() ? typescript : language == tree_sitter_tsx() ? tsx : javascript;
}

auto javascript_scope_name(TSNode node, const scope_rule&, std::string_view text) -> std::string_view {
    const auto& words = javascript_words(node);
    auto name = field(node, words.name);
    if (ts_node_is_null(name)) {
        const auto parent = ts_node_parent(node);
        if (words.variable_declarator(parent))
            name = field(parent, words.name);
    }
    return named_scope(name, text);
}

auto typescript_private_body(TSNode function, std::string_view text) -> bool {
    const auto& words = javascript_words(function);
    if (!ts_node_is_null(field(function, words.return_type)))
        return true;
    if (words.method_definition(function) && named_scope(field(function, words.name), text) == "constructor") {
        const auto body = ts_node_parent(function);
        if (!words.class_body(body))
            return false;
        for (std::uint32_t i = 0; i < ts_node_named_child_count(body); ++i) {
            const auto member = ts_node_named_child(body, i);
            if (words.public_field_definition(member) && ts_node_is_null(field(member, words.type)))
                return false;
        }
        return true;
    }
    const auto parent = ts_node_parent(function);
    return words.variable_declarator(parent) && !ts_node_is_null(field(parent, words.type));
}

auto typescript_private(const view& before, const function_scope& old, const view&, const function_scope&) -> bool {
    return typescript_private_body(old.node, before.text);
}

auto javascript_grammars() -> std::span<const grammar> {
    static constexpr std::string_view javascript_extensions[]{".js", ".jsx", ".mjs", ".cjs"};
    static constexpr std::string_view typescript_extensions[]{".ts", ".mts", ".cts"};
    static constexpr std::string_view tsx_extensions[]{".tsx"};
    static constexpr scope_rule javascript_scopes[]{{"function_declaration", "function", true},
                                                    {"generator_function_declaration", "function", true},
                                                    {"function_expression", "function", true},
                                                    {"generator_function", "function", true},
                                                    {"arrow_function", "function", true},
                                                    {"method_definition", "function", true},
                                                    {"class", "class"},
                                                    {"class_declaration", "class"},
                                                    {"abstract_class_declaration", "class"},
                                                    {"interface_declaration", "interface"},
                                                    {"enum_declaration", "enum"},
                                                    {"internal_module", "module"}};
    static const grammar grammars[]{grammar{{.id = language_id::javascript,
                                             .extensions = javascript_extensions,
                                             .language = tree_sitter_javascript,
                                             .scopes = javascript_scopes,
                                             .comments = generic_comments,
                                             .body_type = "statement_block",
                                             .scope_name = javascript_scope_name,
                                             .reusable_comment = c_style_reusable_comment,
                                             .private_body = unconditional_private_body}},
                                    grammar{{.id = language_id::typescript,
                                             .extensions = typescript_extensions,
                                             .language = tree_sitter_typescript,
                                             .scopes = javascript_scopes,
                                             .comments = generic_comments,
                                             .body_type = "statement_block",
                                             .scope_name = javascript_scope_name,
                                             .reusable_comment = c_style_reusable_comment,
                                             .private_body = typescript_private}},
                                    grammar{{.id = language_id::tsx,
                                             .extensions = tsx_extensions,
                                             .language = tree_sitter_tsx,
                                             .scopes = javascript_scopes,
                                             .comments = generic_comments,
                                             .body_type = "statement_block",
                                             .scope_name = javascript_scope_name,
                                             .reusable_comment = c_style_reusable_comment,
                                             .private_body = typescript_private}}};
    return grammars;
}
}
