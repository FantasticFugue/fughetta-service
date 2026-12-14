export module syntax:python;
import treesitter;
import std;
import :grammar;

namespace syntax {
auto python_reusable_comment(std::string_view text) -> bool {
    text.remove_prefix(1);
    const auto begin = text.find_first_not_of(" \t");
    if (begin == std::string_view::npos)
        return true;
    const auto payload = text.substr(begin);
    return !payload.starts_with('!') && !payload.starts_with("noqa") && !payload.starts_with("nosec") && !payload.starts_with("pragma") &&
           !payload.contains("coding") && !payload.contains(':') && !payload.contains('=');
}

struct python_vocabulary {
    kinds yield, nested_scopes;

    explicit python_vocabulary(const TSLanguage* language)
        : yield(language, {"yield"}), nested_scopes(language, {"function_definition", "lambda", "class_definition"}) {}
};

auto python_yields(TSNode body) -> bool {
    static const python_vocabulary words{tree_sitter_python()};
    return contains_type(body, words.yield, words.nested_scopes);
}

auto python_private(const view&, const function_scope& old, const view&, const function_scope& next) -> bool {
    return python_yields(old.body) == python_yields(next.body);
}

auto python_body_contract(TSNode body) -> std::string_view { return python_yields(body) ? "yield" : std::string_view{}; }

auto python_grammars() -> std::span<const grammar> {
    static constexpr std::string_view python_extensions[]{".py", ".pyi"};
    static constexpr scope_rule python_scopes[]{{"function_definition", "function", true}, {"class_definition", "class"}};
    static const grammar grammars[]{grammar{{.id = language_id::python,
                                             .extensions = python_extensions,
                                             .language = tree_sitter_python,
                                             .scopes = python_scopes,
                                             .comments = generic_comments,
                                             .body_type = "block",
                                             .reusable_comment = python_reusable_comment,
                                             .private_body = python_private,
                                             .body_contract = python_body_contract}}};
    return grammars;
}
}
