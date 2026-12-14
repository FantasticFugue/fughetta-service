export module syntax:cpp;
import treesitter;
import std;
import :grammar;

namespace syntax {
struct cpp_vocabulary {
    kinds parenthesized_declarator, reference_declarator, function_declarator, structured_binding, declaration, using_declaration, translation_unit,
        local_boundary, try_statement, compound_statement, preproc_include, module_declaration, inline_declaration, linkage_specification, template_boundary,
        placeholder, trailing_return_type;
    TSFieldId declarator, name, body, parameters, type;
    preprocessor directives;

    explicit cpp_vocabulary(const TSLanguage* language)
        : parenthesized_declarator(language, {"parenthesized_declarator"}), reference_declarator(language, {"reference_declarator"}),
          function_declarator(language, {"function_declarator"}), structured_binding(language, {"structured_binding_declarator"}),
          declaration(language, {"declaration", "type_definition"}), using_declaration(language, {"using_declaration"}),
          translation_unit(language, {"translation_unit"}),
          local_boundary(language, {"compound_statement", "field_declaration_list", "function_definition", "lambda_expression"}),
          try_statement(language, {"try_statement"}), compound_statement(language, {"compound_statement"}), preproc_include(language, {"preproc_include"}),
          module_declaration(language, {"module_declaration"}), inline_declaration(language, {"declaration", "field_declaration"}),
          linkage_specification(language, {"linkage_specification"}), template_boundary(language, {"template_declaration", "field_declaration_list"}),
          placeholder(language, {"placeholder_type_specifier"}), trailing_return_type(language, {"trailing_return_type"}),
          declarator(field_of(language, "declarator")), name(field_of(language, "name")), body(field_of(language, "body")),
          parameters(field_of(language, "parameters")), type(field_of(language, "type")), directives(language) {}
};

auto cpp_words() -> const cpp_vocabulary& {
    static const cpp_vocabulary words{tree_sitter_cpp()};
    return words;
}

auto cpp_declarator_name(TSNode declarator) -> TSNode {
    const auto& words = cpp_words();
    while (!ts_node_is_null(declarator)) {
        auto inner = field(declarator, words.declarator);
        if (ts_node_is_null(inner) && words.parenthesized_declarator(declarator))
            inner = ts_node_named_child(declarator, 0);
        if (ts_node_is_null(inner))
            break;
        declarator = inner;
    }
    return declarator;
}

auto cpp_scope_name(TSNode node, const scope_rule& rule, std::string_view text) -> std::string_view {
    const auto& words = cpp_words();
    if (rule.function)
        return named_scope(cpp_declarator_name(field(node, words.declarator)), text);
    if (words.declaration(node)) {
        auto declared = cpp_declarator_name(field(node, words.declarator));
        if (words.structured_binding(declared))
            declared = ts_node_named_child(declared, 0);
        return named_scope(declared, text);
    }
    if (words.using_declaration(node)) {
        const auto count = ts_node_named_child_count(node);
        if (!count)
            return {};
        auto target = ts_node_named_child(node, count - 1);
        for (auto name = field(target, words.name); !ts_node_is_null(name); name = field(target, words.name))
            target = name;
        return named_scope(target, text);
    }
    return named_scope(field(node, words.name), text);
}

auto cpp_top_level(TSNode node) -> bool {
    const auto& words = cpp_words();
    for (auto parent = ts_node_parent(node); !ts_node_is_null(parent); parent = ts_node_parent(parent)) {
        if (words.translation_unit(parent))
            return true;
        if (words.local_boundary(parent))
            return false;
    }
    return false;
}

auto cpp_function_body(TSNode node) -> TSNode {
    const auto& words = cpp_words();
    auto body = ts_node_child_by_field_id(node, words.body);
    if (ts_node_is_null(body))
        body = named_child(node, words.try_statement);
    if (words.try_statement(body))
        body = ts_node_child_by_field_id(body, words.body);
    return words.compound_statement(body) ? body : TSNode{};
}

auto cpp_directive_end(TSNode node) -> std::uint32_t { return preprocessor_directive_end(cpp_words().directives, node); }

auto cpp_reusable_comment(std::string_view text) -> bool { return c_style_reusable_comment(text) && !text.contains('\\'); }

auto cpp_header_extension(std::string_view path) -> bool {
    const auto name = path.substr(path.find_last_of('/') + 1);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos)
        return false;
    static constexpr std::string_view headers[]{".h", ".hh", ".hpp", ".hxx", ".h++", ".ipp", ".tpp", ".inl"};
    return std::ranges::contains(headers, name.substr(dot));
}

auto cpp_module_extension(std::string_view path) -> bool {
    const auto name = path.substr(path.find_last_of('/') + 1);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos)
        return false;
    static constexpr std::string_view modules[]{".cppm", ".ixx", ".mpp"};
    return std::ranges::contains(modules, name.substr(dot));
}

auto cpp_unqualified_name(TSNode node, std::string_view text) -> std::string_view {
    while (!ts_node_is_null(node)) {
        const auto inner = field(node, cpp_words().name);
        if (ts_node_is_null(inner))
            break;
        node = inner;
    }
    return named_scope(node, text);
}

auto cpp_has_inline_specifier(std::string_view specifiers) -> bool {
    for (const auto word : {"inline", "constexpr", "consteval", "__inline", "__inline__", "__forceinline"})
        if (has_word(specifiers, word))
            return true;
    return false;
}

auto cpp_prefix_of(const view& at) -> const cpp_prefix& {
    if (at.prefix)
        return *at.prefix;
    auto& index = at.prefix.emplace();
    const auto& words = cpp_words();
    for (cursor walk{at.root}; walk;) {
        const auto node = walk.node();
        const auto start = ts_node_start_byte(node);
        if (words.preproc_include(node))
            index.includes.push_back(start);
        else if (words.module_declaration(node) && ts_node_parent(node).id == at.root.id)
            index.modules.emplace_back(start, ts_node_end_byte(node));
        else if (words.inline_declaration(node) && cpp_has_inline_specifier(slice(at.text, node)))
            each_field(node, words.declarator, [&](TSNode declarator) {
                index.declarations.try_emplace(cpp_unqualified_name(cpp_declarator_name(declarator), at.text), start);
                return true;
            });
        walk.next(true);
    }
    return index;
}

auto cpp_prior_declaration(const view& at, TSNode function, std::string_view name) -> bool {
    if (name.empty())
        return true;
    const auto& index = cpp_prefix_of(at);
    const auto limit = ts_node_start_byte(function);
    if (const auto it = index.declarations.find(name); it != index.declarations.end() && it->second < limit)
        return true;
    const auto module = std::ranges::lower_bound(index.modules, limit, {}, &std::pair<std::uint32_t, std::uint32_t>::first);
    if (!at.module_interface && module == index.modules.begin())
        return false;
    const auto include = std::ranges::lower_bound(index.includes, limit);
    if (include == index.includes.begin())
        return false;
    if (module == index.modules.begin() || *std::prev(include) >= std::prev(module)->second)
        return true;
    for (auto parent = ts_node_parent(function); !ts_node_is_null(parent); parent = ts_node_parent(parent))
        if (cpp_words().linkage_specification(parent))
            return true;
    return false;
}

auto cpp_private_body(const view& at, TSNode function) -> bool {
    if (at.header)
        return false;
    const auto& words = cpp_words();
    for (auto parent = ts_node_parent(function); !ts_node_is_null(parent); parent = ts_node_parent(parent))
        if (words.template_boundary(parent))
            return false;
    auto declarator = field(function, words.declarator);
    if (ts_node_is_null(declarator))
        return false;
    const auto specifiers = at.text.substr(ts_node_start_byte(function), ts_node_start_byte(declarator) - ts_node_start_byte(function));
    if (cpp_has_inline_specifier(specifiers))
        return false;
    const auto fn_name = cpp_unqualified_name(cpp_declarator_name(declarator), at.text);
    while (!ts_node_is_null(declarator) && !words.function_declarator(declarator))
        declarator = words.reference_declarator(declarator) || words.parenthesized_declarator(declarator) ? ts_node_named_child(declarator, 0)
                                                                                                          : field(declarator, words.declarator);
    if (ts_node_is_null(declarator) || contains_type(field(declarator, words.parameters), words.placeholder))
        return false;
    const auto type = field(function, words.type);
    if (!ts_node_is_null(type) && has_word(slice(at.text, type), "auto")) {
        const auto trailing = named_child(declarator, words.trailing_return_type);
        if (ts_node_is_null(trailing) || contains_type(trailing, words.placeholder))
            return false;
    }
    return !cpp_prior_declaration(at, function, fn_name);
}

auto cpp_declared_names(TSNode node, const scope_rule&, std::string_view text, std::vector<std::string_view>& names) -> bool {
    const auto& words = cpp_words();
    if (!words.declaration(node))
        return false;
    each_field(node, words.declarator, [&](TSNode declarator) {
        const auto name = cpp_declarator_name(declarator);
        if (words.structured_binding(name))
            for (std::uint32_t member = 0; member < ts_node_named_child_count(name); ++member)
                names.push_back(named_scope(ts_node_named_child(name, member), text));
        else
            names.push_back(named_scope(name, text));
        return true;
    });
    return true;
}

auto cpp_private(const view& before, const function_scope& old, const view&, const function_scope&) -> bool { return cpp_private_body(before, old.node); }

auto cpp_grammars() -> std::span<const grammar> {
    static constexpr std::string_view cpp_extensions[]{".c",   ".cc",  ".cpp", ".cxx", ".c++",  ".h",   ".hh",  ".hpp", ".hxx",
                                                       ".h++", ".ipp", ".tpp", ".inl", ".cppm", ".ixx", ".mpp", ".cu"};
    static constexpr scope_rule cpp_scopes[]{{"function_definition", "function", true},
                                             {"class_specifier", "class"},
                                             {"struct_specifier", "struct"},
                                             {"enum_specifier", "enum"},
                                             {"declaration", "declaration", false, true},
                                             {"type_definition", "alias", false, true},
                                             {"alias_declaration", "alias", false, true},
                                             {"using_declaration", "using", false, true},
                                             {"namespace_definition", "namespace"}};
    static constexpr std::string_view cpp_macro_definitions[]{"preproc_def", "preproc_function_def"};
    static constexpr std::string_view wrappers[]{"export_declaration", "template_declaration"};
    static const grammar grammars[]{grammar{{.id = language_id::cpp,
                                             .extensions = cpp_extensions,
                                             .language = tree_sitter_cpp,
                                             .scopes = cpp_scopes,
                                             .comments = generic_comments,
                                             .body_type = "compound_statement",
                                             .scope_name = cpp_scope_name,
                                             .function_body = cpp_function_body,
                                             .opaque_nodes = cpp_macro_definitions,
                                             .directive_end = cpp_directive_end,
                                             .reusable_comment = cpp_reusable_comment,
                                             .wrappers = wrappers,
                                             .outermost = cpp_top_level,
                                             .private_body = cpp_private,
                                             .declared_names = cpp_declared_names,
                                             .module_units = true}}};
    return grammars;
}
}
