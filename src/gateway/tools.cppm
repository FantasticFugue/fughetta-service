export module tools;
import utility;
import constants;
import std;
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
export import templates;
export import publication;
import native;
import delivery;

export import :analysis;

export namespace tools {
struct project_info
    : tool<"project_info", "Read project settings, the effective configuration and the available build and run operations.", &read_only_annotations> {
    struct input {
        json::described<"Project; supplied by the execution context when absent", std::optional<std::string>> project{};
    };
    struct config_view {
        std::string name;
        std::vector<std::string> adapters{};
        std::vector<std::string> operations{};
        bool enabled = true;
        bool is_default = false;
    };
    struct run_view {
        std::string name;
        std::string operation;
        std::vector<std::string> configurations;
    };
    struct settings_view {
        std::uint64_t revision;
        config::settings value;
    };
    struct output {
        std::vector<config_view> configurations{};
        std::vector<run_view> run_configurations{};
        settings_view settings;
        config::effective effective;
        std::uint32_t session_idle_seconds = 0;
    };
    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        const auto project = project_of(in);
        const auto snapshot = s.snapshot();
        const auto settings = snapshot->projects.find(project);
        if (settings == snapshot->projects.end())
            throw config::not_found(std::format("unknown project '{}'", project));
        output out{.settings = {config::revision_of(*snapshot, project), settings->second}, .effective = config::resolve(*snapshot, project)};
        const auto& e = out.effective;
        out.session_idle_seconds = e.limits.session_idle_seconds;
        for (auto& [name, c] : e.configs) {
            config_view v{.name = name, .enabled = c.enabled, .is_default = std::ranges::contains(e.default_configurations, name)};
            for (auto& [_, b] : c.build.builders)
                if (auto adapter = builds::adapter_of(b); !std::ranges::contains(v.adapters, adapter))
                    v.adapters.emplace_back(adapter);
            for (auto& [op, _] : c.build.operations)
                v.operations.push_back(op);
            out.configurations.push_back(std::move(v));
        }
        for (auto& [name, r] : e.runs)
            out.run_configurations.push_back({name, r.spec.operation, r.configurations});
        co_return out;
    }
};

struct operation_call : tool<"execute", "Run an operation on a fixed project revision with one or more configurations: send its files to an "
                                        "eligible worker for each configuration, execute the operation and the tasks it depends on, and "
                                        "return each configuration's steps, output and diagnostics, plus a test summary when the runner is "
                                        "one the service reads (CTest, Bazel, pytest). Executions read a fixed source revision. "
                                        "Use operation prepare_analysis to publish analysis for the selected revision. "
                                        "If the result is running, call execute again with its retry arguments to read the same job."> {
    static constexpr mcp::tool_annotations annotations{
        .readOnlyHint = false, .destructiveHint = true, .idempotentHint = false, .openWorldHint = true, .title = "Execute project code"};

    struct input {
        json::described<"Project; supplied by the execution context when absent", std::optional<std::string>> project{};
        json::described<"Operation to run, such as build or test; or name a saved run configuration in `run` instead", std::optional<std::string>> operation{};
        json::described<"Saved run configuration: its operation, parameters, environment and limits", std::optional<std::string>> run{};
        json::described<"Build configurations to run; omit to select the defaults", std::optional<std::vector<std::string>>> configurations{};
        json::described<"Targets, if the operation accepts them; configured targets if absent", std::optional<std::vector<std::string>>> targets{};
        json::described<"Test filter, if the operation accepts one", std::optional<std::string>> filter{};
        json::described<"Test labels, if the operation accepts them", std::optional<std::string>> labels{};
        json::described<"The view handle returned by an earlier call", std::optional<std::string>> handle{};
        json::described<"A sub-agent's first call: its parent's handle", std::optional<std::string>> parent{};
        json::described<"Recorded revision to build or test. Defaults to the current project state.", std::optional<std::string>> version{};
        json::described<"Build from a clean working tree, bypassing cached and in-flight build results", std::optional<bool>> fresh{};
        json::described<"Analysis configuration and scope for operation prepare_analysis", std::optional<language_query::preparation>> analysis{};
        json::described<"Read the result of a previously started execution job", std::optional<std::uint64_t>> job{};
        json::described<"Request cancellation of the specified execution job", std::optional<bool>> cancel{};
    };
    using output = results;

    static auto mcp_data(output out) -> json::value {
        const auto& label = out.revision_label.value();
        if (!label.empty()) {
            out.revision = out.snapshot = label;
            for (auto& configuration : out.results)
                configuration.snapshot = label;
        }
        return json::to_value(out);
    }

    static auto perform(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor,
                        std::shared_ptr<language_query::dependency_execution> dependencies = {}, bool replace_pending = false) -> coroutine::task<output> {
        auto project = project_of(in);
        const auto& named = in.run.value();
        const auto& operation = in.operation.value();
        if (named.has_value() == operation.has_value())
            throw tool_error(nodes::code::invalid_record, "name either an operation or a run configuration");
        if (operation == "prepare_analysis") {
            if (in.configurations.value() || in.targets.value() || in.filter.value() || in.labels.value() || in.fresh.value())
                throw tool_error("invalid_argument", "Pass preparation parameters in analysis, including analysis.configuration.");
            auto preparation = in.analysis.value().value_or(language_query::preparation{});
            language_query::input request{.project = project,
                                          .session = in.handle.value(),
                                          .parent = in.parent.value(),
                                          .version = in.version.value(),
                                          .configuration = std::move(preparation.configuration.value()),
                                          .scope = std::move(preparation.scope),
                                          .selector = std::move(preparation.selector),
                                          .outputs = std::move(preparation.outputs),
                                          .include = std::move(preparation.include)};
            if (preparation.action.value())
                request.action = preparation.action.value()->str();
            co_await language_query::resolve_identifiers(s, request);
            auto prepared = co_await language_query::prepare_view(s, context, std::move(request), note, actor, std::move(dependencies));
            if (!prepared.view.value() || prepared.status == "failed")
                throw tool_error(prepared.code.value_or("analysis_failed"), prepared.message.value_or("analysis produced no view"));
            const auto label = prepared.revision_labels.value().find(project);
            co_return output{.ok = true,
                             .snapshot = prepared.version.value(),
                             .worldline = std::move(prepared.worldline),
                             .revision = std::move(prepared.version.value()),
                             .analysis = analysis_result{.configuration = std::move(prepared.configuration),
                                                         .status = std::move(prepared.status),
                                                         .timings = prepared.timings,
                                                         .reused_units = prepared.reused_units},
                             .revision_label = label == prepared.revision_labels.value().end() ? std::string{} : label->second};
        }
        if (in.analysis.value())
            throw tool_error(nodes::code::invalid_record, "analysis parameters require operation prepare_analysis");
        auto e = config::resolve(*s.snapshot(), project);
        std::vector<detail::planned_job> jobs;
        std::string chosen;
        if (named) {
            if (in.targets.value() || in.filter.value() || in.labels.value())
                throw tool_error(nodes::code::invalid_record, "a run configuration carries its own parameters");
            auto& r = e.run(*named);
            chosen = r.spec.operation;
            for (const auto config : e.pick(in.configurations.value().value_or(r.configurations), chosen)) {
                auto build = config.get();
                for (auto& [key, value] : r.spec.env)
                    build.build.env[key] = value;
                config::detail::apply(build.limits, r.spec.limits);
                jobs.push_back(detail::operation(std::move(build), {.operation = chosen, .parameters = r.spec.parameters}));
            }
        } else {
            chosen = *operation;
            const bool observe_tests = chosen == "test" && !in.filter.value() && !in.labels.value() && !in.targets.value();
            for (const auto config : e.pick(in.configurations.value().value_or(std::vector<std::string>{}), chosen))
                jobs.push_back(detail::operation(config.get(),
                                                 {.operation = chosen,
                                                  .parameters = {.targets = in.targets.value().value_or(std::vector<std::string>{}),
                                                                 .filter = in.filter.value(),
                                                                 .labels = in.labels.value()}},
                                                 observe_tests));
        }
        const bool cacheable = chosen == "build";
        co_await resolve_handle(s, project, in.handle.value(), in.parent.value(), actor);
        const auto view = in.version.value().value_or("");
        co_return co_await execute_all(s, context, project, chosen, cacheable, cacheable && in.fresh.value().value_or(false), std::move(jobs), note, "main",
                                       view, actor, replace_pending);
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        if (!context.bounded_execution || !s.queue) {
            if (in.job.value())
                throw tool_error("invalid_argument", "Job results are available through MCP execute.");
            const bool replace_pending = !in.version.value();
            co_return co_await perform(s, context, std::move(in), note, actor, {}, replace_pending);
        }
        auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(constants::mcp_execution_wait);
        if (const auto& analysis = in.analysis.value(); analysis && analysis->budget.value())
            wait = std::chrono::milliseconds{std::min<std::uint64_t>(wait.count(), analysis->budget.value()->milliseconds)};
        const auto deadline = std::chrono::steady_clock::now() + wait;
        const auto project = project_of(in);
        if (in.cancel.value() && !in.job.value())
            throw tool_error("invalid_argument", "Cancel requires an execution job.");
        std::shared_ptr<backlog::execution_ticket> work;
        if (in.job.value()) {
            if (in.operation.value() || in.run.value() || in.configurations.value() || in.targets.value() || in.filter.value() || in.labels.value() ||
                in.fresh.value() || in.analysis.value() || in.parent.value() || in.handle.value())
                throw tool_error("invalid_argument", "Use job to read the fixed execution result.");
            work = co_await s.job_queue().running_execution(s.core, *in.job.value(), project, actor);
            if (in.version.value() && *in.version.value() != work->request.version)
                throw tool_error("invalid_argument", "The execution job already fixes its revision.");
            if (in.cancel.value().value_or(false) && !work->done())
                co_await s.job_queue().cancel(s.core, work->id, actor);
        } else {
            if (in.operation.value().has_value() == in.run.value().has_value())
                throw tool_error("invalid_argument", "Name either an operation or a run configuration.");
            auto settings = s.snapshot();
            services pinned{settings, s.workers, s.files, s.core, s.queue};
            const auto preparation = in.operation.value() == "prepare_analysis";
            co_await resolve_handle(pinned, project, in.handle.value(), in.parent.value(), actor);
            const bool replace_pending = !in.version.value();
            auto view = in.version.value().value_or("");
            const std::string line{"main"};
            const auto head = co_await node_call(pinned, project, {.action = "head", .worldline = line, .revision = view}, actor, true);
            in.version = head.version;
            in.handle = std::nullopt;
            in.parent = std::nullopt;
            std::shared_ptr<language_query::dependency_execution> dependencies;
            if (preparation) {
                const auto parameters = in.analysis.value().value_or(language_query::preparation{});
                const auto effective = config::resolve(*settings, project);
                const auto configuration = language_query::analysis_name({.configuration = parameters.configuration.value()}, effective);
                const auto declared =
                    language_query::declared_dependencies(*settings, project, configuration, parameters.outputs.value_or(std::vector<std::string>{}));
                dependencies = std::make_shared<language_query::dependency_execution>(settings);
                dependencies->pins = co_await language_query::pin_dependencies(pinned, {project, line, head.version, ""}, declared, actor);
            }
            auto request = backlog::execution_request{project, line, revision_name(head.labels.get().revision_name, head.version), worlds::identity_key(actor)};
            auto job = [settings = std::move(settings), context, in = std::move(in), actor, project, dependencies = std::move(dependencies),
                        replace_pending](services& zero, mcp::notifier& progress) mutable -> coroutine::task<results> {
                services frozen{settings, zero.workers, zero.files, zero.core, zero.queue};
                context.project = project;
                co_return co_await perform(frozen, context, std::move(in), progress, actor, std::move(dependencies), replace_pending);
            };
            work = co_await s.job_queue().start_execution(s.core, std::move(request), std::move(job));
        }
        auto io = s.workers.io_context().get_scheduler(s.core);
        std::string last;
        while (!work->done() && std::chrono::steady_clock::now() < deadline) {
            if (auto progress = work->progress(); progress != last) {
                last = std::move(progress);
                note({.method = "notifications/progress", .params = json::object{{"message", last}}});
            }
            co_await execution::schedule_after(
                io, std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds{50}, deadline - std::chrono::steady_clock::now()));
        }
        if (work->done())
            co_return work->result();
        const auto& request = work->request;
        output waiting;
        waiting.snapshot = waiting.revision = request.version;
        waiting.worldline = request.worldline;
        waiting.status = "running";
        waiting.job = std::to_string(work->id);
        waiting.progress = work->progress();
        waiting.retry = json::object{{"job", work->id}, {"version", request.version}};
        // A project endpoint supplies the project itself and refuses one in the arguments.
        if (context.project.empty())
            (*waiting.retry)["project"] = request.project;
        co_return waiting;
    }
};

struct generation_result {
    templates::plan preview;
    std::optional<mutation> receipt{};
};
// Generated files are created in main in one observed batch; existing files are never overwritten.
auto generate_files(services& s, const std::string& project, templates::parameters parameters, const worlds::actor& actor, std::string operation_id,
                    bool preview) -> coroutine::task<generation_result> {
    generation_result out{templates::render(parameters)};
    if (preview)
        co_return out;
    if (operation_id.empty())
        throw tool_error(nodes::code::invalid_record, "generation names an operation_id");
    std::string input = content::hash_of(json::write(parameters)).str();
    auto apply_once = [&]() -> coroutine::task<mutation> {
        auto observed = co_await main_tree(s, project, actor);
        std::vector<change> changes;
        for (const auto& file : out.preview.files) {
            if (std::ranges::contains(observed.files, file.path, &nodes::file_view::path))
                throw tool_error(nodes::code::source_conflict, file.path + " already exists");
            changes.push_back({.kind = std::string{"create"}, .path = file.path, .text = file.text});
        }
        auto r = co_await main_apply(s, project, actor, observed, std::move(changes), operation_id, "generate " + parameters.template_id,
                                     json::write(record{input}));
        co_return mutation{r.version, r.receipt, operation_id, r.replayed};
    };
    out.receipt = co_await once<mutation>(s, project, actor, operation_id, input, std::move(apply_once),
                                          [&](const auto& done) { return mutation{done.first.version, done.first.receipt, operation_id, true}; });
    co_return out;
}
// Console generation publishes one observed batch. There is purposely no MCP
// `generate` tool: agents write files with the file tools, and the console's
// generation flow goes through this REST helper only.
auto generate_globally(services& s, const std::string& project, templates::parameters parameters, const worlds::actor& actor, std::string operation_id)
    -> coroutine::task<generation_result> {
    co_return co_await generate_files(s, project, std::move(parameters), actor, std::move(operation_id), false);
}

struct scope : tool<"scope",
                    "Reserve project scopes ahead of a large change. Name a scope by path#name, path:line, or the whole file path. "
                    "Writes under a handle hold their edited scopes while the contributions are active. "
                    "list shows handles and held scopes. close ends the handle's read tracking and releases its reservations. "
                    "forget drops recorded reads so the handle can observe the source again.",
                    &write_annotations> {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        json::described<"acquire, release, list, close or forget", json::literal<"acquire", "release", "list", "close", "forget">> action;
        json::described<"The view handle returned by an earlier call; acquire opens one when absent", std::optional<std::string>> handle{};
        json::described<"A sub-agent's first call: its parent's handle", std::optional<std::string>> parent{};
        json::described<"acquire/release: path#name, path:line or path; release without symbols releases all of the session's",
                        std::optional<std::vector<std::string>>>
            symbols{};
        json::described<"acquire: what the scopes are held for, shown to writes they refuse", std::optional<std::string>> note{};
        json::described<"close: handles to close; defaults to handle", std::optional<std::vector<std::string>>> handles{};
        json::described<"acquire: operation ID, so a retry opens the same session", std::optional<std::string>> operation_id{};
        json::described<"close: completed for normal delivery, or cancelled (the default)", std::optional<json::literal<"completed", "cancelled">>> reason{};
    };
    struct output {
        std::string version{};
        std::optional<std::string> handle{};
        std::vector<nodes::scope_lock> locks{};
        std::optional<std::vector<nodes::session_view>> handles{};
        std::optional<std::vector<nodes::scope_release>> releases{};
        std::optional<std::string> parent{};
        std::optional<std::vector<nodes::session_close>> closures{};
        std::optional<std::vector<nodes::session_view>> holding_handles{};
    };
    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        auto project = project_of(in), action = in.action.value().str();
        if (in.reason.value() && action != "close")
            throw tool_error("invalid_argument", "reason belongs to scope close");
        if (action == "close") {
            nodes::node_request request{
                .action = "session_close", .session = in.handle.value().value_or(""), .sessions = in.handles.value().value_or(std::vector<std::string>{})};
            if (request.session.empty() && request.sessions.empty())
                throw tool_error(nodes::code::invalid_record, "close names its handles");
            if (in.reason.value())
                request.end_reason = in.reason.value()->str();
            auto result = co_await node_call(s, project, std::move(request), actor);
            co_return output{.closures = std::move(result.coordination.get().closures)};
        }
        if (action == "forget") {
            auto session = in.handle.value().value_or("");
            if (session.empty())
                throw tool_error(nodes::code::invalid_record, "forget names its handle");
            auto result = co_await node_call(s, project, {.action = "session_forget", .session = session, .parent = in.parent.value().value_or("")}, actor);
            co_return output{.handle = std::move(result.coordination.get().session), .parent = std::move(result.coordination.get().parent)};
        }
        const bool acquiring = action == "acquire";
        auto symbols = in.symbols.value().value_or(std::vector<std::string>{});
        if (acquiring && symbols.empty())
            throw tool_error(nodes::code::invalid_record, "acquire names the scopes to hold");
        const auto render = [&action](nodes::node_reply result) {
            const auto& version = revision_name(result.labels.get().revision_name, result.version);
            auto& coordination = result.coordination.get();
            for (auto& lock : coordination.locks)
                lock.version = version;
            if (coordination.releases)
                for (auto& release : *coordination.releases)
                    if (release.lock)
                        release.lock->version = version;
            return output{.version = version,
                          .handle = coordination.session.empty() ? std::nullopt : std::optional{std::move(coordination.session)},
                          .locks = std::move(coordination.locks),
                          .handles = action == "list" ? std::optional{std::move(coordination.sessions)} : std::nullopt,
                          .releases = std::move(coordination.releases),
                          .parent = std::move(coordination.parent),
                          .holding_handles = action == "list" ? std::optional{std::move(coordination.holding_sessions)} : std::nullopt};
        };
        std::string operation, operation_input;
        if (acquiring) {
            operation = lines::operation_of(in.operation_id.value().value_or(""), in.handle.value().value_or(""));
            operation_input = content::hash_of(json::write(in)).str();
            if (auto receipt = co_await source_receipt(s, project, operation, operation_input, actor))
                co_return render(std::move(*receipt));
        }
        const auto handle = co_await resolve_handle(s, project, in.handle.value(), in.parent.value(), actor);
        auto result = co_await node_call(s, project,
                                         {.action = "scope_" + action,
                                          .session = handle,
                                          .parent = in.parent.value().value_or(""),
                                          .symbols = std::move(symbols),
                                          .note = in.note.value().value_or(""),
                                          .operation = operation,
                                          .caller_operation = in.operation_id.value().value_or(""),
                                          .operation_input = operation_input},
                                         actor, action == "list");
        co_return render(std::move(result));
    }
};

struct artifact : tool<"artifact",
                       "Retrieve a build/test/run export or execution log by its project and digest. "
                       "Use the export metadata returned by execution tools. Read bounded base64 chunks, "
                       "decode them in offset order into a local file, and preserve its executable flag. "
                       "Continue at next_offset until eof; no source synchronization is required.",
                       &read_only_annotations> {
    struct input {
        json::described<"Project that produced the artifact; supplied by execution context when absent", std::optional<std::string>> project{};
        json::described<"Digest from an export or step log, or an artifact name from a semantic query", std::string> digest;
        json::described<"Byte offset; defaults to zero", std::optional<std::uint64_t>> offset{};
        json::described<"Bytes to retrieve, 1 through 65536; defaults to 65536", std::optional<std::uint64_t>> length{};
    };
    struct output {
        std::string digest;
        std::uint64_t offset, total, next_offset;
        bool eof;
        std::string data_base64;
    };
    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        auto project = project_of(in);
        auto length = in.length.value().value_or(constants::mcp_artifact_bytes);
        if (!length || length > constants::mcp_artifact_bytes)
            throw tool_error("invalid_argument", "artifact length must be 1 through 65536 bytes");
        auto id = std::move(in.digest.value());
        if (!content::is_hash(id)) {
            const auto number = std::string_view{id}.starts_with("art") ? std::string_view{id}.substr(3) : std::string_view{};
            if (number.empty() || number.front() == '0' || !std::ranges::all_of(number, [](char c) { return c >= '0' && c <= '9'; }))
                throw tool_error("invalid_argument", "Use an artifact name such as art1 or its 64-digit hexadecimal digest.");
            auto digest =
                co_await s.files.with_semantic(s.core, [name = std::move(id)](semantic::store& store) { return store.resolve_identifier("art", name); });
            if (!digest)
                throw tool_error("not_found", "artifact export not found");
            id = std::move(*digest);
        }
        jobs::source_bytes bytes;
        try {
            bytes = co_await s.files.read_export(s.core, project, {std::move(id), in.offset.value().value_or(0), length});
        } catch (const delivery::export_not_found&) {
            throw tool_error("not_found", "artifact export not found");
        }
        const auto& part = bytes.parts.at(0);
        const auto next = part.offset + part.bytes.size();
        co_return output{part.digest.str(),  part.offset,
                         part.total,         next,
                         next == part.total, lines::base64({reinterpret_cast<const char*>(part.bytes.data()), part.bytes.size()})};
    }
};

auto source_read::run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
    co_return co_await source_operations::run(s, context,
                                              {.project = std::move(in.project.value()),
                                               .action = "source_read",
                                               .session = std::move(in.handle.value()),
                                               .parent = std::move(in.parent.value()),
                                               .version = std::move(in.version.value()),
                                               .known_digest = std::move(in.known_digest.value()),
                                               .path = std::move(in.path.value()),
                                               .start_line = in.start_line.value(),
                                               .end_line = in.end_line.value(),
                                               .open_session = in.open_handle.value().value_or(false)},
                                              note, actor);
}

auto source_edit::run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
    const auto single = in.path.value() || in.old_text.value() || in.new_text.value() || in.scope.value();
    if (in.changes.value()) {
        if (in.path.value())
            throw tool_error("invalid_argument", "top-level `path` is not allowed with `changes`");
        if (single || in.changes.value()->empty())
            throw tool_error(nodes::code::invalid_record, "choose a single replacement or a nonempty changes batch");
    } else {
        if (!in.path.value() || !in.old_text.value() || !in.new_text.value())
            throw tool_error(nodes::code::invalid_record, "a single replacement requires path, old_text and new_text");
        in.changes = std::vector<change>{{.kind = change_kind::make<"replace">(),
                                          .path = std::move(*in.path.value()),
                                          .old_text = std::move(in.old_text.value()),
                                          .new_text = std::move(in.new_text.value()),
                                          .scope = std::move(in.scope.value())}};
    }
    co_return co_await source_operations::run(s, context,
                                              {.project = std::move(in.project.value()),
                                               .action = "apply",
                                               .session = std::move(in.handle),
                                               .parent = std::move(in.parent),
                                               .observed = std::move(in.observed),
                                               .operation_id = std::move(in.operation_id),
                                               .intent = std::move(in.intent),
                                               .changes = std::move(in.changes.value())},
                                              note, actor);
}

// Sent to every client at initialization. The service does not tell agents apart, so a main agent that hands work to
// sub-agents passes them the second paragraph in their prompts.
inline constexpr std::string_view guidance =
    "Use source_read to list or read files, source_search to find text or regex matches, "
    "and symbol_inspect to locate symbols and read their types and bodies. "
    "Set open_handle: true on your first source_read or symbol_inspect to open a view handle. "
    "Pass its name to later calls so source_edit can use the exact source ranges you read. "
    "Reads, symbol queries, and execute select the current project state by default. Pass version to select a recorded revision. "
    "Use history to inspect or undo contributions and to recover write receipts. "
    "A handle holds the smallest edited scopes. A conflict tells you what to reread or who holds the scope. "
    "Use scope with action close when your work is done. Use scope with action acquire to reserve locations before coordinated edits. "
    "Use symbol_relations for references and calls, and symbol_check for diagnostics and impact. "
    "To narrow an overview, send its group's select arguments to the same tool. "
    "Use project_info to find build and run operations, and execute to run them on one revision.\n\n"
    "Give each sub-agent this instruction: \"Use Fughetta on <project>. Pass parent: <my handle> "
    "to your first source_read or symbol_inspect call. Use the handle you receive for later reads, edits, queries, and execution. Coordinate scope "
    "conflicts with me and close your handle when finished.\"";

using standard = toolbox<source_read, source_search, source_diff, source_edit, symbol_inspect, symbol_relations, symbol_check, project_info, history, scope,
                         operation_call, artifact>;
} // namespace tools
