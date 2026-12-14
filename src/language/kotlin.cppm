export module syntax:kotlin;
import treesitter;
import std;
import :grammar;

namespace syntax {
struct kotlin_vocabulary {
    kinds simple_identifier, type_identifier, function_body;

    explicit kotlin_vocabulary(const TSLanguage* language)
        : simple_identifier(language, {"simple_identifier"}), type_identifier(language, {"type_identifier"}), function_body(language, {"function_body"}) {}
};

auto kotlin_words() -> const kotlin_vocabulary& {
    static const kotlin_vocabulary words{tree_sitter_kotlin()};
    return words;
}

auto kotlin_scope_name(TSNode node, const scope_rule& rule, std::string_view text) -> std::string_view {
    const auto& words = kotlin_words();
    return named_scope(named_child(node, rule.function ? words.simple_identifier : words.type_identifier), text);
}

auto kotlin_function_body(TSNode node) -> TSNode { return named_child(node, kotlin_words().function_body); }

auto kotlin_private(const view& before, const function_scope& old, const view& after, const function_scope& next) -> bool {
    const auto signature = before.text.substr(ts_node_start_byte(old.node), ts_node_start_byte(old.body) - ts_node_start_byte(old.node));
    const auto independent = [](std::string_view body) { return body.starts_with("{") && !has_word(body, "contract"); };
    return !has_word(signature, "inline") && independent(slice(before.text, old.body)) && independent(slice(after.text, next.body));
}

auto kotlin_grammars() -> std::span<const grammar> {
    static constexpr std::string_view kotlin_extensions[]{".kt", ".kts"};
    static constexpr scope_rule kotlin_scopes[]{
        {"function_declaration", "function", true}, {"class_declaration", "class"}, {"object_declaration", "object"}, {"companion_object", "object"}};
    static constexpr std::string_view kotlin_comments[]{"line_comment", "multiline_comment"};
    static const grammar grammars[]{grammar{{.id = language_id::kotlin,
                                             .extensions = kotlin_extensions,
                                             .language = tree_sitter_kotlin,
                                             .scopes = kotlin_scopes,
                                             .comments = kotlin_comments,
                                             .body_type = "function_body",
                                             .scope_name = kotlin_scope_name,
                                             .function_body = kotlin_function_body,
                                             .reusable_comment = c_style_reusable_comment,
                                             .private_body = kotlin_private}}};
    return grammars;
}
}
