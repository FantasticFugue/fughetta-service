export module syntax:scala;
import treesitter;
import std;
import :grammar;

namespace syntax {

auto scala_grammars() -> std::span<const grammar> {
    static constexpr std::string_view scala_extensions[]{".scala", ".sc"};
    static constexpr scope_rule scala_scopes[]{
        {"function_definition", "function", true}, {"function_declaration", "function"}, {"class_definition", "class"}, {"trait_definition", "trait"},
        {"object_definition", "object"},           {"enum_definition", "enum"}};
    static constexpr std::string_view scala_comments[]{"comment", "block_comment"};
    static const grammar grammars[]{grammar{{.id = language_id::scala,
                                             .extensions = scala_extensions,
                                             .language = tree_sitter_scala,
                                             .scopes = scala_scopes,
                                             .comments = scala_comments,
                                             .reusable_comment = c_style_reusable_comment}}};
    return grammars;
}
}
