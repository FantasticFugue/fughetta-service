export module syntax:rust;
import treesitter;
import std;
import :grammar;

namespace syntax {
struct rust_vocabulary {
    kinds trait_item, attribute_item, function_modifiers, abstract_type;
    TSFieldId name, type, type_parameters, return_type;

    explicit rust_vocabulary(const TSLanguage* language)
        : trait_item(language, {"trait_item"}), attribute_item(language, {"attribute_item"}), function_modifiers(language, {"function_modifiers"}),
          abstract_type(language, {"abstract_type"}), name(field_of(language, "name")), type(field_of(language, "type")),
          type_parameters(field_of(language, "type_parameters")), return_type(field_of(language, "return_type")) {}
};

auto rust_words() -> const rust_vocabulary& {
    static const rust_vocabulary words{tree_sitter_rust()};
    return words;
}

auto rust_scope_name(TSNode node, const scope_rule&, std::string_view text) -> std::string_view {
    const auto& words = rust_words();
    const auto name = field(node, words.name);
    return named_scope(ts_node_is_null(name) ? field(node, words.type) : name, text);
}

auto rust_reusable_comment(std::string_view text) -> bool {
    return !text.starts_with("///") && !text.starts_with("//!") && !text.starts_with("/**") && !text.starts_with("/*!");
}

auto rust_private_body(TSNode function, std::string_view text) -> bool {
    const auto& words = rust_words();
    for (auto node = function; !ts_node_is_null(node); node = ts_node_parent(node)) {
        if (!ts_node_is_null(field(node, words.type_parameters)) || words.trait_item(node))
            return false;
        auto previous = ts_node_prev_named_sibling(node);
        while (!ts_node_is_null(previous) && ts_node_is_extra(previous))
            previous = ts_node_prev_named_sibling(previous);
        if (words.attribute_item(previous))
            return false;
    }
    const auto modifiers = named_child(function, words.function_modifiers);
    if (!ts_node_is_null(modifiers) && (has_word(slice(text, modifiers), "const") || has_word(slice(text, modifiers), "async")))
        return false;
    return !contains_type(field(function, words.return_type), words.abstract_type);
}

auto rust_private(const view& before, const function_scope& old, const view&, const function_scope&) -> bool {
    return rust_private_body(old.node, before.text);
}

auto rust_grammars() -> std::span<const grammar> {
    static constexpr std::string_view rust_extensions[]{".rs"};
    static constexpr scope_rule rust_scopes[]{{"function_item", "function", true}, {"impl_item", "impl"}, {"trait_item", "trait"},
                                              {"struct_item", "struct"},           {"enum_item", "enum"}, {"mod_item", "module"}};
    static const grammar grammars[]{grammar{{.id = language_id::rust,
                                             .extensions = rust_extensions,
                                             .language = tree_sitter_rust,
                                             .scopes = rust_scopes,
                                             .comments = line_and_block_comments,
                                             .body_type = "block",
                                             .scope_name = rust_scope_name,
                                             .reusable_comment = rust_reusable_comment,
                                             .private_body = rust_private}}};
    return grammars;
}
}
