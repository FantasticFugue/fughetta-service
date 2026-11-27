export module jvm;
import std;
import number;
import evaluation;
import coroutine;
import constants;
import content;
import durability;
import json;
import records;
import channels;
import enumeration;
import projectmodel;
import publicrecord;
import toolchain;
import host;
import native;
import kmetadata;
import scala;
export import provider;
export import jvmclass;

export namespace jvm {
class reader;
} // namespace jvm

export namespace language {
// Class files and the archives that hold them.
template <> struct domain<"jvm"> {
    static constexpr std::string_view name = "jvm", artifact = "jvm_artifact";
};
template <> struct server<"jvm-artifact"> : reads<domain<"jvm">, optional_input<"project_model", "project_model">> {
    using adapter = jvm::reader;
    struct options {
        std::string module;
        unsigned java_release = 0;
        std::string metadata_helper{}, metadata_executable = "java";
        // The frontend whose identities name a library's declarations; omitted, the one whose source facts are installed.
        std::string source_provider{};
        std::string sdk{}, sdk_archive{};
    };
    static constexpr std::array<std::string_view, 5> facts{"symbols", "types", "definitions", "references", "relations"};
    static constexpr std::string_view update_granularity = "class";
    static auto sdk_only(const options& o) -> bool { return !o.sdk.empty(); }
    static auto required_inputs(const options& o) -> std::vector<std::string> {
        if (!o.sdk.empty())
            return {};
        return o.metadata_helper.empty() || !o.source_provider.empty() ? std::vector<std::string>{"artifact"}
                                                                       : std::vector<std::string>{"artifact", "source_facts"};
    }
    // Kotlin metadata in a class file gives its declarations Kotlin's spellings.
    static auto conventions() -> std::vector<semantic::language_conventions> {
        auto scala = server<"scala">::conventions();
        scala.front().type_domain = "jvm";
        return {{.language = "jvm", .visibility = {"public", "protected", "package", "private"}},
                {.language = "kotlin",
                 .visibility = {"PUBLIC", "INTERNAL", "PROTECTED", "PACKAGE_PROTECTED", "PACKAGE_PRIVATE", "PRIVATE_TO_THIS", "PRIVATE", "LOCAL"},
                 .value_wrappers = {"kotlin.Result", "kotlinx.coroutines.Deferred"},
                 .type_domain = "jvm",
                 .wrapper_arguments = "<",
                 .scope_edges = {"base", "import"}},
                std::move(scala.front())};
    }
    static auto channels() -> std::vector<semantic::channel_definition> {
        return {{.name = "declarations", .projections = {std::string{"symbols"}, std::string{"types"}}},
                {.name = "relations", .projections = {std::string{"references"}, std::string{"relations"}}},
                linkage_channel()};
    }
    static auto input_validators() -> std::vector<input_validator> {
        return {{"jvm/class",
                 [](const semantic::input_object& required, std::span<const semantic::input_object> installed) {
                     return !required.object.empty() && std::ranges::contains(installed, required);
                 }},
                {"jvm/inventory",
                 [](const semantic::input_object& required, std::span<const semantic::input_object> installed) {
                     return !required.object.empty() && std::ranges::contains(installed, required);
                 }},
                {"jvm/lookup",
                 [](const semantic::input_object& required, std::span<const semantic::input_object> installed) {
                     return !required.object.empty() && std::ranges::contains(installed, required);
                 }},
                {"jvm/dispatch", [](const semantic::input_object& required, std::span<const semantic::input_object> installed) {
                     return !required.object.empty() && std::ranges::contains(installed, required);
                 }}};
    }
    static auto requirements(const options& o) -> builds::requirements {
        if (!o.sdk.empty())
            return {.sdks = {{o.sdk, {}}}};
        return o.metadata_helper.empty() ? builds::requirements{} : builds::tools({o.metadata_executable, o.metadata_helper});
    }
    static auto executes_project_code(const options& o) -> bool { return builds::in_project({o.metadata_executable, o.metadata_helper}); }
    static void validate(const options& o) {
        if (o.module.empty())
            throw std::invalid_argument("JVM artifact module is required");
        if (o.sdk.empty() != o.sdk_archive.empty())
            throw std::invalid_argument("JVM SDK analysis requires an SDK and archive path");
        if (!o.sdk.empty()) {
            toolchain::require_sdk({o.sdk, {}});
            content::checked_path(o.sdk_archive);
            if (!o.metadata_helper.empty() || !o.source_provider.empty())
                throw std::invalid_argument("JVM SDK analysis reads only its installed archive");
        }
        if (!o.metadata_helper.empty()) {
            if (o.metadata_executable.empty())
                throw std::invalid_argument("Kotlin metadata requires its executable");
            (void)requirements(o);
        }
    }
    static auto launch(const options& o, const std::vector<builds::context>& inputs) -> program {
        if (!o.sdk.empty()) {
            if (!inputs.empty())
                throw std::invalid_argument("JVM SDK analysis does not take build inputs");
            return {.provider = "jvm-artifact", .initialization = json::to_value(std::tuple{o.sdk_archive, std::optional<std::string>{}, o})};
        }
        const builds::context* artifact = nullptr;
        std::optional<std::string> model;
        for (const auto& input : inputs) {
            if (input.type == "jvm_artifact") {
                if (artifact)
                    throw std::invalid_argument("JVM reader requires one jvm_artifact input");
                artifact = &input;
            } else if (input.type == "project_model") {
                if (model)
                    throw std::invalid_argument("JVM reader requires at most one project_model input");
                model = input.path;
            } else
                throw std::invalid_argument("JVM reader received an unsupported build input");
        }
        if (!artifact)
            throw std::invalid_argument("JVM reader requires one jvm_artifact input");
        program out{.provider = "jvm-artifact", .initialization = json::to_value(std::tuple{artifact->path, model, o})};
        if (!o.metadata_helper.empty()) {
            out.commands["metadata"] = {o.metadata_executable, "-jar", builds::tool(o.metadata_helper), "--jvm-metadata"};
            out.executables = {o.metadata_helper};
        }
        return out;
    }
};
static_assert(domain_reader<server<"jvm-artifact">>);
} // namespace language

export namespace jvm {
struct dispatch_target {
    std::string owner, name, descriptor;
};
using dispatch_index = std::map<std::string, std::vector<dispatch_target>, std::less<>>;
struct artifact_owner {
    std::string container, module;
};
using class_owners = std::map<std::string, artifact_owner, std::less<>>;
inline auto local_prefix(const semantic::recipe& recipe, const std::string& container) -> std::string {
    return semantic::context_identifier(recipe) + ":" + content::hash_of(container).str() + ":";
}
inline auto records(const std::vector<object>& objects, semantic::recipe recipe, const std::string& module, const std::string& digest,
                    std::string container = {}, const std::vector<object>& inventory = {}, const class_owners& owners = {},
                    const dispatch_index& dispatches = {}) -> semantic::shard {
    if (container.empty())
        container = recipe.unit.name;
    auto context_recipe = recipe;
    context_recipe.unit.name = container;
    context_recipe.unit.kind = semantic::unit_kind::artifact;
    semantic::shard out;
    out.unit = semantic::make_unit(recipe, semantic::context_identifier(context_recipe));
    out.unit.direct_inputs = {{semantic::input_kind::artifact, recipe.unit.name, digest}};
    out.unit.observed_dependencies = {{.kind = semantic::dependency_kind::artifact, .project = recipe.unit.project, .key = recipe.unit.name, .value = digest}};
    out.unit.coverage.available = {
        {.modules = {module},
         .contexts = {out.unit.context},
         .facts = {std::string{"symbols"}, std::string{"types"}, std::string{"definitions"}, std::string{"references"}, std::string{"relations"}}}};
    auto ownership = semantic::ownership{out.unit.id, out.unit.context, {.provider = "jvm-artifact", .kind = std::string{"artifact"}}};
    std::map<std::string, std::size_t, std::less<>> symbols;
    auto symbol = [&](const std::string& key, const std::string& name, semantic::symbol_kind kind, std::optional<std::string> owner = {}) -> std::string {
        if (symbols.contains(key))
            return key;
        symbols[key] = out.symbols.size();
        auto declared_container = container, declared_module = module;
        if (const auto found = owners.find(owner.value_or(key)); found != owners.end()) {
            declared_container = found->second.container;
            declared_module = found->second.module;
        }
        semantic::native_identity identity{recipe.unit.project, declared_module, "jvm-artifact", "jvm",
                                           json::write(std::tuple{recipe.options, declared_container, key})};
        out.identities.push_back({identity, key, {}});
        out.symbols.push_back({.id = key,
                               .ownership = ownership,
                               .language = "jvm",
                               .domain = "jvm",
                               .module = declared_module,
                               .name = name,
                               .qualified_name = key,
                               .kind = kind,
                               .owner = owner,
                               .modifiers = {"import"},
                               .native_key = identity});
        return key;
    };
    std::map<std::string, semantic::records::type, std::less<>> types;
    std::function<std::string(std::string_view, std::size_t&)> type;
    type = [&](std::string_view descriptor, std::size_t& at) -> std::string {
        const auto begin = at;
        if (at >= descriptor.size())
            throw std::invalid_argument("incomplete JVM descriptor");
        auto code = descriptor[at++];
        semantic::records::type record;
        record.domain = "jvm";
        if (code == '[') {
            record.kind = semantic::type_kind::make<"array">();
            record.arguments = {type(descriptor, at)};
        } else if (code == 'L') {
            auto end = descriptor.find(';', at);
            if (end == std::string_view::npos)
                throw std::invalid_argument("unterminated JVM object descriptor");
            auto name = std::string{descriptor.substr(at, end - at)};
            at = end + 1;
            record.kind = semantic::type_kind::make<"named">();
            record.name = name;
            record.declaration = symbol(name, name, semantic::symbol_kind::make<"type">());
        } else {
            static const std::map<char, std::string> names{{'V', "void"}, {'Z', "boolean"}, {'B', "byte"},  {'C', "char"},  {'S', "short"},
                                                           {'I', "int"},  {'J', "long"},    {'F', "float"}, {'D', "double"}};
            if (!names.contains(code))
                throw std::invalid_argument("invalid JVM type descriptor");
            record.kind = semantic::type_kind::make<"primitive">();
            record.name = names.at(code);
        }
        record.id = std::string{descriptor.substr(begin, at - begin)};
        auto id = record.id;
        types.try_emplace(id, std::move(record));
        return id;
    };
    auto signature = [&](const std::string& descriptor) -> std::string {
        std::size_t at = 0;
        if (!descriptor.starts_with('('))
            return type(descriptor, at);
        ++at;
        semantic::records::type record{.id = descriptor, .domain = "jvm", .kind = semantic::type_kind::make<"function">()};
        record.parameter_groups.emplace_back();
        while (at < descriptor.size() && descriptor[at] != ')')
            record.parameter_groups.back().parameters.push_back({.type = type(descriptor, at)});
        if (at == descriptor.size())
            throw std::invalid_argument("unterminated JVM method descriptor");
        ++at;
        record.return_type = type(descriptor, at);
        types.try_emplace(descriptor, std::move(record));
        return descriptor;
    };
    auto method_key = [](const std::string& owner, const std::string& name, const std::string& descriptor) { return owner + "." + name + descriptor; };
    // Seed definitions before following calls, so intra-artifact targets share their declaration IDs.
    for (const auto& object : objects) {
        symbol(object.name, object.name, semantic::symbol_kind::make<"type">());
        for (const auto& member : object.members)
            symbol(method_key(object.name, member.name, member.descriptor), member.name,
                   member.method ? (member.name == "<init>" ? semantic::symbol_kind::make<"constructor">() : semantic::symbol_kind::make<"method">())
                                 : "variable",
                   object.name);
    }
    for (const auto& object : objects) {
        std::optional<std::string> class_type;
        if (!object.signature.empty()) {
            class_signature parser{object.signature, object.name, types};
            class_type = parser.parse();
        }
        auto& klass = out.symbols.at(symbols.at(object.name));
        klass.modifiers.clear();
        klass.type = class_type;
        klass.extensions = {
            {"jvm.access_flags", std::int64_t{object.flags}}, {"jvm.signature", object.signature}, {"jvm.annotations", json::to_value(object.annotations)}};
        out.occurrences.push_back({.id = object.name + ":definition",
                                   .ownership = ownership,
                                   .symbol = object.name,
                                   .location = {.artifact = semantic::artifact_location{digest, module, object.entry, 0}},
                                   .roles = {std::string{"definition"}}});
        auto inherit = [&](const std::string& parent, semantic::relation_kind kind) {
            if (parent.empty())
                return;
            auto target = symbol(parent, parent, semantic::symbol_kind::make<"type">());
            out.relations.push_back({.id = object.name + ":" + kind.str() + ":" + parent,
                                     .kind = kind,
                                     .ownership = ownership,
                                     .from = object.name,
                                     .to = target,
                                     .resolution = std::string{"resolved"},
                                     .from_context = out.unit.context,
                                     .to_context = out.unit.context});
        };
        inherit(object.parent, semantic::relation_kind::make<"inherits">());
        for (const auto& parent : object.interfaces)
            inherit(parent, semantic::relation_kind::make<"implements">());
        for (const auto& member : object.members) {
            const auto key = method_key(object.name, member.name, member.descriptor);
            const auto member_type = signature(member.descriptor);
            auto& row = out.symbols.at(symbols.at(key));
            row.type = member_type;
            row.modifiers.clear();
            row.visibility = member.flags & 1 ? "public" : member.flags & 2 ? "private" : member.flags & 4 ? "protected" : "package";
            for (auto [mask, name] : std::initializer_list<std::pair<unsigned, const char*>>{
                     {8, "static"}, {16, "final"}, {256, "native"}, {1024, "abstract"}, {4096, "synthetic"}})
                if (member.flags & mask)
                    row.modifiers.push_back(name);
            row.extensions = {{"jvm.class", object.name}, {"jvm.descriptor", member.descriptor}, {"jvm.signature", member.signature}};
            row.extensions["jvm.annotations"] = json::to_value(member.annotations);
            if (member.constant)
                row.extensions["jvm.constant"] = *member.constant;
            out.occurrences.push_back(
                {.id = key + ":definition",
                 .ownership = ownership,
                 .symbol = key,
                 .location = {.artifact = semantic::artifact_location{digest, module, object.entry + "#" + member.name + member.descriptor, 0}},
                 .roles = {std::string{"definition"}}});
            for (const auto& call : member.calls) {
                const auto reference = key + ":call:" + std::to_string(call.offset);
                semantic::locator location{.artifact =
                                               semantic::artifact_location{digest, module, object.entry + "#" + member.name + member.descriptor, call.offset}};
                if (call.dynamic) {
                    out.references.push_back({.id = reference,
                                              .ownership = ownership,
                                              .from = key,
                                              .location = location,
                                              .roles = {std::string{"reference"}, std::string{"call"}},
                                              .resolution = std::string{"unresolved"},
                                              .dispatch = std::string{"indirect"}});
                    ++out.unit.coverage.unresolved_count;
                    continue;
                }
                auto owner = symbol(call.owner, call.owner, semantic::symbol_kind::make<"type">());
                const auto target =
                    symbol(method_key(call.owner, call.name, call.descriptor), call.name,
                           call.name == "<init>" ? semantic::symbol_kind::make<"constructor">() : semantic::symbol_kind::make<"method">(), owner);
                const auto target_type = signature(call.descriptor);
                out.symbols.at(symbols.at(target)).type = target_type;
                std::vector<std::string> targets{target};
                const bool virtual_call = call.opcode == 0xb6 || call.opcode == 0xb9;
                if (virtual_call) {
                    const auto dispatch = json::write(std::tuple{call.owner, call.name, call.descriptor});
                    if (const auto found = dispatches.find(dispatch); found != dispatches.end()) {
                        for (const auto& candidate : found->second) {
                            const auto owner = symbol(candidate.owner, candidate.owner, semantic::symbol_kind::make<"type">());
                            targets.push_back(symbol(method_key(candidate.owner, candidate.name, candidate.descriptor), candidate.name,
                                                     semantic::symbol_kind::make<"method">(), owner));
                        }
                    } else {
                        const auto& universe = inventory.empty() ? objects : inventory;
                        std::map<std::string, const jvm::object*, std::less<>> hierarchy;
                        for (const auto& value : universe)
                            hierarchy[value.name] = &value;
                        auto derives = [&](const std::string& name) {
                            std::set<std::string, std::less<>> pending{name}, seen;
                            while (!pending.empty()) {
                                auto current = *pending.begin();
                                pending.erase(pending.begin());
                                if (!seen.insert(current).second)
                                    continue;
                                if (current == call.owner)
                                    return true;
                                if (auto found = hierarchy.find(current); found != hierarchy.end()) {
                                    if (!found->second->parent.empty())
                                        pending.insert(found->second->parent);
                                    pending.insert(found->second->interfaces.begin(), found->second->interfaces.end());
                                }
                            }
                            return false;
                        };
                        for (const auto& value : universe)
                            if (derives(value.name))
                                for (const auto& candidate : value.members)
                                    if (candidate.method && candidate.name == call.name && candidate.descriptor == call.descriptor &&
                                        !(candidate.flags & (8 | 2 | 1024))) {
                                        const auto candidate_owner = symbol(value.name, value.name, semantic::symbol_kind::make<"type">());
                                        targets.push_back(symbol(method_key(value.name, call.name, call.descriptor), call.name,
                                                                 semantic::symbol_kind::make<"method">(), candidate_owner));
                                    }
                    }
                    std::ranges::sort(targets);
                    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
                }
                out.references.push_back(
                    {.id = reference,
                     .ownership = ownership,
                     .from = key,
                     .location = location,
                     .target = target,
                     .candidates = virtual_call ? targets : std::vector<std::string>{},
                     .roles = {std::string{"reference"}, std::string{"call"}},
                     .resolution = virtual_call ? std::string{"ambiguous"} : std::string{"resolved"},
                     .dispatch = virtual_call ? (call.opcode == 0xb9 ? std::string{"interface"} : std::string{"virtual"}) : std::string{"direct"},
                     .target_context = out.unit.context});
                if (virtual_call)
                    ++out.unit.coverage.unresolved_count;
                for (const auto& candidate : targets)
                    out.relations.push_back({.id = reference + ":" + candidate,
                                             .kind = semantic::relation_kind::make<"calls">(),
                                             .ownership = ownership,
                                             .from = key,
                                             .to = candidate,
                                             .reference = reference,
                                             .resolution = virtual_call ? std::string{"candidate"} : std::string{"resolved"},
                                             .from_context = out.unit.context,
                                             .to_context = out.unit.context});
            }
        }
    }
    for (auto& [_, value] : types) {
        if (value.declaration)
            symbol(*value.declaration, *value.declaration, semantic::symbol_kind::make<"type">());
        out.types.push_back(std::move(value));
    }
    // A class contribution keeps identities for cross-class edges, while the
    // defining class alone owns the actual declaration rows.
    if (!inventory.empty()) {
        std::set<std::string, std::less<>> own_classes;
        for (const auto& value : objects)
            own_classes.insert(value.name);
        std::erase_if(out.symbols, [&](const auto& row) {
            const auto declaring = row.owner.value_or(row.id);
            return owners.contains(declaring) && !own_classes.contains(declaring);
        });
    }
    const auto prefix = local_prefix(recipe, container);
    auto symbol_id = [&](std::string& value) { value = prefix + value; };
    auto optional_id = [&](auto& value) {
        if (value)
            symbol_id(*value);
    };
    for (auto& binding : out.identities)
        symbol_id(binding.symbol);
    for (auto& row : out.symbols) {
        symbol_id(row.id);
        optional_id(row.owner);
        optional_id(row.type);
    }
    for (auto& row : out.types) {
        symbol_id(row.id);
        optional_id(row.declaration);
        optional_id(row.binder);
        for (auto* values : {&row.arguments, &row.constraints, &row.elements, &row.type_parameters})
            for (auto& id : *values)
                symbol_id(id);
        optional_id(row.receiver);
        optional_id(row.return_type);
        optional_id(row.lower_bound);
        optional_id(row.upper_bound);
        for (auto& group : row.parameter_groups)
            for (auto& parameter : group.parameters)
                symbol_id(parameter.type);
        for (auto& argument : row.application_arguments)
            optional_id(argument.type);
    }
    for (auto& row : out.occurrences) {
        symbol_id(row.id);
        symbol_id(row.symbol);
    }
    for (auto& row : out.references) {
        symbol_id(row.id);
        optional_id(row.from);
        optional_id(row.target);
        for (auto& id : row.candidates)
            symbol_id(id);
    }
    for (auto& row : out.relations) {
        symbol_id(row.id);
        symbol_id(row.from);
        symbol_id(row.to);
        optional_id(row.reference);
    }
    return out;
}
struct source_line {
    std::string file, name;
    std::uint32_t line = 0;
};
struct line_mapping {
    std::uint32_t input = 0, file = 0, count = 1, output = 0, increment = 1;
};
struct source_map {
    std::map<std::uint32_t, std::pair<std::string, std::string>> files;
    std::vector<line_mapping> lines;
    bool present = false;
    auto locate(std::uint32_t line, const std::string& fallback) const -> std::vector<source_line> {
        if (!present)
            return {{fallback, fallback, line}};
        std::vector<source_line> out;
        for (const auto& entry : lines) {
            if (line < entry.output || std::uint64_t{line} - entry.output >= std::uint64_t{entry.count} * entry.increment)
                continue;
            if (const auto file = files.find(entry.file); file != files.end())
                out.push_back({file->second.second, file->second.first, entry.input + (line - entry.output) / entry.increment});
        }
        return out;
    }
};
// Kotlin's primary stratum describes generated and inlined source lines.
// KotlinDebug describes call sites and must not replace that mapping.
inline auto source_mapping(std::string_view debug) -> source_map {
    source_map out;
    if (debug.empty())
        return out;
    out.present = true;
    std::vector<std::string_view> text;
    for (auto piece : std::views::split(debug, '\n')) {
        std::string_view line{piece.begin(), piece.end()};
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        text.push_back(line);
    }
    if (debug.ends_with('\n'))
        text.pop_back();
    if (text.size() < 3 || text[0] != "SMAP")
        return out;
    const auto& stratum = text[2];
    bool selected = false;
    char section = 0;
    std::uint32_t file_id = 0;
    auto number = [](std::string_view value, std::uint32_t& result) {
        const auto parsed = util::parse_number<std::uint32_t>(value);
        if (!parsed)
            return false;
        result = *parsed;
        return true;
    };
    for (std::size_t i = 3; i < text.size(); ++i) {
        const auto line = text[i];
        if (line.starts_with("*S ")) {
            selected = line.substr(3) == stratum;
            section = 0;
            file_id = 0;
            continue;
        }
        if (line.starts_with('*')) {
            section = line == "*F" ? 'F' : line == "*L" ? 'L' : 0;
            continue;
        }
        if (!selected || line.empty())
            continue;
        if (section == 'F') {
            const bool extended = line.starts_with("+ ");
            const auto value = line.substr(extended ? 2 : 0);
            const auto space = value.find(' ');
            std::uint32_t id = 0;
            if (space == std::string_view::npos || !number(value.substr(0, space), id))
                continue;
            // NOLINTNEXTLINE(bugprone-use-after-move): loop-scoped declaration; each iteration redeclares name
            auto name = std::string{value.substr(space + 1)}, path = name;
            if (extended && i + 1 < text.size() && !text[i + 1].starts_with('*'))
                path = std::string{text[++i]};
            out.files[id] = {std::move(name), std::move(path)};
        } else if (section == 'L') {
            const auto colon = line.find(':');
            if (colon == std::string_view::npos)
                continue;
            const auto input = line.substr(0, colon), output = line.substr(colon + 1);
            const auto hash = input.find('#'), comma = input.find(','), step = output.find(',');
            line_mapping mapping;
            if (!number(input.substr(0, std::min(hash, comma)), mapping.input) || !number(output.substr(0, step), mapping.output))
                continue;
            if (hash != std::string_view::npos && !number(input.substr(hash + 1, comma == std::string_view::npos ? comma : comma - hash - 1), file_id))
                continue;
            mapping.file = file_id;
            if (comma != std::string_view::npos && !number(input.substr(comma + 1), mapping.count))
                continue;
            if (step != std::string_view::npos && !number(output.substr(step + 1), mapping.increment))
                continue;
            if (mapping.input && mapping.count && mapping.increment)
                out.lines.push_back(mapping);
        }
    }
    return out;
}
inline void associate(semantic::shard& shard, const std::vector<object>& objects, const std::vector<channels::definition_body>& sources,
                      const std::map<std::string, std::string, std::less<>>& documents) {
    std::unordered_map<std::string_view, const semantic::records::symbol*> declarations;
    for (const auto& row : shard.symbols)
        declarations.try_emplace(row.qualified_name, &row);
    std::unordered_map<semantic::symbol_id, const semantic::records::occurrence*> positions;
    for (const auto& row : shard.occurrences)
        positions.try_emplace(row.symbol, &row);
    std::unordered_set<semantic::symbol_id> retained;
    for (const auto& row : shard.identities)
        retained.insert(row.symbol);
    std::map<std::string, std::vector<std::uint64_t>, std::less<>> starts;
    for (const auto& [path, text] : documents) {
        auto& lines = starts[path];
        lines.push_back(0);
        std::uint64_t scalar = 0;
        for (const auto byte : text)
            if ((static_cast<unsigned char>(byte) & 0xc0) != 0x80) {
                ++scalar;
                if (byte == '\n')
                    lines.push_back(scalar);
            }
        lines.push_back(scalar + 1);
    }
    auto paths = [&](const source_line& point) {
        std::set<std::string, std::less<>> exact, names;
        const auto debug = std::filesystem::path{point.file}.lexically_normal().generic_string();
        for (const auto& [path, _] : starts) {
            if (debug == path || debug.ends_with("/" + path) || path.ends_with("/" + debug))
                exact.insert(path);
            if (std::filesystem::path{path}.filename() == point.name)
                names.insert(path);
        }
        return exact.empty() ? names : exact;
    };
    std::set<std::pair<std::string, std::string>> emitted;
    for (const auto& object : objects) {
        const auto mapping = source_mapping(object.debug);
        for (const auto& member : object.members) {
            if (!member.method || member.lines.empty())
                continue;
            const auto qualified = object.name + "." + member.name + member.descriptor;
            const auto declaration = declarations.find(qualified);
            if (declaration == declarations.end())
                continue;
            const auto& target = declaration->second->id;
            for (const auto& [offset, line] : member.lines)
                for (const auto& point : mapping.locate(line, object.source)) {
                    const auto matched = paths(point);
                    if (matched.size() != 1 || !point.line)
                        continue;
                    const auto& path = *matched.begin();
                    const auto& lines = starts.at(path);
                    if (point.line >= lines.size())
                        continue;
                    const channels::definition_body* selected = nullptr;
                    bool ambiguous = false;
                    for (const auto& source : sources) {
                        if (source.body.path != path || source.body.end <= lines[point.line - 1] || source.body.begin >= lines[point.line])
                            continue;
                        if (!selected)
                            // NOLINTNEXTLINE(bugprone-branch-clone): the chain reads better than the merged condition
                            selected = &source;
                        else if (source.identity.symbol == selected->identity.symbol && source.context == selected->context)
                            continue;
                        else if (source.body.begin >= selected->body.begin && source.body.end <= selected->body.end &&
                                 (source.body.begin != selected->body.begin || source.body.end != selected->body.end))
                            selected = &source;
                        else if (!(selected->body.begin >= source.body.begin && selected->body.end <= source.body.end &&
                                   (source.body.begin != selected->body.begin || source.body.end != selected->body.end)))
                            ambiguous = true;
                    }
                    if (!selected || ambiguous || !emitted.emplace(selected->identity.symbol, target).second)
                        continue;
                    const auto found = positions.find(target);
                    if (found == positions.end())
                        continue;
                    const auto* occurrence = found->second;
                    if (retained.insert(selected->identity.symbol).second)
                        shard.identities.push_back(selected->identity);
                    auto ownership = occurrence->ownership;
                    ownership.origin.kind = std::string{"debug"};
                    ownership.origin.location = selected->location;
                    ownership.origin.location->artifact = occurrence->location.artifact;
                    shard.relations.push_back(
                        {.id = "emits:" + selected->identity.symbol + ":" + target,
                         .kind = semantic::relation_kind::make<"emits">(),
                         .ownership = std::move(ownership),
                         .from = selected->identity.symbol,
                         .to = target,
                         .resolution = std::string{"resolved"},
                         .detail = semantic::records::emission_detail{.evidence = std::string{"debug_location"}, .file = path, .line = point.line},
                         .from_context = selected->context,
                         .to_context = shard.unit.context});
                }
        }
    }
}
// Unit names are structural tuples; container paths remain explicit locator provenance.
inline auto class_key(const std::string& container, const std::string& klass, const std::string& role) -> std::string {
    return json::write(std::tuple{role, container, klass});
}
inline void logical_locations(semantic::shard& shard, const semantic::artifact_input& input) {
    auto bind = [&](semantic::locator& location) {
        if (location.artifact && !location.artifact->input) {
            location.artifact->artifact.clear();
            location.artifact->input = input;
        }
    };
    for (auto& row : shard.occurrences)
        bind(row.location);
    for (auto& row : shard.references)
        bind(row.location);
    for (auto& row : shard.relations)
        if (row.ownership.origin.location)
            bind(*row.ownership.origin.location);
}
class reader : public language::reader_adapter {
public:
    using language::reader_adapter::reader_adapter;

protected:
    auto do_open(json::value initialization) -> coroutine::task<> override {
        auto value = json::from_value<std::tuple<std::string, std::optional<std::string>, language::server<"jvm-artifact">::options>>(initialization).value();
        path_ = std::get<0>(value);
        model_ = std::get<1>(value);
        options_ = std::get<2>(value);
        co_return;
    }
    auto do_units(const semantic::extent& demand) -> coroutine::task<std::vector<semantic::unit_key>> override {
        if (!options_.sdk.empty()) {
            if (!installed_.source_facts.empty())
                throw std::invalid_argument("JVM SDK analysis does not take semantic facts");
            if (!demand.modules.empty() && !std::ranges::contains(demand.modules, options_.module))
                co_return std::vector<semantic::unit_key>{};
            co_await io::blocking(*loader_.scheduler, *loader_.pool, [this] {
                const auto root = std::filesystem::canonical(sdk_roots_.at(options_.sdk));
                const auto path = std::filesystem::canonical(root / content::checked_path(path_));
                const auto relative = path.lexically_relative(root);
                if (relative.empty() || relative.begin()->string() == "..")
                    throw std::invalid_argument("JVM SDK archive must resolve within its installed root");
                const auto binding = toolchain::locate(runtime_.inputs, root);
                if (!binding || !binding->path.empty())
                    throw std::invalid_argument("JVM SDK archive requires an installed SDK binding");
                sdk_bytes_.clear();
                for (auto bytes : durability::read_plain(path, constants::semantic_object_bytes))
                    sdk_bytes_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                sdk_input_ = {semantic::input_kind::sdk, binding->input->name + "/" + path_, content::hash_of(sdk_bytes_).str()};
                static const auto reader_digest = toolchain::digest(host::executable());
                runtime_.executables.insert_or_assign(sdk_reader, reader_digest);
            });
            co_return std::vector<semantic::unit_key>{{state_.project, state_.stage, state_.provider, "evaluate", semantic::unit_kind::artifact, path_}};
        }
        if (!objects_)
            throw std::logic_error("JVM reader has no immutable object loader");
        std::map<std::string, container, std::less<>> selected;
        const auto artifact = installed_.model.find(path_);
        if (artifact != installed_.model.end() && !artifact->second.empty()) {
            selected[path_] = {.module = options_.module, .inputs = {{path_, artifact->second}}};
        } else {
            const auto prefix = path_.ends_with('/') ? path_ : path_ + "/";
            for (const auto& [path, digest] : installed_.model)
                if (path.starts_with(prefix) && path.ends_with(".class") && !digest.empty())
                    selected[path_].inputs.emplace(path, digest);
            if (selected[path_].inputs.empty())
                throw std::invalid_argument("JVM reader requires captured class, JAR or AAR inputs");
            selected[path_].module = options_.module;
        }
        if (model_) {
            std::string text;
            for (auto bytes : durability::read_plain(root_ / content::checked_path(*model_), constants::semantic_object_bytes))
                text.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            const auto model = projectmodel::read(text);
            for (const auto& unit : model.units)
                for (const auto& reference : unit.references)
                    reference.visit([&](const auto& value) {
                        using T = std::remove_cvref_t<decltype(value)>;
                        if constexpr (std::same_as<T, projectmodel::artifact_reference>) {
                            if (value.role != "classpath" && value.role != "friend")
                                return;
                            if (!value.object.name.ends_with(".jar") && !value.object.name.ends_with(".aar") && !value.object.name.ends_with(".class"))
                                return;
                            const auto logical = "object:" + value.object.hash;
                            selected[logical] = {.module = logical, .inputs = {{logical, value.object.hash}}};
                        }
                    });
        }
        // The source facts installed here come from the frontends that emit into this domain.
        std::vector<const semantic::shard*> sources;
        std::set<std::string, std::less<>> frontends;
        for (const auto& [_, parts] : installed_.source_facts)
            for (const auto& part : parts) {
                sources.push_back(part->data.get());
                frontends.insert(part->data->unit.recipe.unit.provider);
            }
        std::map<semantic::symbol_id, std::set<semantic::context_id>> declarations;
        for (const auto* source : sources)
            for (const auto& symbol : source->symbols)
                declarations[symbol.id].insert(symbol.ownership.context);
        std::map<std::string, std::set<std::string, std::less<>>, std::less<>> source_bindings;
        std::map<std::string, std::set<semantic::unit_id>, std::less<>> source_units;
        for (const auto* source : sources)
            for (const auto& binding : source->identities)
                if (const auto* native = std::get_if<semantic::native_identity>(&binding.declaration)) {
                    source_bindings[native->native_key].insert(json::write(std::tuple{*native, binding.symbol, declarations[binding.symbol], source->unit.id}));
                    source_units[native->native_key].insert(source->unit.id);
                }
        values_.clear();
        keys_.clear();
        owners_.clear();
        inventory_.clear();
        identity_producers_.clear();
        for (auto& [logical, container] : selected) {
            const auto cached = containers_.find(logical);
            if (cached != containers_.end() && cached->second.inputs == container.inputs) {
                container.classes = cached->second.classes;
                container.decoded = cached->second.decoded;
            } else {
                std::map<std::string, const object*, std::less<>> previous;
                if (cached != containers_.end())
                    for (const auto& [_, captured] : *cached->second.classes)
                        previous.emplace(captured.klass.value, &captured.klass);
                auto loaded = std::make_shared<class_table>();
                for (const auto& [input, digest] : container.inputs) {
                    const auto path = objects_.path(digest);
                    std::string data;
                    for (auto bytes : durability::read_plain(path, constants::semantic_object_bytes))
                        data.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    auto parsed = classes(data, options_.java_release, &previous);
                    for (auto& value : parsed)
                        if (!loaded->try_emplace(value.name, std::move(value), input).second)
                            throw std::invalid_argument("duplicate JVM class in artifact: " + value.name);
                }
                container.classes = std::move(loaded);
            }
            if (!options_.metadata_helper.empty() && !container.decoded &&
                (demand.modules.empty() || std::ranges::contains(demand.modules, container.module))) {
                std::vector<std::string> paths;
                for (const auto& [_, digest] : container.inputs)
                    paths.push_back((objects_.path(digest)).string());
                auto command = commands_.at("metadata");
                if (paths.size() != 1)
                    command.back() = "--jvm-metadata-list";
                command.push_back(std::to_string(options_.java_release));
                if (paths.size() == 1) {
                    command.push_back(paths.front());
                    container.decoded = std::make_shared<kotlin_metadata::report>(kotlin_metadata::read(co_await run(std::move(command))).value());
                } else {
                    const auto list = cache_ / ("metadata-" + state_.id + ".json");
                    struct cleanup {
                        std::filesystem::path path;
                        ~cleanup() {
                            try {
                                durability::remove_file(path);
                                // NOLINTNEXTLINE(bugprone-empty-catch): a destructor must not throw
                            } catch (...) {
                            }
                        }
                    } guard{list};
                    durability::durable_write(list, json::write(paths));
                    command.push_back(list.string());
                    container.decoded = std::make_shared<kotlin_metadata::report>(kotlin_metadata::read(co_await run(std::move(command))).value());
                }
            }
            for (const auto& [_, captured] : *container.classes) {
                const auto& object = captured.klass;
                if (!(object.flags & 0x8000) && !owners_.emplace(object.name, artifact_owner{logical, container.module}).second)
                    throw std::invalid_argument("JVM class is provided by multiple artifact inputs: " + object.name);
                inventory_.push_back(object);
            }
            values_[{"jvm/inventory", logical}] = content::hash_of(json::write(container.inputs)).str();
        }
        containers_ = std::move(selected);
        dispatches_.clear();
        std::map<std::string, std::vector<const object*>, std::less<>> derived;
        std::map<std::string, const object*, std::less<>> classes_by_name;
        for (const auto& object : inventory_) {
            classes_by_name[object.name] = &object;
            if (!object.parent.empty())
                derived[object.parent].push_back(&object);
            for (const auto& interface : object.interfaces)
                derived[interface].push_back(&object);
        }
        auto dispatch = [&](const call& call) {
            const auto key = json::write(std::tuple{call.owner, call.name, call.descriptor});
            if (dispatches_.contains(key))
                return;
            auto& targets = dispatches_[key];
            std::set<std::string, std::less<>> pending{call.owner}, seen;
            while (!pending.empty()) {
                auto current = *pending.begin();
                pending.erase(pending.begin());
                if (!seen.insert(current).second)
                    continue;
                if (const auto found = classes_by_name.find(current); found != classes_by_name.end())
                    for (const auto& member : found->second->members)
                        if (member.method && member.name == call.name && member.descriptor == call.descriptor && !(member.flags & (8 | 2 | 1024)))
                            targets.push_back({current, call.name, call.descriptor});
                if (const auto children = derived.find(current); children != derived.end())
                    for (const auto* child : children->second)
                        pending.insert(child->name);
            }
            std::ranges::sort(targets, {}, &dispatch_target::owner);
            values_[{"jvm/dispatch", key}] = content::hash_of(json::write(targets)).str();
        };
        std::vector<semantic::unit_key> out;
        auto append = [&](const std::string& name, semantic::unit_kind kind) {
            semantic::unit_key key{state_.project, state_.stage, state_.provider, "evaluate", kind, name};
            out.push_back(key);
            return key;
        };
        for (auto& [logical, container] : containers_) {
            if (!demand.modules.empty() && !std::ranges::contains(demand.modules, container.module))
                continue;
            append(class_key(logical, "", "container"), semantic::unit_kind::group);
            container.targets.clear();
            auto& targets = container.targets;
            semantic::recipe recipe{{state_.project, state_.stage, state_.provider, "evaluate", semantic::unit_kind::artifact, logical}, state_.options};
            const auto context = semantic::context_identifier(recipe), prefix = local_prefix(recipe, logical);
            for (const auto& [_, captured] : *container.classes) {
                const auto& object = captured.klass;
                const semantic::artifact_input input{state_.project, state_.stage, captured.input};
                semantic::native_identity class_identity{state_.project, container.module, state_.provider, "jvm",
                                                         json::write(std::tuple{state_.options, logical, object.name})};
                targets.emplace(kotlin_metadata::member_key{object.name, "class", "", ""},
                                kotlin_metadata::member_target{{class_identity, prefix + object.name, {}},
                                                               context,
                                                               {.artifact = semantic::artifact_location{"", container.module, object.entry, 0, input}}});
                const auto key = class_key(logical, object.name, "class");
                append(key, semantic::unit_kind::artifact);
                keys_.insert(key);
                values_[{"jvm/class", key}] = content::hash_of(json::write(std::tuple{captured.input, object.entry, object.value})).str();
                for (const auto& member : object.members) {
                    const auto raw = object.name + "." + member.name + member.descriptor;
                    semantic::native_identity identity{state_.project, container.module, state_.provider, "jvm",
                                                       json::write(std::tuple{state_.options, logical, raw})};
                    semantic::locator location{
                        .artifact = semantic::artifact_location{"", container.module, object.entry + "#" + member.name + member.descriptor, 0, input}};
                    targets.emplace(kotlin_metadata::member_key{object.name, member.method ? "method" : "field", member.name, member.descriptor},
                                    kotlin_metadata::member_target{{identity, prefix + raw, {}}, context, location});
                    for (const auto& call : member.calls)
                        if (call.opcode == 0xb6 || call.opcode == 0xb9) {
                            dispatch(call);
                        }
                }
                if (!installed_.source_facts.empty() && logical == path_) {
                    const auto key = class_key(logical, object.name, "source_map");
                    append(key, semantic::unit_kind::group);
                    keys_.insert(key);
                }
            }
            if (container.decoded) {
                // A library declaration is named as the frontend of the installed sources names it.
                if (options_.source_provider.empty() && frontends.size() != 1)
                    throw std::invalid_argument("Kotlin metadata requires source facts from one frontend, or its source_provider");
                const auto& frontend = options_.source_provider.empty() ? *frontends.begin() : options_.source_provider;
                const auto context = semantic::context_identifier(recipe, logical + ":kotlin");
                container.projector = std::make_unique<kotlin_metadata::projector>(*container.decoded, container.module, frontend, context, targets, sources);
                for (const auto& klass : container.decoded->classes) {
                    if (!container.classes->contains(klass.owner))
                        throw std::invalid_argument("Kotlin metadata class is absent from its captured artifact");
                    const auto key = class_key(logical, klass.owner, "metadata");
                    append(key, semantic::unit_kind::group);
                    keys_.insert(key);
                    const auto observation = "jvm/identities:" + key;
                    std::set<std::string, std::less<>> reads;
                    for (const auto& identity : klass.identities) {
                        if (const auto bindings = source_bindings.find(identity.key); bindings != source_bindings.end())
                            reads.insert(bindings->second.begin(), bindings->second.end());
                        if (const auto units = source_units.find(identity.key); units != source_units.end())
                            identity_producers_[observation].insert(units->second.begin(), units->second.end());
                    }
                    // A declaration no source names takes the frontend's identity.
                    values_[{"jvm/identities", observation}] = content::hash_of(json::write(std::tuple{reads, frontends})).str();
                }
            }
        }
        co_return out;
    }
    auto public_unit_inputs(const semantic::unit_key& unit) const -> public_shards::inputs override {
        if (!options_.sdk.empty() && unit.name == path_ && unit.operation == "evaluate")
            return {sdk_input_};
        return {};
    }
    auto input_value(const semantic::input_object& input) const -> std::optional<std::string> override {
        if (input.kind == semantic::input_kind::sdk && input.name == sdk_input_.name)
            return sdk_input_.object;
        if (input.kind == semantic::input_kind::channel) {
            const auto found = values_.find({"jvm/identities", input.name});
            return found == values_.end() ? std::optional<std::string>{} : found->second;
        }
        if (input.kind != semantic::input_kind::provider)
            return {};
        if (input.type == "jvm/lookup")
            return lookup(input.name);
        const auto found = values_.find({input.type, input.name});
        return found == values_.end() ? std::optional<std::string>{} : found->second;
    }
    auto process_inputs(const semantic::unit_key& unit, const semantic::extent&) const -> std::vector<semantic::input_object> override {
        if (!options_.sdk.empty())
            return {{semantic::input_kind::tool, sdk_reader, runtime_.executables.at(sdk_reader)}};
        std::vector<semantic::input_object> inputs;
        const auto name = json::read<std::tuple<std::string, std::string, std::string>>(unit.name).value();
        if (std::get<0>(name) == "metadata")
            observe_process(inputs, commands_.at("metadata"), executables_);
        return inputs;
    }
    auto do_evaluate(const language::evaluation_request& request) -> coroutine::task<language::evaluated_unit> override {
        const semantic::recipe recipe{request.unit, state_.options};
        if (!options_.sdk.empty()) {
            auto shard = co_await io::blocking(*loader_.scheduler, *loader_.pool, [this, recipe] {
                std::string_view archive = sdk_bytes_;
                if (archive.starts_with(std::string_view{"JM\x01\x00", 4}))
                    archive.remove_prefix(4);
                auto result = records(classes(archive, options_.java_release), recipe, options_.module, sdk_input_.object);
                result.unit.direct_inputs = {sdk_input_};
                result.unit.observed_dependencies.clear();
                result.unit.modules = {options_.module};
                return result;
            });
            language::evaluated_unit result;
            result.shards.push_back(std::move(shard));
            co_return result;
        }
        const auto name = json::read<std::tuple<std::string, std::string, std::string>>(request.unit.name).value();
        const auto& role = std::get<0>(name);
        const auto& logical = std::get<1>(name);
        auto& container = containers_.at(logical);
        semantic::shard shard;
        if (role == "container") {
            shard.unit = semantic::make_unit(recipe, semantic::context_identifier(recipe));
            shard.unit.modules = {container.module};
            for (const auto& [path, digest] : container.inputs)
                shard.unit.direct_inputs.push_back({semantic::input_kind::artifact, path, digest});
            shard.unit.direct_inputs.push_back({semantic::input_kind::provider, logical, values_.at({"jvm/inventory", logical}), "jvm/inventory"});
            shard.unit.coverage.available = {
                {.modules = {container.module},
                 .contexts = {shard.unit.context},
                 .facts = {std::string{"symbols"}, std::string{"types"}, std::string{"definitions"}, std::string{"references"}, std::string{"relations"}}}};
        } else {
            if (!keys_.contains(request.unit.name))
                throw std::invalid_argument("JVM class unit no longer exists");
            const auto& captured = container.classes->at(std::get<2>(name));
            const auto& object = captured.klass;
            if (role == "metadata") {
                shard = container.projector->records(recipe, object.name);
                for (auto& available : shard.unit.coverage.available)
                    available.facts.push_back(std::string{"references"});
            } else
                shard = records({object}, recipe, container.module, {}, logical, inventory_, owners_, dispatches_);
            shard.unit.modules = {container.module};
            const auto key = class_key(logical, object.name, "class");
            shard.unit.direct_inputs = {{semantic::input_kind::provider, key, values_.at({"jvm/class", key}), "jvm/class"}};
            shard.unit.observed_dependencies.clear();
            if (role == "metadata") {
                const auto key = "jvm/identities:" + request.unit.name;
                const auto value = values_.at({"jvm/identities", key});
                shard.unit.direct_inputs.push_back({semantic::input_kind::channel, key, value});
                const auto& producers = identity_producers_[key];
                shard.unit.observed_dependencies.push_back({.kind = semantic::dependency_kind::declaration,
                                                            .project = state_.project,
                                                            .key = key,
                                                            .value = value,
                                                            .channel = "source_identities",
                                                            .scope = container.module,
                                                            .producers = {producers.begin(), producers.end()}});
            }
            if (role == "source_map") {
                const auto definitions = channels::definition_bodies(installed_.source_facts, "definition_bodies");
                std::set<std::string, std::less<>> files;
                const auto mapping = source_mapping(object.debug);
                for (const auto& definition : definitions) {
                    const auto file = std::filesystem::path{definition.body.path}.filename().generic_string();
                    if (file == object.source || std::ranges::any_of(mapping.files, [&](const auto& entry) { return entry.second.first == file; }))
                        if (installed_.source_files.contains(definition.body.path))
                            files.insert(definition.body.path);
                }
                std::map<std::string, std::string, std::less<>> documents;
                if (!files.empty()) {
                    if (!loader_)
                        throw std::logic_error("JVM source mapping requires a document loader");
                    documents = co_await loader_.read(files);
                }
                associate(shard, {object}, definitions, documents);
                std::erase_if(shard.relations, [](const auto& relation) { return relation.kind != semantic::relation_kind::make<"emits">(); });
                shard.symbols.clear();
                shard.types.clear();
                shard.occurrences.clear();
                shard.references.clear();
                std::set<semantic::symbol_id> retained;
                for (const auto& relation : shard.relations) {
                    retained.insert(relation.from);
                    retained.insert(relation.to);
                }
                std::erase_if(shard.identities, [&](const auto& binding) { return !retained.contains(binding.symbol); });
                shard.unit.coverage.unresolved_count = 0;
                for (const auto& file : files)
                    shard.unit.observed_dependencies.push_back(
                        {.kind = semantic::dependency_kind::source, .project = state_.project, .key = file, .value = installed_.source_files.at(file)});
                std::map<std::string, std::string, std::less<>> selected;
                for (const auto& file : files)
                    selected[file] = installed_.source_files.at(file);
                shard.unit.observed_dependencies.push_back(
                    enumeration::read(state_.project, "source_documents", selected, {.files = {files.begin(), files.end()}}));
            }
            if (role == "source_map") {
                std::set<semantic::unit_id> producers;
                for (const auto& [_, inputs] : installed_.source_facts)
                    for (const auto& source : inputs)
                        if (producers.insert(source->data->unit.id).second)
                            shard.unit.observed_dependencies.push_back(
                                channels::consume(state_.project, state_.stage, *source->data, "definition_bodies", semantic::dependency_kind::body));
            }
            if (role == "class") {
                std::set<std::string, std::less<>> lookups{object.parent};
                lookups.insert(object.interfaces.begin(), object.interfaces.end());
                for (const auto& member : object.members) {
                    for (std::size_t at = 0; (at = member.descriptor.find('L', at)) != std::string::npos;) {
                        const auto end = member.descriptor.find(';', ++at);
                        if (end == std::string::npos)
                            break;
                        lookups.insert(member.descriptor.substr(at, end - at));
                        at = end + 1;
                    }
                    for (const auto& call : member.calls) {
                        if (!call.owner.empty())
                            lookups.insert(call.owner);
                        if (call.opcode == 0xb6 || call.opcode == 0xb9) {
                            const auto name = json::write(std::tuple{call.owner, call.name, call.descriptor});
                            const semantic::input_object input{semantic::input_kind::provider, name, values_.at({"jvm/dispatch", name}), "jvm/dispatch"};
                            if (!std::ranges::contains(shard.unit.direct_inputs, input))
                                shard.unit.direct_inputs.push_back(input);
                        }
                    }
                }
                for (const auto& name : lookups)
                    if (!name.empty())
                        shard.unit.direct_inputs.push_back({semantic::input_kind::provider, name, lookup(name), "jvm/lookup"});
            }
            logical_locations(shard, {state_.project, state_.stage, captured.input});
        }
        shard.unit.coverage.requested = request.demand;
        language::evaluated_unit result;
        result.shards.push_back(std::move(shard));
        co_return result;
    }

private:
    struct captured_class {
        object klass;
        std::string input;
    };
    using class_table = std::map<std::string, captured_class, std::less<>>;
    struct container {
        std::string module;
        std::map<std::string, std::string, std::less<>> inputs{};
        std::shared_ptr<const class_table> classes{};
        std::shared_ptr<const kotlin_metadata::report> decoded{};
        kotlin_metadata::member_targets targets{};
        std::unique_ptr<kotlin_metadata::projector> projector{};
    };
    auto lookup(const std::string& name) const -> std::string {
        const auto found = owners_.find(name);
        return content::hash_of(found == owners_.end() ? std::string{"absent"} : json::write(std::tuple{found->second.container, found->second.module})).str();
    }
    std::string path_;
    std::optional<std::string> model_;
    std::map<std::string, container, std::less<>> containers_;
    std::vector<object> inventory_;
    class_owners owners_;
    dispatch_index dispatches_;
    std::map<std::string, std::set<semantic::unit_id>, std::less<>> identity_producers_;
    std::set<std::string, std::less<>> keys_;
    std::map<std::pair<std::string, std::string>, std::string> values_;
    language::server<"jvm-artifact">::options options_;
    static constexpr auto sdk_reader = "fughetta-jvm-reader";
    std::string sdk_bytes_;
    semantic::input_object sdk_input_;
};
} // namespace jvm
