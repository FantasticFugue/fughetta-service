export module tools:analysis;
import utility;
import constants;
import std;
import number;
import knowledge;
import json;
import coroutine;
import meta;
import protocol;
import mcp;
import configuration;
import usage;
import world;
import codec;
import archive;
import registry;
import fleet;
import commands;
import channels;
export import templates;
export import publication;
import native;
import syntax;
import mnemonic;
import overview;

export import :execution;

export namespace tools {
struct language_query {
    struct scope_filter {
        std::optional<std::vector<std::string>> modules{}, files{}, contexts{}, projects{};
        auto extent() const -> semantic::extent {
            semantic::extent result;
            result.modules = modules.value_or(std::vector<std::string>{});
            result.files = files.value_or(std::vector<std::string>{});
            result.contexts = contexts.value_or(std::vector<std::string>{});
            result.projects = projects.value_or(std::vector<std::string>{});
            return result;
        }
    };
    struct input {
        json::described<"Project; supplied by the execution context when absent", std::optional<std::string>> project{};
        json::named<"handle", std::optional<std::string>> session{};
        json::described<"A sub-agent's first call: the handle its parent handed it", std::optional<std::string>> parent{};
        json::skip<bool> open_session{};
        json::described<"Recorded revision. Defaults to the current project state.", std::optional<std::string>> version{};
        json::described<"Analysis configuration; the project's only one when absent", std::optional<std::string>> configuration{};
        json::described<"scopes, symbols, definitions, references, relations, impact, diagnostics (default), inspect, plan, describe or schema",
                        std::optional<semantic::tool_action>>
            action{};
        json::described<"Filter describe by provider ID; all registered providers when absent", std::optional<std::string>> provider{};
        std::optional<scope_filter> scope{};
        json::described<"name selects a symbol prefix; entity identifies a declaration in a published view", std::optional<semantic::selection>> selector{};
        json::described<"Impact base revision", std::optional<std::string>> from{};
        json::described<"Impact target revision", std::optional<std::string>> to{};
        json::skip<std::optional<semantic::place>> target_region{};
        std::optional<std::vector<std::string>> outputs{};
        std::optional<std::vector<std::string>> include{};
        json::described<"Include verified Worker execution receipts for this view", std::optional<bool>> execution_receipts{};
        std::optional<std::vector<semantic::relation_kind>> relations{};
        json::described<"Impact change kinds: declaration and/or body; both when omitted", std::optional<std::vector<std::string>>> changes{};
        std::optional<json::literal<"outgoing", "incoming", "both">> direction{};
        std::optional<std::uint64_t> depth{};
        std::optional<bool> export_all{};
        std::optional<overview::bounds> range{};
    };
    struct wait_budget {
        std::uint64_t milliseconds;
    };
    struct preparation {
        json::described<"Maximum milliseconds before returning the running job", std::optional<wait_budget>> budget{};
        json::described<"Analysis configuration; omit to use the project default", std::optional<std::string>> configuration{};
        std::optional<std::vector<std::string>> outputs{};
        std::optional<scope_filter> scope{};
        json::described<"Fact projection to prepare; omit to prepare all of the selected providers' facts", std::optional<semantic::query_action>> action{};
        std::optional<semantic::selection> selector{};
        std::optional<std::vector<std::string>> include{};
    };
    struct source_comparison {
        std::string from, to;
    };
    struct source_presentation {
        std::string project;
        std::optional<source_comparison> compared{};
        std::optional<json::value> wire{};
        semantic::retention_roots roots{};
    };
    struct output {
        builds::timings timings{};
        std::uint64_t reused_units = 0;
        std::string configuration{}, worldline{};
        std::optional<std::string> environment{}, version{};
        json::skip<std::optional<semantic::view_id>> view{};
        bool stale = false;
        bool analyzed = false;
        std::optional<json::value> schema{};
        std::optional<std::vector<language::description>> providers{};
        std::optional<language::graph> plan{};
        semantic::snapshot_vector snapshots{};
        std::string status = "complete";
        semantic::coverage coverage{};
        std::vector<semantic::item> items{};
        std::vector<semantic::records::symbol> symbols{}, producers{}, consumers{};
        std::vector<semantic::records::type> types{};
        std::vector<semantic::records::typed_range> typed_ranges{};
        std::vector<semantic::records::occurrence> occurrences{};
        std::vector<semantic::records::reference> references{};
        std::vector<semantic::records::scope> scopes{};
        std::vector<semantic::records::relation> relations{};
        std::vector<semantic::records::diagnostic> diagnostics{};
        std::vector<semantic::impact_path> impact{};
        std::optional<semantic::impact_comparison> comparison{};
        std::uint64_t query_nodes = 0;
        std::optional<std::string> code{}, message{};
        std::string column_encoding = "unicode_scalar";
        std::vector<semantic::shard_receipt> shard_receipts{};
        std::vector<semantic::artifact_receipt> artifact_receipts{};
        std::optional<std::string> handle{}, parent{}, observed{};
        std::optional<std::vector<active_scope_lock>> active_locks{};
        json::skip<std::map<std::string, std::string, std::less<>>> revision_labels{};
        json::skip<source_presentation> source{};
        json::skip<std::map<std::tuple<std::string, std::string, std::string>, std::string>> revision_names{};
        std::optional<query_artifact> artifact{};
    };
    // Agents see revision labels in place of version identifiers.
    static auto mcp_data(output out) -> json::value {
        if (out.source.value().wire)
            return std::move(*out.source.value().wire);
        const auto& labels = out.revision_labels.value();
        for (auto& pin : out.snapshots)
            if (const auto label = labels.find(pin.project); label != labels.end())
                pin.version = label->second;
        if (out.version)
            if (const auto label = labels.find(out.source.value().project); label != labels.end()) {
                out.version = label->second;
            }
        const auto& revisions = out.source.value().compared;
        if (revisions && out.comparison) {
            const auto locate = [&](const auto& view) -> const std::string& { return view == out.comparison->from_view ? revisions->from : revisions->to; };
            for (auto& path : out.impact)
                path.view = locate(path.view);
            for (auto& evidence : out.comparison->evidence)
                evidence.view = locate(evidence.view);
        }
        auto value = json::to_value(out);
        if (revisions && out.comparison) {
            auto& root = std::get<json::object>(value.get());
            auto& comparison = std::get<json::object>(root["comparison"].get());
            std::erase_if(comparison, [](const auto& field) { return field.first == "from_view" || field.first == "to_view"; });
            comparison["from"] = revisions->from;
            comparison["to"] = revisions->to;
        }
        std::erase_if(std::get<json::object>(value.get()), [](const auto& entry) {
            const auto& field = entry.second.get();
            return std::holds_alternative<json::array>(field) && std::get<json::array>(field).empty();
        });
        return value;
    }
    struct dependency_execution {
        explicit dependency_execution(config::store::snapshot settings) : document(std::move(settings)) {}

        config::store::snapshot document;
        std::map<std::string, semantic::snapshot, std::less<>> pins;
        std::set<std::pair<std::string, std::string>> active;
        std::map<std::string, output, std::less<>> completed;
        std::vector<semantic::retention_roots> roots;
        bool allow_project_code = true;
    };
    static auto revision_label(const nodes::node_reply& source) -> const std::string& {
        const auto& name = source.labels.get().revision_name;
        if (name.empty())
            throw tool_error(nodes::code::storage_failure, "source revision has no public name");
        return name;
    }
    static auto resolve_identifiers(services& s, input& in) -> coroutine::task<> {
        const auto& requested = in.selector.value();
        if (!(requested && requested->entity) && !(in.scope && in.scope->contexts && !in.scope->contexts->empty()))
            co_return;
        auto [entity, contexts] = co_await s.files.with_semantic(s.core, [selector = requested, scope = in.scope](semantic::store& store) mutable {
            auto context = [&](const std::string& name) {
                if (auto id = store.resolve_identifier("ctx", name))
                    return std::move(*id);
                throw tool_error(nodes::code::invalid_record, "unknown semantic context " + name);
            };
            std::optional<semantic::entity> entity;
            if (selector && selector->entity) {
                entity = std::move(selector->entity);
                auto known = store.resolve_identifier("sym", entity->symbol_id);
                if (!known)
                    throw tool_error("not_found", "Unknown symbol " + entity->symbol_id + ". Select the declaration by name or source path.");
                entity->symbol_id = std::move(*known);
                if (entity->context)
                    entity->context = context(*entity->context);
            }
            std::vector<std::string> contexts;
            if (scope && scope->contexts)
                for (const auto& name : *scope->contexts)
                    contexts.push_back(context(name));
            return std::pair{std::move(entity), std::move(contexts)};
        });
        if (entity)
            in.selector.value()->entity = std::move(entity);
        if (in.scope && in.scope->contexts)
            in.scope->contexts = std::move(contexts);
    }
    static auto declared_dependencies(const config::document& document, const std::string& project, const std::string& configuration,
                                      const std::vector<std::string>& outputs = {}) -> std::vector<language::project_input> {
        std::vector<language::project_input> result;
        std::set<std::pair<std::string, std::string>> active;
        auto visit = [&](this auto&& self, const std::string& owner, const std::string& name, const std::vector<std::string>& outputs) -> void {
            if (!active.emplace(owner, name).second)
                throw tool_error(nodes::code::invalid_record, "cross-project analysis dependency cycle: " + owner + "/" + name);
            const auto settings = config::resolve(document, owner);
            const auto found = settings.analysis.find(name);
            if (found == settings.analysis.end())
                throw tool_error("not_found", "dependency analysis configuration not found: " + owner + "/" + name +
                                                  ". Available analysis configurations: " + config::effective::configured_names(settings.analysis));
            std::map<std::string, builds::configuration, std::less<>> builds;
            for (const auto& [id, config] : settings.configs)
                builds.emplace(id, config.build);
            const auto graph = language::expand(found->second, builds, outputs, settings.analysis_defaults);
            for (const auto& stage : graph.stages)
                for (const auto& [port, producers] : found->second.stages.at(stage).inputs)
                    for (const auto& producer : producers)
                        if (const auto* dependency = std::get_if<language::project_input>(&producer)) {
                            result.push_back(*dependency);
                            self(dependency->project, dependency->configuration, {dependency->output});
                        }
            active.erase({owner, name});
        };
        visit(project, configuration, outputs);
        return result;
    }
    static auto read_actor(const worlds::actor& actor, const std::string& project, const semantic::snapshot& pin,
                           const std::vector<language::project_input>& declarations) -> worlds::actor {
        if (pin.project == project)
            return actor;
        if (!std::ranges::any_of(declarations,
                                 [&](const auto& dependency) { return dependency.project == pin.project && dependency.worldline == pin.worldline; }))
            throw tool_error(nodes::code::permission_denied, "view contains an undeclared project dependency: " + pin.project);
        return actor;
    }
    static auto authorize_snapshot(services& s, const worlds::actor& actor, const std::string& project, const semantic::snapshot& pin,
                                   const std::vector<language::project_input>& declarations) -> coroutine::task<nodes::node_reply> {
        const auto allowed = read_actor(actor, project, pin, declarations);
        if (pin.project != project) {
            bool matches = false;
            for (const auto& dependency : declarations) {
                if (dependency.project != pin.project || dependency.worldline != pin.worldline)
                    continue;
                if (!dependency.version || *dependency.version == pin.version) {
                    matches = true;
                    break;
                }
                const auto selected_pin = co_await selected(s, pin.project, pin.worldline, *dependency.version, allowed);
                if (selected_pin.version == pin.version) {
                    matches = true;
                    break;
                }
            }
            if (!matches)
                throw tool_error(nodes::code::permission_denied, "view contains an undeclared dependency revision: " + pin.project);
        }
        co_return co_await selected(s, pin.project, pin.worldline, pin.version, allowed);
    }
    static void compact_coverage(semantic::coverage& coverage) {
        std::set<std::string, std::less<>> scopes;
        std::erase_if(coverage.available, [&](const auto& scope) { return !scopes.insert(json::write(scope)).second; });

        std::map<std::string, std::size_t, std::less<>> groups;
        auto entries = std::exchange(coverage.missing, {});
        for (auto& entry : entries) {
            auto key = json::write(std::tie(entry.scope, entry.reason, entry.phase, entry.deferred));
            auto [found, inserted] = groups.try_emplace(std::move(key), coverage.missing.size());
            if (inserted)
                coverage.missing.push_back(std::move(entry));
            else {
                auto& units = coverage.missing[found->second].units;
                std::ranges::move(entry.units, std::back_inserter(units));
            }
        }
        for (auto& entry : coverage.missing) {
            std::ranges::sort(entry.units);
            entry.units.erase(std::ranges::unique(entry.units).begin(), entry.units.end());
        }
    }
    static auto locate_comparison(services& s, const std::string& project, semantic::impact_comparison& result,
                                  const std::vector<language::project_input>& declarations, const worlds::actor& actor) -> coroutine::task<> {
        using key = std::tuple<std::string, std::string, std::string, std::string>;
        std::map<key, std::vector<std::reference_wrapper<semantic::locator>>> files;
        for (auto& evidence : result.evidence) {
            auto include = [&](semantic::locator& location) {
                if (!location.source)
                    return;
                const auto& pin = semantic::snapshot_for(evidence.snapshots, location.project.value_or(project));
                files[{pin.project, pin.worldline, pin.version, location.source->path}].push_back(std::ref(location));
            };
            for (auto& row : evidence.occurrences)
                include(row.location);
            for (auto& row : evidence.references)
                include(row.location);
            for (auto& row : evidence.relations)
                if (row.ownership.origin.location)
                    include(*row.ownership.origin.location);
            for (auto& row : evidence.scopes)
                include(row.location);
            for (auto& row : evidence.diagnostics) {
                include(row.location);
                for (auto& related : row.related_locations)
                    include(related);
            }
        }
        for (const auto& [file, locations] : files) {
            const auto& [owner, line, revision, path] = file;
            const auto source = co_await node_call(s, owner, {.action = "read", .worldline = line, .revision = revision, .target = path},
                                                   read_actor(actor, project, semantic::snapshot{owner, line, revision, ""}, declarations), true);
            const auto found = std::ranges::find(source.files, path, &nodes::file_view::path);
            if (found == source.files.end())
                throw tool_error("invalid_semantic_range", "impact location has no file in its snapshot");
            const source_positions positions{found->encoding == "hex" ? lines::unhex(found->text) : found->text};
            for (semantic::locator& location : locations)
                location.position = positions.locate(*location.source);
        }
        for (auto& evidence : result.evidence) {
            std::multimap<std::pair<semantic::symbol_id, semantic::context_id>, std::reference_wrapper<const semantic::records::occurrence>> occurrences;
            for (const auto& row : evidence.occurrences)
                occurrences.emplace(std::pair{row.symbol, row.ownership.context}, std::cref(row));
            for (auto& item : evidence.items) {
                auto [from, to] = occurrences.equal_range({item.symbol_id, item.context});
                std::set<semantic::locator> definitions, declarations;
                for (auto at = from; at != to; ++at) {
                    const auto& row = at->second.get();
                    if (std::ranges::contains(row.roles, semantic::role::make<"definition">()))
                        definitions.insert(row.location);
                    if (std::ranges::contains(row.roles, semantic::role::make<"declaration">()))
                        declarations.insert(row.location);
                }
                item.definitions.assign(definitions.begin(), definitions.end());
                item.declarations.assign(declarations.begin(), declarations.end());
            }
        }
    }
    static auto read_view(services& s, const std::string& project, const std::string& id, const input& in, const worlds::actor& actor,
                          const std::vector<language::project_input>& declarations, std::optional<std::string> reproject_version = std::nullopt,
                          std::optional<semantic::view_id> base = std::nullopt) -> coroutine::task<output> {
        auto [description, earlier, reading] = co_await s.files.with_semantic(s.core, [id, base](semantic::store& store) {
            std::set<semantic::view_id> ids{id};
            std::optional<semantic::view> previous;
            if (base) {
                ids.insert(*base);
                previous = store.describe(*base);
            }
            return std::tuple{store.describe(id), std::move(previous), store.protect(std::move(ids))};
        });
        const auto found = std::ranges::find(description.snapshots, project, &semantic::snapshot::project);
        if (found == description.snapshots.end())
            throw tool_error("not_found", "semantic view not found in this project");
        const auto& snapshot = *found;
        std::map<std::string, std::string, std::less<>> labels;
        std::map<std::tuple<std::string, std::string, std::string>, std::string> revisions;
        auto label_pin = [&](const semantic::snapshot& pin, const nodes::node_reply& source) {
            revisions.emplace(std::tuple{pin.project, pin.worldline, pin.version}, revision_label(source));
        };
        for (const auto& pin : description.snapshots) {
            const auto source = co_await authorize_snapshot(s, actor, project, pin, declarations);
            labels.emplace(pin.project, revision_label(source));
            label_pin(pin, source);
        }
        if (earlier) {
            for (const auto& pin : earlier->snapshots) {
                const auto source = co_await authorize_snapshot(s, actor, project, pin, declarations);
                label_pin(pin, source);
            }
        }
        semantic::request request{.project = project,
                                  .worldline = snapshot.worldline,
                                  .version = snapshot.version,
                                  .configuration = description.configuration,
                                  .view = id,
                                  .from_view = base,
                                  .to_view = base ? std::optional{id} : std::nullopt,
                                  .action = in.action.value().value_or(semantic::tool_action::make<"diagnostics">()).str(),
                                  .selector = in.selector.value(),
                                  .include = in.include.value_or(std::vector<std::string>{}),
                                  .relations = in.relations.value_or(std::vector<semantic::relation_kind>{}),
                                  .changes = in.changes.value().value_or(std::vector<std::string>{}),
                                  .direction = in.direction.value_or(json::literal<"outgoing", "incoming", "both">{}),
                                  .depth = in.depth.value_or(description.defaults.relation_depth),
                                  .execution_receipts = in.execution_receipts.value()};
        request.scope = in.scope.value_or(scope_filter{}).extent();
        if (in.target_region.value() && request.selector && request.selector->name)
            request.target = semantic::resolution_target{*request.selector->name, in.target_region.value()};
        semantic::result result;
        try {
            result = co_await s.files.with_semantic(s.core, [id, request](semantic::store& store) {
                const auto selected = store.load(id);
                if (!request.from_view)
                    return selected->query(request, true);
                const auto before = store.load(*request.from_view);
                auto comparison = request;
                if (request.target) {
                    auto definition = request;
                    definition.action = semantic::query_action::make<"definitions">();
                    definition.from_view.reset();
                    definition.to_view.reset();
                    definition.include = {"declarations"};
                    auto candidates = selected->query(std::move(definition), true);
                    if (candidates.status == "ambiguous" || candidates.items.size() != 1)
                        return candidates;
                    const auto& item = candidates.items.front();
                    comparison.selector = semantic::selection{.entity = semantic::entity{item.symbol_id, item.context}};
                    comparison.target.reset();
                }
                return semantic::compare_views(*before, *selected, std::move(comparison), true);
            });
        } catch (const std::invalid_argument& e) {
            throw tool_error(nodes::code::invalid_record, e.what());
        }
        const bool compiler_errors_only = !result.coverage.missing.empty() && std::ranges::all_of(result.coverage.missing, [](const auto& missing) {
            return missing.reason == semantic::tentative_cpp_types;
        });
        output out{.configuration = description.configuration,
                   .worldline = snapshot.worldline,
                   .version = snapshot.version,
                   .view = std::optional{id},
                   .stale = result.status == "partial" && !compiler_errors_only,
                   .snapshots = result.snapshots,
                   .status = result.status.str(),
                   .coverage = std::move(result.coverage),
                   .items = std::move(result.items),
                   .symbols = std::move(result.symbols),
                   .producers = std::move(result.producers),
                   .consumers = std::move(result.consumers),
                   .types = std::move(result.types),
                   .typed_ranges = std::move(result.typed_ranges),
                   .occurrences = std::move(result.occurrences),
                   .references = std::move(result.references),
                   .scopes = std::move(result.scopes),
                   .relations = std::move(result.relations),
                   .diagnostics = std::move(result.diagnostics),
                   .impact = std::move(result.impact),
                   .comparison = std::move(result.comparison),
                   .query_nodes = result.query_nodes,
                   .code = std::move(result.code),
                   .message = std::move(result.message)};
        out.revision_labels = std::move(labels);
        out.source.value().project = project;
        out.source.value().roots = std::move(reading);
        if (earlier && out.comparison) {
            const auto& base = semantic::snapshot_for(earlier->snapshots, project);
            out.source.value().compared =
                source_comparison{revisions.at({base.project, base.worldline, base.version}), revisions.at({project, snapshot.worldline, snapshot.version})};
            co_await locate_comparison(s, project, *out.comparison, declarations, actor);
        }
        out.revision_names = std::move(revisions);
        if (in.execution_receipts.value().value_or(false)) {
            out.shard_receipts = std::move(description.receipts);
            out.artifact_receipts = std::move(description.artifact_receipts);
        }
        if (auto profile = std::ranges::find_if(
                description.effective_profile,
                [](const auto& value) { return value.kind == semantic::input_kind::project_model && value.name == "analysis/configuration"; });
            profile != description.effective_profile.end())
            out.environment = profile->object;
        std::map<std::pair<std::string, std::string>, std::optional<source_positions>> positions;
        const bool sources = request.action == "inspect" || std::ranges::contains(request.include, "source");
        std::map<std::pair<std::string, std::string>, std::string> texts;
        // Semantic offsets count code points.
        auto slice = [](std::string_view text, const semantic::place& range) {
            std::size_t byte = 0, begin = text.size();
            for (std::uint64_t point = 0; byte < text.size() && point < range.end; ++point) {
                if (point == range.begin)
                    begin = byte;
                const auto c = static_cast<unsigned char>(text[byte]);
                byte += c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
            }
            return std::string{text.substr(begin, std::min(byte, text.size()) - std::min(begin, byte))};
        };
        auto enlist = [&](const semantic::locator& at) {
            if (at.source)
                positions.try_emplace(std::pair{at.project.value_or(project), at.source->path});
        };
        for (const auto& row : out.occurrences) {
            enlist(row.location);
            if (sources && row.body && std::ranges::contains(out.items, std::pair{row.symbol, row.ownership.context}, [](const auto& item) {
                    return std::pair{item.symbol_id, item.context};
                }))
                positions.try_emplace(texts.try_emplace(std::pair{row.location.project.value_or(project), row.body->path}).first->first);
        }
        for (const auto& row : out.references)
            enlist(row.location);
        for (const auto& row : out.relations)
            if (row.ownership.origin.location)
                enlist(*row.ownership.origin.location);
        for (const auto& row : out.scopes)
            enlist(row.location);
        for (const auto& row : out.diagnostics) {
            enlist(row.location);
            for (const auto& at : row.related_locations)
                enlist(at);
        }
        const bool reprojecting = reproject_version && *reproject_version != snapshot.version;
        if (reprojecting) {
            std::vector<std::reference_wrapper<semantic::place>> targets;
            std::vector<semantic::place> places;
            auto track = [&](std::optional<semantic::place>& place, const std::optional<std::string>& owner) {
                if (place && owner.value_or(project) == project) {
                    targets.push_back(std::ref(*place));
                    places.push_back(*place);
                }
            };
            for (auto& row : out.occurrences) {
                track(row.location.source, row.location.project);
                track(row.selection, row.location.project);
                track(row.body, row.location.project);
            }
            for (auto& row : out.references)
                track(row.location.source, row.location.project);
            for (auto& row : out.relations)
                if (auto& location = row.ownership.origin.location)
                    track(location->source, location->project);
            for (auto& row : out.scopes)
                track(row.location.source, row.location.project);
            for (auto& row : out.typed_ranges) {
                targets.push_back(std::ref(row.range));
                places.push_back(row.range);
            }
            for (auto& row : out.diagnostics) {
                track(row.location.source, row.location.project);
                for (auto& at : row.related_locations)
                    track(at.source, at.project);
            }
            if (!places.empty()) {
                auto reply = co_await node_call(s, project,
                                                {.action = "scope_classify",
                                                 .worldline = snapshot.worldline,
                                                 .revision = *reproject_version,
                                                 .target = snapshot.version,
                                                 .scope_hints = {.reproject_places = std::move(places)}},
                                                read_actor(actor, project, snapshot, declarations), true);
                if (!reply.classification || (!reply.classification->sealed_body_only && !reply.classification->comment_or_whitespace_only) ||
                    reply.reprojected.size() != targets.size() || std::ranges::any_of(reply.reprojected, [](const auto& item) { return !item.has_value(); }))
                    throw tool_error("reprojection_stale", "CRDT anchor reprojection unavailable; full analysis required");
                for (std::size_t i = 0; i < targets.size(); ++i)
                    targets[i].get() = *reply.reprojected[i];
            }
            out.version = *reproject_version;
            const auto projected = co_await selected(s, project, snapshot.worldline, *reproject_version, actor);
            out.revision_labels.value().insert_or_assign(project, revision_label(projected));
            for (auto& pin : out.snapshots)
                if (pin.project == project) {
                    pin.version = *reproject_version;
                    out.revision_names.value().emplace(std::tuple{project, pin.worldline, pin.version}, revision_label(projected));
                }
        }
        for (auto& [key, index] : positions) {
            const auto& [input_project, path] = key;
            auto pin = semantic::snapshot_for(description.snapshots, input_project);
            if (reprojecting && input_project == project)
                pin.version = *reproject_version;
            auto source = co_await node_call(s, input_project, {.action = "read", .worldline = pin.worldline, .revision = pin.version, .target = path},
                                             read_actor(actor, project, pin, declarations), true);
            const auto found = std::ranges::find(source.files, path, &nodes::file_view::path);
            if (found == source.files.end())
                throw tool_error("invalid_semantic_range", "semantic location has no file in its snapshot");
            const auto text = found->encoding == "hex" ? lines::unhex(found->text) : found->text;
            if (const auto wanted = texts.find(key); wanted != texts.end())
                wanted->second = text;
            index.emplace(text);
        }
        auto locate = [&](semantic::locator& at) {
            if (!at.project)
                at.project = project;
            if (!at.source)
                return;
            const auto& range = *at.source;
            at.position = positions.at({at.project.value_or(project), range.path})->locate(range);
        };
        std::map<std::pair<std::string, std::string>, std::vector<std::reference_wrapper<const semantic::records::occurrence>>> occurrences;
        for (auto& row : out.occurrences) {
            locate(row.location);
            occurrences[{row.symbol, row.ownership.context}].push_back(std::cref(row));
        }
        for (auto& row : out.references)
            locate(row.location);
        for (auto& row : out.relations)
            if (row.ownership.origin.location)
                locate(*row.ownership.origin.location);
        for (auto& row : out.scopes)
            locate(row.location);
        for (auto& row : out.diagnostics) {
            locate(row.location);
            for (auto& at : row.related_locations)
                locate(at);
        }
        if (!in.export_all.value_or(false)) {
            std::map<std::string, std::vector<std::reference_wrapper<semantic::locator>>, std::less<>> diagnostic_locations;
            for (auto& row : out.diagnostics) {
                if (row.location.source)
                    diagnostic_locations[row.location.project.value_or(project)].push_back(std::ref(row.location));
                for (auto& at : row.related_locations)
                    if (at.source)
                        diagnostic_locations[at.project.value_or(project)].push_back(std::ref(at));
            }
            for (const auto& [owner, locations] : diagnostic_locations) {
                const auto& pin = semantic::snapshot_for(description.snapshots, owner);
                std::set<std::string, std::less<>> paths;
                for (const semantic::locator& location : locations)
                    paths.insert(location.source->path);
                const auto& revision = reprojecting && owner == project ? *reproject_version : pin.version;
                const auto locks =
                    co_await diagnostic_locks(s, owner, pin.worldline, revision, {paths.begin(), paths.end()}, read_actor(actor, project, pin, declarations));
                for (semantic::locator& location : locations)
                    location.lock = diagnostic_lock(locks, *location.source);
            }
        }
        for (auto& item : out.items) {
            std::set<semantic::locator> definitions, declarations;
            for (const semantic::records::occurrence& occurrence : occurrences[{item.symbol_id, item.context}]) {
                if (std::ranges::contains(occurrence.roles, semantic::role::make<"definition">())) {
                    definitions.insert(occurrence.location);
                    const auto text = occurrence.body ? texts.find({occurrence.location.project.value_or(project), occurrence.body->path}) : texts.end();
                    if (!item.source && text != texts.end()) {
                        item.source = slice(text->second, *occurrence.body);
                        item.source_location = semantic::locator{.source = occurrence.body, .project = occurrence.location.project};
                    }
                }
                if (std::ranges::contains(occurrence.roles, semantic::role::make<"declaration">()))
                    declarations.insert(occurrence.location);
            }
            item.definitions.assign(definitions.begin(), definitions.end());
            item.declarations.assign(declarations.begin(), declarations.end());
        }
        // Bodies and scopes that inspect or definitions return register
        // silently, so a later text edit snaps to them; only a scope
        // request replies with their references.
        const bool reveal = request.action == "scopes" || std::ranges::contains(request.include, "scope");
        if (!in.export_all.value_or(false) && (reveal || request.action == "inspect" || request.action == "definitions")) {
            std::map<std::string, nodes::node_request, std::less<>> grouped;
            std::map<std::string, std::size_t, std::less<>> offsets;
            auto group = [&](const std::string& input_project) -> nodes::node_request& {
                auto [found, created] = grouped.try_emplace(input_project);
                if (created) {
                    const auto& pin = semantic::snapshot_for(description.snapshots, input_project);
                    found->second = {.action = "scope_register", .worldline = pin.worldline, .revision = pin.version};
                    found->second.configuration = description.configuration;
                    found->second.environment = out.environment.value_or("");
                }
                return found->second;
            };
            for (std::size_t i = 0; i < out.scopes.size(); ++i) {
                const auto& row = out.scopes[i];
                if (row.location.source) {
                    group(row.location.project.value_or(project)).analyzed_scopes.push_back(row);
                    offsets.emplace(row.id, i);
                }
            }
            std::map<semantic::symbol_id, std::reference_wrapper<const semantic::records::symbol>> symbols_by_id;
            for (const auto& sym : out.symbols)
                symbols_by_id.try_emplace(sym.id, std::cref(sym));
            std::map<semantic::type_id, const semantic::records::type*> types_by_id;
            for (const auto& type : out.types)
                types_by_id.try_emplace(type.id, &type);
            for (const auto& row : out.occurrences)
                if (channels::is_body_range(row) && std::ranges::contains(out.items, std::pair{row.symbol, row.ownership.context},
                                                                          [](const auto& item) { return std::pair{item.symbol_id, item.context}; })) {
                    auto& reg = group(row.location.project.value_or(project));
                    reg.body_ranges.try_emplace(row.symbol, *row.body);
                    if (const auto sym = symbols_by_id.find(row.symbol);
                        sym != symbols_by_id.end() && channels::is_sealed_body(sym->second.get(), row, types_by_id))
                        reg.scope_hints.sealed_bodies.insert(row.symbol);
                }
            for (auto& [input_project, registration] : grouped) {
                auto pin = semantic::snapshot_for(description.snapshots, input_project);
                if (reprojecting && input_project == project) {
                    pin.version = *reproject_version;
                    registration.revision = *reproject_version;
                }
                auto reply = co_await node_call(s, input_project, std::move(registration), read_actor(actor, project, pin, declarations));
                if (reveal)
                    for (auto& row : reply.scopes)
                        out.scopes.at(offsets.at(row.id)) = std::move(row);
            }
        }
        compact_coverage(out.coverage);
        co_return out;
    }
    static auto resolve_target(const semantic::result& selected, const semantic::entity& entity, bool same_revision)
        -> std::optional<semantic::resolution_target> {
        if (selected.items.size() != 1)
            return {};
        const auto found = std::ranges::find(selected.symbols, entity.symbol_id, &semantic::records::symbol::id);
        if (found == selected.symbols.end())
            return {};
        const auto& declaration = *found;
        for (const auto& occurrence : selected.occurrences)
            if (occurrence.symbol == entity.symbol_id && occurrence.location.source) {
                const auto& at = *occurrence.location.source;
                semantic::resolution_target target{.name = {.text = declaration.qualified_name.empty() ? declaration.name : declaration.qualified_name,
                                                            .kind = declaration.kind,
                                                            .path = at.path}};
                if (same_revision)
                    target.occurrence = at;
                return target;
            }
        return {};
    }

    static auto analysis_name(const input& in, const config::effective& settings) -> std::string {
        const auto& profiles = settings.analysis;
        if (in.configuration.value()) {
            const auto& name = *in.configuration.value();
            if (!profiles.contains(name))
                throw tool_error("not_found", "analysis configuration not found: " + name +
                                                  ". Available analysis configurations: " + config::effective::configured_names(profiles));
            return name;
        }
        if (settings.default_analysis_configuration)
            return *settings.default_analysis_configuration;
        throw tool_error(nodes::code::invalid_record,
                         "name an analysis configuration. Available analysis configurations: " + config::effective::configured_names(profiles));
    }

    static auto environment_of(const language::configuration& profile, const std::map<std::string, builds::configuration, std::less<>>& builds,
                               const language::graph& graph) -> std::string {
        std::vector<std::pair<std::string, std::string>> fingerprints;
        for (const auto& id : graph.stages) {
            const auto stage = language::resolve(profile.stages.at(id), graph.defaults);
            fingerprints.emplace_back(id, language::fingerprint(stage, builds).str());
        }
        return content::hash_of(json::write(std::tuple{fingerprints, graph.outputs, graph.defaults})).str();
    }

    struct expected_dependencies {
        std::map<std::string, semantic::snapshot, std::less<>> snapshots;
        std::map<std::string, std::string, std::less<>> environments;
    };

    static auto pin_dependencies(services& s, const semantic::snapshot& primary, const std::vector<language::project_input>& declarations,
                                 const worlds::actor& actor) -> coroutine::task<decltype(expected_dependencies::snapshots)> {
        decltype(expected_dependencies::snapshots) snapshots;
        snapshots.emplace(primary.project, primary);
        std::set<std::tuple<std::string, std::string, std::optional<std::string>>> requested;
        for (const auto& dependency : declarations) {
            if (!requested.emplace(dependency.project, dependency.worldline, dependency.version).second)
                continue;
            const auto source = co_await node_call(
                s, dependency.project, {.action = "head", .worldline = dependency.worldline, .revision = dependency.version.value_or("")}, actor, true);
            auto [selected, added] = snapshots.try_emplace(dependency.project, dependency.project, dependency.worldline, source.version, "");
            if (!added && (selected->second.worldline != dependency.worldline || selected->second.version != source.version))
                throw tool_error(nodes::code::invalid_record, "a project has conflicting dependency selections: " + dependency.project);
        }
        co_return snapshots;
    }

    static auto dependency_selection(services& s, const config::document& document, const semantic::snapshot& primary,
                                     const std::vector<language::project_input>& declarations, const worlds::actor& actor)
        -> coroutine::task<expected_dependencies> {
        expected_dependencies expected{.snapshots = co_await pin_dependencies(s, primary, declarations, actor), .environments = {}};
        for (const auto& dependency : declarations) {
            const auto key = json::write(std::tuple{dependency.project, dependency.worldline, dependency.configuration, dependency.output});
            if (expected.environments.contains(key))
                continue;
            const auto settings = config::resolve(document, dependency.project);
            const auto& profile = settings.analysis.at(dependency.configuration);
            std::map<std::string, builds::configuration, std::less<>> builds;
            for (const auto& [name, config] : settings.configs)
                builds.emplace(name, config.build);
            const auto graph = language::expand(profile, builds, {dependency.output}, settings.analysis_defaults);
            expected.environments.emplace(key, environment_of(profile, builds, graph));
        }
        co_return expected;
    }

    static auto matches_dependencies(const semantic::view& view, const expected_dependencies& expected) -> bool {
        if (view.snapshots.size() != expected.snapshots.size())
            return false;
        for (const auto& [project, snapshot] : expected.snapshots) {
            const auto pinned = std::ranges::find(view.snapshots, project, &semantic::snapshot::project);
            if (pinned == view.snapshots.end() || pinned->worldline != snapshot.worldline || pinned->version != snapshot.version)
                return false;
        }
        if (expected.environments.empty())
            return true;
        if (!view.computation || view.computation->dependencies.size() != expected.environments.size())
            return false;
        for (const auto& [key, environment] : expected.environments) {
            const auto found = view.computation->dependencies.find(key);
            if (found == view.computation->dependencies.end())
                return false;
            const auto& dependency = found->second;
            const auto graph = language::expand(dependency.profile, dependency.builds);
            if (environment_of(dependency.profile, dependency.builds, graph) != environment)
                return false;
        }
        return true;
    }

    static auto schedule_validation(services& s, input request, const worlds::actor& actor) -> coroutine::task<std::shared_ptr<backlog::execution_ticket>>;

    static auto query_revision(services& s, const std::string& project, input in, const worlds::actor& actor) -> coroutine::task<output> {
        const auto action = in.action.value().value_or(semantic::tool_action::make<"diagnostics">());
        const std::string line = "main";
        const auto document = s.snapshot();
        const auto settings = config::resolve(*document, project);
        std::optional<semantic::snapshot> base;
        if (const auto& from = in.from.value()) {
            const auto& base_line = line;
            const auto before = co_await selected(s, project, base_line, *from, actor);
            base.emplace(project, base_line, before.version, "");
        }
        if (!action.is<"plan">() && !in.configuration.value() && !settings.default_analysis_configuration) {
            if (settings.analysis.empty())
                throw tool_error("analysis_configuration_required", "Configure analysis for this project to query semantic facts.");
            throw tool_error("analysis_configuration_required", "Choose an analysis configuration: " + config::effective::configured_names(settings.analysis));
        }
        const auto name = analysis_name(in, settings);
        const auto& profile = settings.analysis.at(name);
        std::map<std::string, builds::configuration, std::less<>> builds;
        for (const auto& [id, config] : settings.configs)
            builds.emplace(id, config.build);
        const auto outputs = in.outputs.value_or(std::vector<std::string>{});
        const auto graph = language::expand(profile, builds, outputs, settings.analysis_defaults);
        if (action.is<"plan">())
            co_return output{.configuration = name, .worldline = line, .plan = graph};

        const auto source = co_await selected(s, project, line, in.version.value().value_or(""), actor);
        const auto scope = in.scope.value_or(scope_filter{}).extent();
        const auto env = environment_of(profile, builds, graph);
        auto [candidates, base_candidates, previous, held] =
            co_await s.files.with_semantic(s.core, [project, line, name, env, version = source.version, base](semantic::store& store) {
                std::optional<semantic::view> previous;
                std::set<semantic::view_id> pins;
                const auto matching = [&](const semantic::view& view) {
                    return std::ranges::any_of(view.effective_profile, [&](const auto& value) {
                        return value.kind == semantic::input_kind::project_model && value.name == "analysis/configuration" && value.object == env;
                    });
                };
                const auto collect = [&](const std::string& worldline, const std::string& revision) {
                    std::vector<semantic::view> exact;
                    for (const auto& id : store.prepared(project, worldline, revision, name, env)) {
                        exact.push_back(store.describe(id));
                        pins.insert(id);
                    }
                    return exact;
                };
                auto exact = collect(line, version);
                auto earlier = base ? collect(base->worldline, base->version) : std::vector<semantic::view>{};
                if (auto current = base ? std::nullopt : store.current(project, line, name); current && !pins.contains(*current)) {
                    auto view = store.describe(*current);
                    if (matching(view) && semantic::snapshot_for(view.snapshots, project).version != version) {
                        previous = std::move(view);
                        pins.insert(*current);
                    }
                }
                return std::tuple{std::move(exact), std::move(earlier), std::move(previous), store.protect(std::move(pins))};
            });
        auto fixed = in;
        fixed.version.value().reset();
        const semantic::request wanted{
            .action = action.view(), .selector = in.selector.value(), .scope = scope, .include = in.include.value_or(std::vector<std::string>{})};
        const auto declarations =
            candidates.empty() && !previous ? std::vector<language::project_input>{} : declared_dependencies(*document, project, name, outputs);
        const bool structural = action.is<"symbols">() || action.is<"inspect">() || action.is<"definitions">() || action.is<"scopes">();
        const bool reprojectable = structural || action.is<"diagnostics">() || action.is<"references">() || action.is<"relations">();
        const bool try_previous = previous && previous->snapshots.size() == 1 && declarations.empty() && reprojectable && !in.target_region.value();
        struct publication {
            semantic::view_id id;
            bool read_directly, has_facts;
        };
        std::optional<publication> target;
        if (!candidates.empty()) {
            const semantic::snapshot primary{project, line, source.version, ""};
            auto required = co_await dependency_selection(s, *document, primary, declarations, actor);
            auto [chosen, before] = co_await s.files.with_semantic(s.core, [&](semantic::store& store) {
                const auto choose = [&](const std::vector<semantic::view>& alternatives, const expected_dependencies& dependencies, bool check_previous) {
                    std::optional<publication> partial;
                    for (const auto& view : alternatives) {
                        if (!matches_dependencies(view, dependencies))
                            continue;
                        if (alternatives.size() == 1 && !check_previous)
                            return std::optional{publication{view.id, true, false}};
                        const auto coverage = store.project_coverage(view, wanted);
                        publication candidate{view.id, coverage.missing.empty(), !coverage.available.empty()};
                        if (candidate.read_directly)
                            return std::optional{std::move(candidate)};
                        if (!partial || (!partial->has_facts && candidate.has_facts))
                            partial = std::move(candidate);
                    }
                    return partial;
                };
                auto chosen = choose(candidates, required, try_previous);
                std::optional<publication> before;
                if (chosen && base) {
                    if (base->version == source.version && base->worldline == line)
                        before = chosen;
                    else {
                        required.snapshots.insert_or_assign(project, *base);
                        before = choose(base_candidates, required, false);
                    }
                }
                return std::pair{std::move(chosen), std::move(before)};
            });
            target = std::move(chosen);
            if (target) {
                if (base) {
                    if (before)
                        co_return co_await read_view(s, project, target->id, fixed, actor, declarations, std::nullopt, before->id);
                    auto missing = in;
                    missing.version = base->version;
                    missing.from = std::nullopt;
                    co_return co_await query_revision(s, project, std::move(missing), actor);
                }
                if (target->read_directly)
                    co_return co_await read_view(s, project, target->id, fixed, actor, declarations);
            }
        }
        if (try_previous &&
            co_await s.files.with_semantic(s.core, [&](semantic::store& store) { return store.project_coverage(*previous, wanted).missing.empty(); })) {
            const auto& pin = previous->snapshots.front();
            auto classified =
                co_await node_call(s, project, {.action = "scope_classify", .worldline = line, .revision = source.version, .target = pin.version}, actor, true);
            const bool declaration_only = structural && std::ranges::none_of(in.include.value_or(std::vector<std::string>{}), [](const auto& item) {
                                              return item == "diagnostics" || item == "typed_ranges" || item == "references";
                                          });
            if (classified.classification &&
                (classified.classification->comment_or_whitespace_only ||
                 (declaration_only && classified.classification->sealed_body_only && !classified.classification->ffi_boundary_touched))) {
                try {
                    auto result = co_await read_view(s, project, previous->id, fixed, actor, declarations, source.version);
                    result.reused_units = previous->units.size();
                    co_return result;
                } catch (const tool_error& error) {
                    if (error.code != "reprojection_stale")
                        throw;
                }
            }
        }
        if (target)
            co_return co_await read_view(s, project, target->id, fixed, actor, declarations);

        output out{.worldline = line, .version = source.version};
        out.source.value().project = project;
        out.revision_labels.value().emplace(project, revision_label(source));
        out.configuration = name;
        out.status = "partial";
        out.code = "analysis_pending";
        out.message = "The requested revision has no published semantic results yet.";
        out.coverage.requested = scope;
        out.coverage.requested.facts = semantic::required_facts(wanted.action, wanted.include);
        out.coverage.missing.push_back({.scope = out.coverage.requested, .reason = "No semantic view is published for this revision and configuration"});
        co_return out;
    }

    static auto observe(services& s, const std::string& project, const std::optional<std::string>& session, const std::optional<std::string>& parent, bool open,
                        output& result, const std::set<semantic::place>& shown, const worlds::actor& actor) -> coroutine::task<> {
        const bool browse = !session && !parent && !open;
        if (result.version && (!browse || !shown.empty())) {
            nodes::node_request observation{.action = browse ? "scope_observe" : "session_observe",
                                            .worldline = result.worldline,
                                            .revision = *result.version,
                                            .session = session.value_or(""),
                                            .parent = parent.value_or("")};
            for (const auto& place : shown)
                observation.observations.push_back({.range = place});
            if (!shown.empty())
                result.observed = result.revision_labels.value().at(project);
            auto observed = co_await node_call(s, project, std::move(observation), actor, browse);
            if (!browse)
                result.handle = std::move(observed.coordination.get().session);
            result.parent = std::move(observed.coordination.get().parent);
            result.active_locks = summarize_locks(observed);
        }
    }

    static auto query(services& s, input in, const worlds::actor& actor) -> coroutine::task<output> {
        if ((in.session.value() && !in.session.value()->empty()) || (in.parent.value() && !in.parent.value()->empty())) {
            co_await resolve_handle(s, project_of(in), in.session.value(), in.parent.value(), actor);
            in.session = std::nullopt;
            in.parent = std::nullopt;
        }
        const auto action = in.action.value().value_or(semantic::tool_action::make<"diagnostics">());
        if (action.is<"schema">()) {
            static const auto schema = [] {
                return json::value{json::object{{"shard", json::schema<semantic::shard>()},
                                                {"helper", language::helper::schemas()},
                                                {"providers", json::to_value(language::providers::describe())}}};
            }();
            co_return output{.schema = schema};
        }
        if (action.is<"describe">()) {
            auto descriptions = language::providers::describe();
            if (!project_name(in).empty()) {
                const auto settings = config::resolve(*s.snapshot(), project_of(in));
                for (const auto& [name, profile] : settings.analysis) {
                    if (in.configuration.value() && name != *in.configuration.value())
                        continue;
                    for (const auto& [_, stage] : profile.stages) {
                        auto value = language::describe_provider(stage.server);
                        if (!std::ranges::contains(descriptions, value.id, &language::description::id))
                            descriptions.push_back(std::move(value));
                    }
                }
            }
            if (in.provider.value()) {
                std::erase_if(descriptions, [&](const auto& value) { return value.id != *in.provider.value(); });
                if (descriptions.empty())
                    throw tool_error(nodes::code::invalid_record, "unknown language provider");
            }
            co_return output{.providers = std::move(descriptions)};
        }
        const auto project = project_of(in);
        auto out = co_await query_revision(s, project, in, actor);
        const bool missing = std::ranges::any_of(out.coverage.missing, [](const auto& range) { return range.phase == "analysis"; });
        if (!s.queue || !out.version || out.status != "partial" || (out.code != "analysis_pending" && !missing))
            co_return out;
        auto job = co_await schedule_validation(
            s, {.project = project, .version = out.version, .configuration = out.configuration, .scope = in.scope, .outputs = in.outputs}, actor);
        if (job && !job->done()) {
            out.code = "analysis_in_progress";
            out.message = "Analysis is in progress.";
        } else if (job) {
            try {
                (void)job->result();
            } catch (const tool_error& error) {
                out.code = error.code;
                out.message = error.what();
            } catch (const std::exception& error) {
                out.code = "analysis_failed";
                out.message = error.what();
            }
        }
        co_return out;
    }

    static auto prepare_view(services& s, mcp::call_context context, input in, mcp::notifier& note, worlds::actor actor,
                             std::shared_ptr<dependency_execution> dependencies = {}) -> coroutine::task<output> {
        if ((in.session.value() && !in.session.value()->empty()) || (in.parent.value() && !in.parent.value()->empty())) {
            co_await resolve_handle(s, project_of(in), in.session.value(), in.parent.value(), actor);
            in.session = std::nullopt;
            in.parent = std::nullopt;
        }
        if (!dependencies)
            dependencies = std::make_shared<dependency_execution>(s.snapshot());
        const auto project = project_of(in);
        const auto action = in.action.value().value_or(semantic::tool_action::make<"diagnostics">());
        const auto& document = dependencies->document;
        auto settings = config::resolve(*document, project);
        auto name = analysis_name(in, settings);
        language::computation computation;
        computation.profile = settings.analysis.at(name);
        for (const auto& [id, config] : settings.configs)
            computation.builds.emplace(id, config.build);
        output out{.configuration = name};
        computation.project = project;
        const std::string line = "main";
        out.worldline = line;
        auto& builds = computation.builds;
        auto& profile = computation.profile;
        language::graph graph;
        try {
            graph = language::expand(profile, builds, in.outputs.value_or(std::vector<std::string>{}), settings.analysis_defaults);
        } catch (const std::invalid_argument& error) {
            throw tool_error(nodes::code::invalid_record, error.what());
        }
        const auto declarations = declared_dependencies(*document, project, name, in.outputs.value_or(std::vector<std::string>{}));
        if (!dependencies->active.emplace(project, name).second)
            throw tool_error(nodes::code::invalid_record, "cross-project analysis dependency cycle: " + project + "/" + name);
        struct active_dependency {
            std::shared_ptr<dependency_execution> state;
            std::pair<std::string, std::string> key;
            ~active_dependency() { state->active.erase(key); }
        } active{dependencies, {project, name}};
        out.environment = environment_of(profile, builds, graph);
        semantic::request query{.action = action.view(), .selector = in.selector.value()};
        if (query.selector) {
            try {
                semantic::validate(*query.selector);
            } catch (const std::invalid_argument& e) {
                throw tool_error(nodes::code::invalid_record, e.what());
            }
        }
        query.scope = in.scope.value_or(scope_filter{}).extent();
        for (const auto& path : query.scope.files)
            content::checked_path(path);
        if ((action.is<"definitions">() || action.is<"references">()) && !query.selector)
            throw tool_error(nodes::code::invalid_record, "definitions and references require a selector");
        if ((action.is<"definitions">() || action.is<"references">()) && query.selector->name && !query.selector->name->path)
            throw tool_error(nodes::code::invalid_record, "a named definition or reference selector requires its source path");
        const auto fixed_pin = dependencies->pins.find(project);
        if (fixed_pin != dependencies->pins.end() && fixed_pin->second.worldline != line)
            throw tool_error(nodes::code::invalid_record, "a project has conflicting snapshot selections: " + project);
        const auto source = co_await selected(
            s, project, line, in.version.value().value_or(fixed_pin == dependencies->pins.end() ? std::string{} : fixed_pin->second.version), actor);
        if (fixed_pin != dependencies->pins.end() && source.version != fixed_pin->second.version)
            throw tool_error(nodes::code::invalid_record, "a project has conflicting snapshot selections: " + project);
        dependencies->pins.insert_or_assign(project, semantic::snapshot{project, line, source.version, ""});
        out.version = source.version;
        if (query.selector && query.selector->entity) {
            try {
                co_await s.files.with_semantic(s.core, [id = query.selector->entity->symbol_id](semantic::store& store) { store.require_symbol(id); });
            } catch (const semantic::expired_symbol& e) {
                throw tool_error("not_found", e.what());
            }
        }
        semantic::request calculation;
        if ((action.is<"definitions">() || action.is<"references">()) && query.selector) {
            calculation.action = query.action;
            calculation.selector = query.selector;
            if (query.selector->entity) {
                calculation.target = co_await s.files.with_semantic(
                    s.core,
                    [project, line, name, version = source.version,
                     entity = *query.selector->entity](semantic::store& store) -> std::optional<semantic::resolution_target> {
                        auto id = store.current(project, line, name);
                        if (!id)
                            return {};
                        auto view = store.load(*id);
                        auto selected = view->query({.action = std::string{"definitions"},
                                                     .selector = semantic::selection{.entity = entity},
                                                     .scope = {.projects = {project}},
                                                     .include = {"declarations"}});
                        return resolve_target(selected, entity, semantic::snapshot_for(view->description.snapshots, project).version == version);
                    });
            }
        }
        semantic::view selected_view{.snapshots = {{project, line, source.version, ""}},
                                     .configuration = name,
                                     .effective_profile = {{semantic::input_kind::project_model, "analysis/configuration", *out.environment}},
                                     .defaults = {.relation_depth = *graph.defaults.relation_depth}};
        std::set<std::string, std::less<>> exposed;
        for (const auto& [_, producers] : graph.outputs)
            for (const auto& producer : producers)
                exposed.insert(producer.stage);
        auto requested_facts =
            in.action.value() ? semantic::required_facts(query.action, in.include.value_or(std::vector<std::string>{})) : std::vector<semantic::fact_kind>{};
        auto add_fact = [&](const semantic::fact_kind& fact) {
            if (!std::ranges::contains(requested_facts, fact))
                requested_facts.push_back(fact);
        };
        if (!in.action.value())
            for (const auto& id : exposed)
                for (const auto& fact : language::describe_provider(profile.stages.at(id).server).facts)
                    add_fact(fact);
        std::vector<language::request> requests;
        const auto file_scope = query.scope.files;
        for (const auto& id : graph.stages) {
            const auto stage = language::resolve(profile.stages.at(id), graph.defaults);
            const auto descriptor = language::describe_provider(stage.server);
            auto facts = in.action.value() ? requested_facts : descriptor.facts;
            std::erase_if(facts, [&](const auto& fact) { return !std::ranges::contains(descriptor.facts, fact); });
            if (facts.empty())
                facts = descriptor.facts;
            requests.push_back({.config = stage,
                                .stage = id,
                                .builds = language::select_builds(stage, builds),
                                .query = calculation,
                                .budget = stage.execution.budget,
                                .demand = {.files = file_scope,
                                           .facts = std::move(facts),
                                           .projects = {project},
                                           .selector = (action.is<"definitions">() || action.is<"references">()) ? query.selector : std::nullopt}});
        }
        using project_input_keys = std::map<std::string, std::set<std::tuple<semantic::input_kind, std::string, std::string, std::string>>, std::less<>>;
        for (auto& consumer : requests) {
            project_input_keys observed_inputs;
            const auto descriptor = language::describe_provider(consumer.config.server);
            for (const auto& [port, producers] : consumer.config.inputs)
                for (const auto& producer : producers)
                    if (const auto* dependency = std::get_if<language::project_input>(&producer)) {
                        const auto cache_key =
                            json::write(std::tuple{dependency->project, dependency->worldline, dependency->configuration, dependency->output});
                        if (const auto pin = dependencies->pins.find(dependency->project); pin != dependencies->pins.end()) {
                            if (pin->second.worldline != dependency->worldline)
                                throw tool_error(nodes::code::invalid_record, "a project has conflicting dependency selections: " + dependency->project);
                            if (dependency->version && *dependency->version != pin->second.version) {
                                const auto requested = co_await selected(s, dependency->project, dependency->worldline, *dependency->version,
                                                                         read_actor(actor, project, pin->second, declarations));
                                if (requested.version != pin->second.version)
                                    throw tool_error(nodes::code::invalid_record, "a project has conflicting dependency selections: " + dependency->project);
                            }
                        }
                        auto completed = dependencies->completed.find(cache_key);
                        if (completed == dependencies->completed.end()) {
                            input upstream;
                            upstream.project = dependency->project;
                            upstream.configuration = dependency->configuration;
                            upstream.version = dependency->version;
                            upstream.outputs = std::vector<std::string>{dependency->output};
                            auto fixed = dependencies->pins.find(dependency->project);
                            semantic::snapshot pin{dependency->project, dependency->worldline,
                                                   fixed == dependencies->pins.end() ? dependency->version.value_or("") : fixed->second.version, ""};
                            auto delegated = read_actor(actor, project, pin, declarations);
                            auto result = co_await prepare_view(s, context, std::move(upstream), note, std::move(delegated), dependencies);
                            completed = dependencies->completed.emplace(cache_key, std::move(result)).first;
                        }
                        const auto& result = completed->second;
                        if (!result.view.value())
                            throw tool_error("analysis_failed", "dependency analysis produced no view: " + dependency->project);
                        auto [description, held, units] = co_await s.files.with_semantic(s.core, [id = *result.view.value()](semantic::store& store) {
                            auto description = store.describe(id);
                            std::map<semantic::unit_id, semantic::unit> units;
                            for (const auto& [owner, shards] : description.units)
                                if (!shards.empty())
                                    units.emplace(owner, store.object_unit(shards.front()));
                            return std::tuple{std::move(description), store.protect({id}), std::move(units)};
                        });
                        dependencies->roots.push_back(std::move(held));
                        if (description.computation) {
                            const auto& child = *description.computation;
                            language::dependency_computation child_computation{child.profile, child.builds, child.toolchains, child.project};
                            computation.dependencies.insert_or_assign(cache_key, std::move(child_computation));
                            computation.dependencies.insert(child.dependencies.begin(), child.dependencies.end());
                        }
                        consumer.project_views.push_back(*result.view.value());
                        publishing::append_project_output(description, units, *dependency, consumer.source_facts[port]);
                        for (const auto& [owner, unit] : units) {
                            auto& inputs = consumer.project_inputs[unit.recipe.unit.project];
                            for (const auto& value : unit.direct_inputs)
                                if (value.kind != semantic::input_kind::tool && value.kind != semantic::input_kind::environment &&
                                    observed_inputs[unit.recipe.unit.project].emplace(value.kind, value.name, value.object, value.type).second)
                                    inputs.push_back(value);
                        }
                        for (const auto& pin : description.snapshots) {
                            auto selected_pin = std::ranges::find(selected_view.snapshots, pin.project, &semantic::snapshot::project);
                            if (selected_pin == selected_view.snapshots.end())
                                selected_view.snapshots.push_back(pin);
                            else if (std::tie(selected_pin->worldline, selected_pin->version, selected_pin->snapshot) !=
                                     std::tie(pin.worldline, pin.version, pin.snapshot))
                                throw tool_error(nodes::code::invalid_record, "dependency view has conflicting project snapshots: " + pin.project);
                            const auto tree = co_await selected(s, pin.project, pin.worldline, pin.version, read_actor(actor, project, pin, declarations));
                            auto& sources = consumer.sources[pin.project];
                            for (const auto& file : tree.files)
                                sources.emplace(file.path, file.digest);
                        }
                        selected_view.coverage.missing.insert(selected_view.coverage.missing.end(), description.coverage.missing.begin(),
                                                              description.coverage.missing.end());
                    }
            consumer.snapshots = selected_view.snapshots;
            for (const auto& [port, producers] : consumer.config.inputs)
                for (const auto& producer : producers)
                    if (const auto* ref = std::get_if<language::reference>(&producer)) {
                        auto& upstream = *std::ranges::find(requests, ref->stage, &language::request::stage);
                        upstream.demand.files.clear();
                        const auto input = std::ranges::find(descriptor.ports, port, &language::port::name);
                        for (const auto& fact : input->facts)
                            if (!std::ranges::contains(upstream.demand.facts, fact))
                                upstream.demand.facts.push_back(fact);
                    }
        }
        semantic::source_vector dependency_sources;
        semantic::input_vector dependency_inputs;
        project_input_keys collected_inputs;
        for (const auto& request : requests) {
            for (const auto& [owner, files] : request.sources)
                dependency_sources[owner].insert(files.begin(), files.end());
            for (const auto& [owner, inputs] : request.project_inputs)
                for (const auto& input : inputs)
                    if (collected_inputs[owner].emplace(input.kind, input.name, input.object, input.type).second)
                        dependency_inputs[owner].push_back(input);
        }
        for (auto& request : requests) {
            request.snapshots = selected_view.snapshots;
            request.sources = dependency_sources;
            request.project_inputs = dependency_inputs;
        }
        query.scope.facts = requested_facts;
        auto prepared = co_await prepare(s, context, project, name, line, source.version, std::move(requests), std::move(exposed), actor, std::ref(note), query,
                                         dependencies->allow_project_code);
        if (prepared.status != "prepared" || prepared.analysis != "analyzed")
            throw tool_error(prepared.status == "prepared" || prepared.status == "failed" ? prepared.analysis_error_code : prepared.status,
                             prepared.analysis_error.value_or(prepared.error));
        std::ranges::find(selected_view.snapshots, project, &semantic::snapshot::project)->snapshot = prepared.snapshot.str();
        selected_view.coverage.requested = std::move(query.scope);
        if (action.is<"definitions">() || action.is<"references">())
            selected_view.coverage.requested.selector = query.selector;
        selected_view.preparation = std::move(prepared.preparation.value());
        profile.defaults = graph.defaults;
        profile.outputs = graph.outputs;
        std::erase_if(profile.stages, [&](const auto& entry) { return !std::ranges::contains(graph.stages, entry.first); });
        std::set<std::string, std::less<>> used_builds;
        for (const auto& [name, stage] : profile.stages) {
            used_builds.insert(stage.build_configuration);
            for (const auto& [port, producers] : stage.inputs)
                for (const auto& producer : producers)
                    if (const auto* build = std::get_if<language::build_input>(&producer))
                        used_builds.insert(build->configuration);
        }
        std::erase_if(builds, [&](const auto& entry) { return !used_builds.contains(entry.first); });
        computation.toolchains = prepared.toolchains;
        auto units = std::move(prepared.stage_views);
        std::map<std::string, std::string, std::less<>> runtime_sources;
        if (std::ranges::any_of(profile.stages, [](const auto& stage) { return language::provider_of(stage.second.server) == "ty"; }))
            for (const auto& file : source.files)
                runtime_sources.emplace(file.path, file.digest);
        auto [published, deferred] =
            co_await s.files.with_semantic(s.core, [selected_view = std::move(selected_view), units = std::move(units), computation = std::move(computation),
                                                    checkpoints = std::move(prepared.checkpoint_views), missing = std::move(prepared.missing),
                                                    runtime_sources = std::move(runtime_sources)](semantic::store& store) mutable {
                if (selected_view.preparation->previous) {
                    auto previous = store.describe(*selected_view.preparation->previous);
                    if (previous.has_deferred_work()) {
                        selected_view.units = std::move(previous.units);
                        selected_view.checkpoint = std::move(previous.checkpoint);
                        selected_view.receipts = std::move(previous.receipts);
                        selected_view.artifact_receipts = std::move(previous.artifact_receipts);
                        for (auto& missing : previous.coverage.missing)
                            if (missing.deferred)
                                selected_view.coverage.missing.push_back(std::move(missing));
                    }
                }
                std::set<semantic::unit_id> touched;
                for (const auto& id : units) {
                    auto unit = store.describe(id);
                    std::ranges::move(unit.receipts, std::back_inserter(selected_view.receipts));
                    std::ranges::move(unit.artifact_receipts, std::back_inserter(selected_view.artifact_receipts));
                    for (const auto& [owner, shards] : unit.units) {
                        selected_view.units[owner] = shards;
                        touched.insert(owner);
                    }
                }
                for (const auto& pending : missing)
                    touched.insert(pending.units.begin(), pending.units.end());
                for (const auto& id : checkpoints)
                    for (const auto& [owner, shards] : store.describe(id).units) {
                        selected_view.checkpoint[owner] = shards;
                        touched.insert(owner);
                    }
                std::erase_if(selected_view.coverage.missing, [&](const auto& pending) {
                    return std::ranges::all_of(pending.units, [&](const auto& unit) { return touched.contains(unit); });
                });
                selected_view.coverage.missing.insert(selected_view.coverage.missing.end(), missing.begin(), missing.end());
                selected_view.computation = computation;
                auto observations = runtime_sources.empty()
                                        ? std::vector<semantic::shard>{}
                                        : publishing::python_test_updates(
                                              store, selected_view, semantic::snapshot_for(selected_view.snapshots, computation.project), runtime_sources);
                const auto key = selected_view.preparation->key;
                auto view = observations.empty() ? store.publish(std::move(selected_view), {}, true)
                                                 : store.publish_records(std::move(selected_view), std::move(observations), {});
                if (const auto latest = store.preparation(key); latest && *latest != view)
                    view = *latest;
                else
                    store.make_current(view);
                return std::pair{view, store.describe(view).has_deferred_work()};
            });
        auto fixed = in;
        fixed.version.value().reset();
        auto queried = co_await read_view(s, project, published, fixed, actor, declarations);
        queried.timings = prepared.timings;
        queried.analyzed = true;
        queried.reused_units = prepared.reused_units;
        if (deferred && queried.status == "complete")
            queried.status = "partial";
        co_return queried;
    }
};

auto language_query::schedule_validation(services& s, input in, const worlds::actor& actor) -> coroutine::task<std::shared_ptr<backlog::execution_ticket>> {
    const auto project = project_of(in);
    const auto configuration = in.configuration.value().value();
    const auto revision = in.version.value().value();
    auto request = backlog::execution_request{project, "main", revision, worlds::identity_key(actor)};
    auto settings = s.snapshot();
    // A settings write bumps the counter and a dependency write moves its head; either makes an earlier job stale.
    const auto declared = declared_dependencies(*settings, project, configuration, in.outputs.value_or(std::vector<std::string>{}));
    std::vector<std::string> dependency_heads;
    for (const auto& [name, pinned] : co_await pin_dependencies(s, {project, "main", revision, ""}, declared, actor))
        if (name != project)
            dependency_heads.push_back(name + "@" + pinned.version);
    auto key = json::write(std::tie(configuration, in.scope, in.outputs, settings->revisions.counter, dependency_heads));
    auto run = [settings = std::move(settings), in = std::move(in), configuration, revision,
                actor](services& zero, mcp::notifier& progress) mutable -> coroutine::task<results> {
        services frozen{settings, zero.workers, zero.files, zero.core, zero.queue};
        auto dependencies = std::make_shared<dependency_execution>(settings);
        dependencies->allow_project_code = false;
        auto analyzed = co_await prepare_view(frozen, {}, std::move(in), progress, actor, std::move(dependencies));
        co_return results{
            .ok = analyzed.status != "failed",
            .snapshot = analyzed.version.value_or(""),
            .worldline = analyzed.worldline,
            .revision = revision,
            .analysis =
                analysis_result{.configuration = configuration, .status = analyzed.status, .timings = analyzed.timings, .reused_units = analyzed.reused_units},
            .validation_deferred = std::ranges::any_of(analyzed.coverage.missing, [](const auto& range) { return range.deferred; })};
    };
    co_return co_await s.job_queue().start_execution(s.core, std::move(request), std::move(run), backlog::validation_request{std::move(key)});
}

struct symbol_selection {
    std::optional<std::string> handle{}, parent{}, version{}, configuration{};
    std::optional<std::vector<std::string>> outputs{}, include{};
    std::optional<language_query::scope_filter> scope{};
    json::described<"Symbol name, path, path#symbol or path:line", std::optional<std::string>> target{};
    json::described<"Choose a returned entity, or select a symbol by name and filters", std::optional<semantic::selection>> selector{};
    std::optional<bool> execution_receipts{};
    json::described<"Deliver every matching row in a JSON artifact at the selected revision", std::optional<bool>> export_all{};
    json::described<"Inclusive source anchors from a group in the query overview", std::optional<overview::bounds>> range{};

    auto query(std::optional<std::string> project, std::string action) && -> language_query::input {
        return {.project = std::move(project),
                .session = std::move(handle),
                .parent = std::move(parent),
                .version = std::move(version),
                .configuration = std::move(configuration),
                .action = std::move(action),
                .scope = std::move(scope),
                .selector = std::move(selector.value()),
                .outputs = std::move(outputs),
                .include = std::move(include),
                .execution_receipts = execution_receipts,
                .export_all = export_all.value(),
                .range = std::move(range.value())};
    }
};

struct symbol_source {
    std::string worldline, revision;
};

auto symbol_source_of(services& s, language_query::input& query, const std::string& project, const worlds::actor& actor) -> coroutine::task<symbol_source> {
    co_await resolve_handle(s, project, query.session.value(), query.parent.value(), actor);
    co_return symbol_source{"main", query.version.value().value_or("")};
}

auto validate_symbol_paths(services& s, language_query::input& query, std::span<const std::string> paths, const worlds::actor& actor)
    -> coroutine::task<symbol_source> {
    const auto project = project_of(query);
    for (const auto& path : paths)
        content::checked_path(path);
    auto pinned = co_await symbol_source_of(s, query, project, actor);
    const auto source = co_await selected(s, project, pinned.worldline, pinned.revision, actor);
    for (const auto& path : paths) {
        if (std::ranges::contains(source.files, path, &nodes::file_view::path))
            continue;
        const auto files = source.files | std::views::transform(&nodes::file_view::path);
        const auto near = mnemonic::nearest(path, files);
        throw tool_error("not_found", path + " is absent from " + pinned.worldline + revision_name(source.labels.get().revision_name, source.version) +
                                          (near ? "; did you mean " + *near + "?" : std::string{}));
    }
    pinned.revision = source.version;
    query.version = pinned.revision;
    co_return pinned;
}

auto source_symbol_at_line(services& s, language_query::input& query, const std::string& path, std::uint64_t line, std::optional<std::uint64_t> column,
                           const worlds::actor& actor) -> coroutine::task<std::optional<std::string>> {
    const auto pinned = co_await validate_symbol_paths(s, query, {&path, 1}, actor);
    auto source =
        co_await node_call(s, project_of(query), {.action = "read", .worldline = pinned.worldline, .revision = pinned.revision, .target = path}, actor, true);
    const auto file = std::ranges::find(source.files, path, &nodes::file_view::path);
    if (file == source.files.end() || file->kind != "text")
        throw tool_error("invalid_argument", path + " is not a text file in the selected revision");
    const auto bytes = file->encoding == "hex" ? lines::unhex(file->text) : file->text;
    const source_positions positions{bytes};
    if (line > positions.lines.size())
        throw tool_error("invalid_argument", std::format("target line {} exceeds the {} lines in {}", line, positions.lines.size(), path));
    const auto scopes = syntax::parsed_file{path, bytes}.analyze(true).scopes;
    auto first = positions.lines[line - 1];
    auto last = line < positions.lines.size() ? positions.lines[line] : positions.size;
    if (column) {
        const auto offset = positions.offset(line, *column);
        if (!offset || *offset >= last)
            throw tool_error("invalid_argument", std::format("Column {} is outside {}:{}.", *column, path, line));
        first = *offset;
        last = first + 1;
    }
    auto covering = scopes | std::views::filter([&](const auto& scope) { return !scope.name.empty() && scope.end > first && scope.begin < last; });
    const auto best = std::ranges::min_element(covering, {}, [](const auto& scope) { return scope.end - scope.begin; });
    if (best == covering.end()) {
        query.target_region = semantic::place{path, first, last};
        co_return std::nullopt;
    }
    query.target_region = semantic::place{path, best->begin, best->end};
    co_return best->name;
}

auto select_symbol_target(services& s, language_query::input& query, std::string target, const worlds::actor& actor) -> coroutine::task<> {
    if (target.empty() || query.selector.value())
        throw tool_error(nodes::code::invalid_record, "choose either a nonempty target or a selector");
    std::optional<std::string> path, name;
    std::optional<std::uint64_t> source_line, source_column;
    if (const auto delimiter = target.find('#'); delimiter != std::string::npos) {
        if (delimiter == 0 || delimiter + 1 == target.size())
            throw tool_error("invalid_argument", "name the target as path#symbol");
        path = target.substr(0, delimiter);
        name = target.substr(delimiter + 1);
    } else if (const auto colon = target.rfind(':'); colon != std::string::npos && (colon == 0 || target[colon - 1] != ':')) {
        auto location = std::string_view{target};
        auto positive = [](std::string_view digits) {
            const auto value = util::parse_number<std::uint64_t>(digits);
            if (!value || !*value)
                throw tool_error("invalid_argument", "Use path:line or path:line:column with positive numbers.");
            return *value;
        };
        source_line = positive(location.substr(colon + 1));
        location = location.substr(0, colon);
        if (const auto separator = location.rfind(':'); separator != std::string_view::npos) {
            source_column = source_line;
            source_line = positive(location.substr(separator + 1));
            location = location.substr(0, separator);
        }
        if (location.empty())
            throw tool_error("invalid_argument", "Use path:line or path:line:column to locate the target.");
        path = location;
    } else if (target.contains('/') || syntax::supports(target))
        path = std::move(target);
    else
        name = std::move(target);
    if (path) {
        auto filter = query.scope.value_or(language_query::scope_filter{});
        if (filter.files && !std::ranges::contains(*filter.files, *path))
            throw tool_error(nodes::code::invalid_record, "the target is outside scope.files");
        filter.files = std::vector<std::string>{*path};
        query.scope = std::move(filter);
        if (source_line)
            name = co_await source_symbol_at_line(s, query, *path, *source_line, source_column, actor);
        else
            co_await validate_symbol_paths(s, query, {&*path, 1}, actor);
    }
    if (name)
        query.selector = semantic::selection{.name = semantic::named{.text = std::move(*name), .path = std::move(path)}};
}

auto observed_comparison_base(services& s, language_query::input& query, const worlds::actor& actor) -> coroutine::task<std::optional<std::string>> {
    if (!query.session.value() || !query.scope || !query.scope->files || query.scope->files->empty())
        co_return std::nullopt;
    const auto project = project_of(query);
    const auto pin = co_await symbol_source_of(s, query, project, actor);
    if (!query.session.value())
        co_return std::nullopt;
    const auto& files = *query.scope->files;
    auto region = query.target_region.value();
    if (!region && files.size() == 1 && query.selector.value() && query.selector.value()->name) {
        const auto& name = *query.selector.value()->name;
        try {
            const auto symbol = files.front() + '#' + name.text;
            auto located = co_await node_call(
                s, project, {.action = "scope_locate", .worldline = pin.worldline, .revision = pin.revision, .scope_refs = {symbol}}, actor, true);
            if (const auto found = located.located.find(symbol); found != located.located.end())
                region = found->second;
        } catch (const tool_error& error) {
            if (error.code != "no_syntax_scopes" && error.code != "symbol_not_found" && error.code != "scope_ambiguous")
                throw;
        }
    }
    auto reply = co_await node_call(
        s, project, {.action = "session_observations", .worldline = pin.worldline, .session = *query.session.value(), .symbols = files}, actor, true);
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> candidates;
    std::map<std::string, std::vector<semantic::place>, std::less<>> partial;
    for (const auto& observation : reply.coordination.get().observations) {
        if (observation.whole)
            candidates[observation.version].insert(observation.range.path);
        else if (region && observation.range.path == region->path)
            partial[observation.version].push_back(observation.range);
    }
    if (region) {
        for (auto& [revision, places] : partial) {
            if (auto known = candidates.find(revision); known != candidates.end() && known->second.contains(region->path))
                continue;
            auto projected = co_await node_call(s, project,
                                                {.action = "scope_classify",
                                                 .worldline = pin.worldline,
                                                 .revision = pin.revision,
                                                 .target = revision,
                                                 .scope_hints = {.reproject_places = std::move(places)}},
                                                actor, true);
            if (std::ranges::any_of(projected.reprojected, [&](const auto& was) {
                    return was && was->path == region->path && was->begin <= region->begin && region->end <= was->end;
                }))
                candidates[revision].insert(region->path);
        }
    }
    std::erase_if(candidates, [&](const auto& entry) { return !std::ranges::all_of(files, [&](const auto& path) { return entry.second.contains(path); }); });
    if (candidates.size() != 1)
        co_return std::nullopt;
    query.version = pin.revision;
    co_return candidates.begin()->first;
}

namespace detail {
class query_identifiers {
public:
    void set(std::string& value, std::string_view kind) {
        if (!value.empty()) {
            keys.emplace(kind, value);
            fields.emplace_back(value, kind);
        }
    }
    void set(std::optional<std::string>& value, std::string_view kind) {
        if (value)
            set(*value, kind);
    }
    void set(std::vector<std::string>& values, std::string_view kind) {
        for (auto& value : values)
            set(value, kind);
    }
    void digest(std::string& value, std::string_view kind) {
        if (content::is_hash(value))
            set(value, kind);
    }
    void add(semantic::entity& entity) {
        set(entity.symbol_id, "sym");
        set(entity.context, "ctx");
    }
    void add(semantic::extent& extent) {
        set(extent.contexts, "ctx");
        if (extent.selector && extent.selector->entity)
            add(*extent.selector->entity);
    }
    void add(semantic::artifact_location& location) { digest(location.artifact, "art"); }
    void add(semantic::locator& location) {
        if (location.artifact)
            add(*location.artifact);
    }
    void add(semantic::ownership& ownership) {
        set(ownership.owner_unit, "unit");
        set(ownership.context, "ctx");
        set(ownership.origin.occurrence, "occ");
        set(ownership.origin.reference, "ref");
        if (ownership.origin.producer && ownership.origin.producer->starts_with("unit-"))
            set(ownership.origin.producer, "unit");
        if (ownership.origin.location)
            add(*ownership.origin.location);
    }
    void add(semantic::snapshot& pin) { set(pin.snapshot, "snap"); }
    void add(semantic::item& item) {
        set(item.symbol_id, "sym");
        set(item.context, "ctx");
        set(item.type_id, "type");
        rows(item.declarations);
        rows(item.definitions);
    }
    void add(semantic::records::symbol& symbol) {
        set(symbol.id, "sym");
        add(symbol.ownership);
        set(symbol.owner, "sym");
        set(symbol.declaring_scope, "scope");
        set(symbol.type, "type");
        if (symbol.native_key)
            std::visit([&](auto& key) { add(key); }, *symbol.native_key);
        for (const auto name : {"cpp.constant_digest", "cpp.definition_digest"})
            if (const auto field = symbol.extensions.find(name); field != symbol.extensions.end() && std::holds_alternative<std::string>(field->second.get()))
                set(std::get<std::string>(field->second.get()), "fingerprint");
    }
    void add(semantic::native_identity& key) {
        set(key.owner, "sym");
        digest(key.native_key, "key");
    }
    void add(semantic::anchored_identity& key) {
        set(key.anchor.file, "file");
        set(key.anchor.declaration, "anchor");
        set(key.anchor.owner, "sym");
    }
    void add(semantic::records::application_argument& argument) {
        set(argument.type, "type");
        set(argument.declaration, "sym");
        rows(argument.elements);
    }
    void add(semantic::records::type& type) {
        set(type.id, "type");
        set(type.declaration, "sym");
        set(type.binder, "sym");
        for (const auto& values : {std::ref(type.arguments), std::ref(type.constraints), std::ref(type.elements), std::ref(type.type_parameters)})
            set(values.get(), "type");
        for (const auto& id : {std::ref(type.receiver), std::ref(type.return_type), std::ref(type.lower_bound), std::ref(type.upper_bound)})
            set(id.get(), "type");
        for (auto& group : type.parameter_groups)
            for (auto& parameter : group.parameters)
                set(parameter.type, "type");
        rows(type.application_arguments);
    }
    void add(semantic::records::occurrence& row) {
        set(row.id, "occ");
        set(row.symbol, "sym");
        add(row.ownership);
        add(row.location);
    }
    void add(semantic::records::reference& row) {
        set(row.id, "ref");
        set(row.from, "sym");
        set(row.target, "sym");
        set(row.candidates, "sym");
        set(row.target_context, "ctx");
        add(row.ownership);
        add(row.location);
    }
    void add(semantic::records::scope& row) {
        set(row.id, "scope");
        set(row.lexical_parent, "scope");
        set(row.semantic_owner, "sym");
        set(row.declared_members, "sym");
        set(row.reference, "ref");
        add(row.ownership);
        add(row.location);
        for (auto& edge : row.lookup)
            set(edge.target, "sym");
    }
    void add(semantic::records::relation& row) {
        set(row.id, "rel");
        set(row.from, "sym");
        set(row.to, "sym");
        set(row.from_context, "ctx");
        set(row.to_context, "ctx");
        set(row.reference, "ref");
        set(row.occurrence, "occ");
        set(row.fingerprint, "fingerprint");
        add(row.ownership);
        if (row.detail)
            std::visit([&](auto& detail) { add(detail); }, row.detail->variant());
    }
    void add(semantic::records::binding_detail& detail) {
        rows(detail.library_selection.candidates);
        if (detail.library_selection.selected)
            add(*detail.library_selection.selected);
    }
    void add(semantic::records::emission_detail&) {}
    void add(semantic::records::native_call_detail& detail) {
        if (detail.candidates)
            for (auto& entry : *detail.candidates)
                digest(entry.library, "art");
    }
    void add(semantic::records::diagnostic& row) {
        set(row.id, "diag");
        add(row.ownership);
        add(row.location);
        rows(row.related_locations);
    }
    void add(semantic::records::typed_range& row) {
        add(row.ownership);
        set(row.type, "type");
        set(row.overload, "sym");
        if (row.observation) {
            set(row.observation->function, "sym");
            set(row.observation->context, "ctx");
        }
        if (!row.substitutions.empty()) {
            for (const auto& [key, type] : row.substitutions) {
                keys.emplace("type", key);
                keys.emplace("type", type);
            }
            substitutions.push_back(std::ref(row.substitutions));
        }
    }
    void add(semantic::impact_path& path) {
        add(path.seed);
        add(path.target);
        for (auto& step : path.steps) {
            add(step.from);
            add(step.to);
            set(step.evidence, step.kind == "relation" ? "rel" : "ref");
        }
    }
    void add(semantic::impact_comparison& comparison) {
        for (auto& change : comparison.changes)
            add(change.subject);
        for (auto& evidence : comparison.evidence)
            facts(evidence);
        for (auto& change : comparison.reanalysis) {
            set(change.id, "unit");
            for (auto& input : change.inputs) {
                for (auto& value : input.before)
                    digest(value, input.kind == semantic::input_kind::artifact ? "art" : "input");
                for (auto& value : input.after)
                    digest(value, input.kind == semantic::input_kind::artifact ? "art" : "input");
            }
            for (auto& dependency : change.dependencies) {
                set(dependency.read.producer, "unit");
                set(dependency.read.producers, "unit");
                set(dependency.producers, "unit");
                digest(dependency.read.value, "input");
                for (auto& value : dependency.before)
                    digest(value, "input");
                for (auto& value : dependency.after)
                    digest(value, "input");
            }
        }
        for (auto& duplicate : comparison.duplicate_types) {
            add(duplicate.subject);
            add(duplicate.existing);
            set(duplicate.structural_shape_hash, "shape");
        }
        for (auto& change : comparison.degraded_types) {
            add(change.subject);
            if (change.location)
                add(*change.location);
        }
    }
    void add(language_query::output& out) {
        set(out.environment, "env");
        add(out.coverage.requested);
        rows(out.coverage.available);
        for (auto& missing : out.coverage.missing) {
            add(missing.scope);
            set(missing.units, "unit");
        }
        facts(out);
        rows(out.producers);
        rows(out.consumers);
        rows(out.impact);
        if (out.comparison)
            add(*out.comparison);
    }
    auto apply(services& s, std::set<semantic::view_id> views) -> coroutine::task<> {
        if (keys.empty() || views.empty())
            co_return;
        const auto names = co_await s.files.with_semantic(
            s.core, [keys = std::move(keys), views = std::move(views)](semantic::store& store) { return store.public_identifiers(keys, views); });
        for (auto [field, kind] : fields)
            field.get() = names.at({std::string{kind}, field.get()});
        for (std::map<semantic::type_id, semantic::type_id>& values : substitutions) {
            std::map<semantic::type_id, semantic::type_id> named;
            for (const auto& [key, value] : values)
                named.emplace(names.at({"type", key}), names.at({"type", value}));
            values = std::move(named);
        }
    }

private:
    template <class T> void rows(std::vector<T>& values) {
        for (auto& row : values)
            add(row);
    }
    template <class Result> void facts(Result& result) {
        rows(result.snapshots);
        rows(result.items);
        rows(result.symbols);
        rows(result.types);
        rows(result.typed_ranges);
        rows(result.occurrences);
        rows(result.references);
        rows(result.scopes);
        rows(result.relations);
        rows(result.diagnostics);
    }
    std::set<semantic::identifier_key> keys;
    std::vector<std::pair<std::reference_wrapper<std::string>, std::string_view>> fields;
    std::vector<std::reference_wrapper<std::map<semantic::type_id, semantic::type_id>>> substitutions;
};

struct projection {
    std::string_view field;
    std::size_t (*count)(const language_query::output&);
};

constexpr auto projections = [] {
    using output = language_query::output;
    std::array<projection, semantic::query_action::names.size()> by_action{};
    by_action.fill({"items", +[](const output& result) { return result.items.size(); }});
    auto set = [&]<meta::fixed_string Name, auto Member> {
        by_action[semantic::query_action::make<Name>().value()] = {Name.view(), +[](const output& result) { return (result.*Member).size(); }};
    };
    set.template operator()<"diagnostics", &output::diagnostics>();
    set.template operator()<"references", &output::references>();
    set.template operator()<"relations", &output::relations>();
    set.template operator()<"scopes", &output::scopes>();
    by_action[semantic::query_action::make<"impact">().value()] = {"impact", +[](const output& result) {
                                                                       if (!result.comparison)
                                                                           return result.impact.size();
                                                                       const auto& comparison = *result.comparison;
                                                                       return result.impact.size() + comparison.changes.size() + comparison.reanalysis.size() +
                                                                              comparison.duplicate_types.size() + comparison.topology.size() +
                                                                              comparison.degraded_types.size();
                                                                   }};
    return by_action;
}();
} // namespace detail

auto export_symbol_query(services& s, const std::string& project, std::string_view tool, semantic::query_action action,
                         const std::optional<overview::bounds>& range, language_query::output out) -> coroutine::task<language_query::output> {
    using output = language_query::output;
    if (out.status == "failed")
        co_return out;
    const auto& projection = detail::projections[action.value()];
    auto rows = out.status == "ambiguous" ? out.items.size() : projection.count(out);
    auto document = language_query::mcp_data(std::move(out));
    if (range)
        rows = overview::restrict_to(document, project, projection.field, *range);
    output summary;
    summary.artifact = co_await deliver_query_report(s, project, "analysis-" + action.str() + ".json", json::write(document), rows);
    auto& fields = std::get<json::object>(document.get());
    constexpr std::array<std::string_view, 12> metadata{"configuration", "worldline", "environment", "version", "stale",   "analyzed",
                                                        "snapshots",     "status",    "coverage",    "code",    "message", "range"};
    std::erase_if(fields, [&](const auto& field) { return !std::ranges::contains(metadata, field.first); });
    fields["artifact"] = json::to_value(*summary.artifact);
    const auto budget = config::resolve(*s.snapshot(), project).limits.read_max_bytes;
    if (overview::wire_bytes(document, tool, budget) > budget) {
        std::erase_if(fields, [](const auto& entry) {
            return entry.first != "artifact" && entry.first != "worldline" && entry.first != "version" && entry.first != "status";
        });
        if (overview::wire_bytes(document, tool, budget) > budget)
            throw tool_error(nodes::code::resource_limit, "The query artifact receipt exceeds the response budget.");
    }
    summary.source.value().wire = std::move(document);
    co_return summary;
}

auto wire_observations(const json::value& value, const std::string& project) -> std::set<semantic::place> {
    std::set<semantic::place> shown;
    const auto& root = std::get<json::object>(value.get());
    const auto add = [&](const json::value& location) {
        if (!std::holds_alternative<json::object>(location.get()))
            return;
        const auto& fields = std::get<json::object>(location.get());
        if (const auto owner = fields.get("project"); owner && owner->to_string().value_or(project) != project)
            return;
        if (const auto source = fields.get("source"); source)
            if (auto place = json::from_value<semantic::place>(*source); place)
                shown.insert(std::move(*place));
    };
    for (auto field : {"occurrences", "scopes"})
        if (const auto key = root.find(field); key != root.end())
            for (const auto& row : std::get<json::array>(key->second.get()))
                if (std::holds_alternative<json::object>(row.get()))
                    if (const auto location = std::get<json::object>(row.get()).get("location"); location)
                        add(*location);
    if (const auto key = root.find("items"); key != root.end())
        for (const auto& row : std::get<json::array>(key->second.get()))
            if (std::holds_alternative<json::object>(row.get())) {
                const auto& fields = std::get<json::object>(row.get());
                if (const auto body = fields.get("source_location"))
                    add(*body);
                for (auto field : {"declarations", "definitions"})
                    if (const auto key = fields.find(field); key != fields.end())
                        for (const auto& location : std::get<json::array>(key->second.get()))
                            add(location);
            }
    return shown;
}

template <class Action>
auto query_symbol(services& s, mcp::call_context context, language_query::input query, std::optional<std::string> target, std::optional<Action> action,
                  const worlds::actor& actor, bool remember = false) -> coroutine::task<language_query::output> {
    constexpr auto tool = [] {
        if constexpr (std::ranges::contains(Action::names, std::string_view{"inspect"}))
            return std::string_view{"symbol_inspect"};
        else if constexpr (std::ranges::contains(Action::names, std::string_view{"relations"}))
            return std::string_view{"symbol_relations"};
        else
            return std::string_view{"symbol_check"};
    }();
    const auto export_all = query.export_all.value_or(false);
    static constexpr auto actions = [] {
        std::array<semantic::query_action, Action::names.size()> result{};
        std::ranges::transform(Action::names, result.begin(), [](auto name) { return semantic::query_action{name}; });
        return result;
    }();
    const auto requested_action = actions[action.value_or(Action{}).value()];
    const auto range = query.range;
    if (range && !range->ordered())
        throw tool_error(nodes::code::invalid_record, "Choose an ordered source anchor range.");
    json::object follow;
    if (!export_all) {
        static constexpr std::array<std::string_view, 17> fields{
            "project",   "handle",  "parent",    "version", "configuration", "action", "scope", "selector", "outputs", "include", "execution_receipts",
            "relations", "changes", "direction", "depth",   "from",          "to",
        };
        auto data = json::to_value(query);
        follow = std::get<json::object>(std::move(data.get()));
        std::erase_if(follow, [](const auto& entry) { return !std::ranges::contains(fields, entry.first); });
        if (target)
            follow["target"] = *target;
    }
    if constexpr (std::ranges::contains(Action::names, std::string_view{"impact"})) {
        if (action && *action == "impact") {
            if (query.to.value()) {
                if (query.version.value())
                    throw tool_error("invalid_argument", "Use to to choose the impact target revision.");
                query.version = std::move(query.to.value());
            }
        } else if (query.from.value() || query.to.value())
            throw tool_error("invalid_argument", "from and to belong to impact.");
    }
    co_await language_query::resolve_identifiers(s, query);
    if (target) {
        co_await select_symbol_target(s, query, std::move(*target), actor);
    } else {
        std::set<std::string, std::less<>> paths;
        if (query.scope && query.scope->files)
            paths.insert(query.scope->files->begin(), query.scope->files->end());
        if (query.selector.value() && query.selector.value()->name && query.selector.value()->name->path)
            paths.insert(*query.selector.value()->name->path);
        if (!paths.empty()) {
            const std::vector<std::string> files{paths.begin(), paths.end()};
            co_await validate_symbol_paths(s, query, files, actor);
        }
    }
    if (query.session.value() || query.parent.value())
        co_await symbol_source_of(s, query, project_of(query), actor);
    if constexpr (std::ranges::contains(Action::names, std::string_view{"impact"})) {
        if (action && *action == "impact" && !query.from.value()) {
            auto observed = co_await observed_comparison_base(s, query, actor);
            if (!observed)
                throw tool_error("observation_required", "Set from to the source revision before the change.");
            query.from = std::move(observed);
        }
    }
    const auto project = project_of(query);
    auto session = query.session.value();
    const auto parent = query.parent.value();
    const bool open = query.open_session.value();
    auto out = co_await language_query::query(s, std::move(query), actor);
    auto label_revisions = [&](semantic::snapshot_vector& snapshots) {
        for (auto& pin : snapshots)
            pin.version = out.revision_names.value().at({pin.project, pin.worldline, pin.version});
    };
    label_revisions(out.snapshots);
    if (out.comparison)
        for (auto& evidence : out.comparison->evidence)
            label_revisions(evidence.snapshots);
    detail::query_identifiers identifiers;
    identifiers.add(out);
    std::set<semantic::view_id> views;
    if (out.view.value())
        views.insert(*out.view.value());
    if (out.comparison)
        views.insert(out.comparison->from_view);
    co_await identifiers.apply(s, std::move(views));
    if (export_all)
        co_return co_await export_symbol_query(s, project, tool, requested_action, range, std::move(out));
    if (out.version && out.revision_labels.value().contains(project)) {
        if (context.project == project)
            std::erase_if(follow, [](const auto& field) { return field.first == "project"; });
        else
            follow["project"] = project;
        if (!out.configuration.empty())
            follow["configuration"] = out.configuration;
        const auto revision = out.revision_labels.value().at(project);
        if (const auto& comparison = out.source.value().compared) {
            follow["from"] = comparison->from;
            follow["to"] = comparison->to;
            std::erase_if(follow, [](const auto& entry) { return entry.first == "version"; });
        } else if (requested_action != "impact")
            follow["version"] = revision;
        language_query::output observed{.worldline = out.worldline, .version = out.version, .revision_labels = out.revision_labels};
        const auto budget = config::resolve(*s.snapshot(), project).limits.read_max_bytes;
        const auto can_export = out.status != "failed";
        auto wire = language_query::mcp_data(std::move(out));
        auto& root = std::get<json::object>(wire.get());
        const auto primary = detail::projections[requested_action.value()].field;
        if (range)
            overview::restrict_to(wire, project, primary, *range);
        std::set<semantic::place> shown;
        bool opened = false;
        if (remember) {
            if (!session && (open || parent)) {
                co_await language_query::observe(s, project, {}, parent, open, observed, {}, actor);
                session = observed.handle;
                opened = true;
            }
            if (session) {
                root["handle"] = *session;
                follow["handle"] = *session;
                std::erase_if(follow, [](const auto& entry) { return entry.first == "parent"; });
            }
            const auto& returned_parent = opened ? observed.parent : parent;
            if (returned_parent)
                root["parent"] = *returned_parent;
            shown = wire_observations(wire, project);
            if (!shown.empty())
                root["observed"] = revision;
        }
        const auto presentation = overview::present(wire, project, tool, primary, follow, budget, can_export);
        if (presentation == overview::presentation::too_small)
            throw tool_error(nodes::code::resource_limit, "The semantic overview cannot fit the response budget.");
        if (remember) {
            if (presentation == overview::presentation::overview)
                shown.clear();
            if (!opened || !shown.empty())
                co_await language_query::observe(s, project, session, parent, false, observed, shown, actor);
            if (observed.parent && root.find("parent") == root.end()) {
                root["parent"] = *observed.parent;
                if (overview::wire_bytes(wire, tool, budget) > budget)
                    std::erase_if(root, [](const auto& entry) { return entry.first == "parent"; });
            }
            if (observed.active_locks) {
                root["active_locks"] = json::to_value(*observed.active_locks);
                if (overview::wire_bytes(wire, tool, budget) > budget)
                    std::erase_if(root, [](const auto& entry) { return entry.first == "active_locks"; });
            }
        }
        observed.source.value().wire = std::move(wire);
        co_return observed;
    }
    co_return out;
}

struct symbol_inspect : tool<"symbol_inspect",
                             "Inspect a symbol's signature, related types and source. Use definitions, symbols or scopes to narrow the facts. "
                             "Cold revisions report when analysis is in progress.",
                             &read_only_annotations> {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        std::optional<json::literal<"inspect", "definitions", "symbols", "scopes">> action{};
        json::flatten<symbol_selection> selection;
        json::described<"Set true to open a view handle and remember the source locations returned for this query", std::optional<bool>> open_handle{};
    };
    using output = language_query::output;
    static auto mcp_data(output out) -> json::value { return language_query::mcp_data(std::move(out)); }
    static auto run(services& s, mcp::call_context context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        auto& selection = in.selection.value();
        auto query = std::move(selection).query(std::move(in.project.value()), in.action.value_or(decltype(in.action)::value_type{}).str());
        query.open_session = in.open_handle.value().value_or(false);
        // NOLINTNEXTLINE(bugprone-use-after-move): query() && moves only the members it consumes; target stays
        co_return co_await query_symbol(s, context, std::move(query), std::move(selection.target.value()), in.action, actor, true);
    }
};

using relation_direction = json::literal<"outgoing", "incoming", "both">;

struct symbol_relations
    : tool<"symbol_relations", "Find references or follow relations such as calls, aliases, overrides, binds and emits.", &read_only_annotations> {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        std::optional<json::literal<"references", "relations">> action{};
        json::flatten<symbol_selection> selection;
        std::optional<std::vector<semantic::relation_kind>> relations{};
        std::optional<relation_direction> direction{};
        std::optional<std::uint64_t> depth{};
    };
    using output = language_query::output;
    static auto mcp_data(output out) -> json::value { return language_query::mcp_data(std::move(out)); }
    static auto run(services& s, mcp::call_context context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        auto& selection = in.selection.value();
        auto query = std::move(selection).query(std::move(in.project.value()), in.action.value_or(decltype(in.action)::value_type{}).str());
        query.relations = std::move(in.relations);
        query.direction = in.direction;
        query.depth = in.depth;
        // NOLINTNEXTLINE(bugprone-use-after-move): query() && moves only the members it consumes; target stays
        co_return co_await query_symbol(s, context, std::move(query), std::move(selection.target.value()), in.action, actor);
    }
};

struct symbol_check
    : tool<"symbol_check", "Read diagnostics or compare the impact of declaration and body changes between source revisions.", &read_only_annotations> {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        std::optional<json::literal<"diagnostics", "impact">> action{};
        json::flatten<symbol_selection> selection;
        json::described<"Impact base revision, such as @14. Omit when the session has a unique observation of this target", std::optional<std::string>> from{};
        json::described<"Impact target revision, such as @15. Omit to use the current session-visible revision", std::optional<std::string>> to{};
        std::optional<std::vector<json::literal<"declaration", "body">>> changes{};
        std::optional<std::vector<semantic::relation_kind>> relations{};
        std::optional<relation_direction> direction{};
        std::optional<std::uint64_t> depth{};
    };
    using output = language_query::output;
    static auto mcp_data(output out) -> json::value { return language_query::mcp_data(std::move(out)); }
    static auto run(services& s, mcp::call_context context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        auto& selection = in.selection.value();
        auto query = std::move(selection).query(std::move(in.project.value()), in.action.value_or(decltype(in.action)::value_type{}).str());
        query.from = std::move(in.from.value());
        query.to = std::move(in.to.value());
        if (in.changes) {
            auto& changes = query.changes.value().emplace();
            for (const auto& kind : *in.changes)
                changes.push_back(kind.str());
        }
        query.relations = std::move(in.relations);
        query.direction = in.direction;
        query.depth = in.depth;
        // NOLINTNEXTLINE(bugprone-use-after-move): query() && moves only the members it consumes; target stays
        co_return co_await query_symbol(s, context, std::move(query), std::move(selection.target.value()), in.action, actor);
    }
};

} // namespace tools
