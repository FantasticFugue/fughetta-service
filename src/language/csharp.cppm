export module syntax:csharp;
import treesitter;
import std;
import :grammar;

namespace syntax {
auto csharp_directive_end(TSNode node) -> std::uint32_t {
    static constexpr std::string_view singles[]{"preproc_define", "preproc_undef",   "preproc_line",   "preproc_nullable",  "preproc_pragma",
                                                "preproc_error",  "preproc_warning", "preproc_region", "preproc_endregion", "ignored_directive"};
    static const preprocessor words{tree_sitter_c_sharp(), singles};
    return preprocessor_directive_end(words, node);
}

auto csharp_grammars() -> std::span<const grammar> {
    static constexpr std::string_view csharp_extensions[]{".cs", ".csx"};
    static constexpr scope_rule csharp_scopes[]{{"method_declaration", "function", true},
                                                {"local_function_statement", "function", true},
                                                {"constructor_declaration", "constructor", true},
                                                {"class_declaration", "class"},
                                                {"interface_declaration", "interface"},
                                                {"struct_declaration", "struct"},
                                                {"enum_declaration", "enum"},
                                                {"record_declaration", "record"},
                                                {"namespace_declaration", "namespace"}};
    static const grammar grammars[]{grammar{{.id = language_id::c_sharp,
                                             .extensions = csharp_extensions,
                                             .language = tree_sitter_c_sharp,
                                             .scopes = csharp_scopes,
                                             .comments = generic_comments,
                                             .directive_end = csharp_directive_end,
                                             .reusable_comment = c_style_reusable_comment,
                                             .private_body = unconditional_private_body}}};
    return grammars;
}
}
