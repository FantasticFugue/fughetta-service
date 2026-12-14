export module syntax:java;
import treesitter;
import std;
import :grammar;

namespace syntax {

auto java_grammars() -> std::span<const grammar> {
    static constexpr std::string_view java_extensions[]{".java"};
    static constexpr scope_rule java_scopes[]{{"method_declaration", "function", true},
                                              {"constructor_declaration", "constructor", true},
                                              {"compact_constructor_declaration", "constructor", true},
                                              {"class_declaration", "class"},
                                              {"interface_declaration", "interface"},
                                              {"annotation_type_declaration", "interface"},
                                              {"enum_declaration", "enum"},
                                              {"record_declaration", "record"}};
    static const grammar grammars[]{grammar{{.id = language_id::java,
                                             .extensions = java_extensions,
                                             .language = tree_sitter_java,
                                             .scopes = java_scopes,
                                             .comments = line_and_block_comments,
                                             .reusable_comment = c_style_reusable_comment,
                                             .comment_sensitive_sequence = "\\u",
                                             .private_body = unconditional_private_body}}};
    return grammars;
}
}
