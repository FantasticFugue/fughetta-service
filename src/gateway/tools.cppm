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
import mnemonic;
import keyring;

export import :analysis;
export import :surface;

export namespace tools {
struct project_info
    : tool<"project_info", "Read project settings, the effective configuration and the available build and run operations.", &read_only_annotations> {
    // An interim tool stays out of tools/list and stays callable until the surface tool that replaces it is connected.
    static constexpr bool listed = false;
    struct input {
        injected<supplied::project> project{};
    };
    struct config_view {
        std::string name;
        std::vector<std::string> adapters{};
        std::vector<std::string> operations{};
        bool enabled = true;
        bool is_default = false;
    };
    // A run configuration of one configuration, saved or found by a build of it.
    struct run_view {
        std::string name;
        std::string configuration;
        std::string target;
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
        output out{.settings = {config::revision_of(*snapshot, project), settings->second},
                   .effective = co_await detail::with_discovered(s, config::resolve(*snapshot, project))};
        const auto& e = out.effective;
        out.session_idle_seconds = e.limits.session_idle_seconds;
        for (auto& [name, c] : e.configs) {
            config_view v{.name = name, .enabled = c.enabled, .is_default = std::ranges::contains(e.default_configurations, name)};
            for (auto& [_, b] : c.build.builders)
                if (auto adapter = builds::adapter_of(b); !std::ranges::contains(v.adapters, adapter))
                    v.adapters.emplace_back(adapter);
            for (auto& [op, _] : c.build.operations)
                v.operations.push_back(op);
            for (auto& [run, r] : c.build.runs)
                out.run_configurations.push_back({run, name, r.target});
            out.configurations.push_back(std::move(v));
        }
        co_return out;
    }
};

struct operation_call : tool<"execute", "Run an operation on a fixed project revision with one or more configurations: send its files to an "
                                        "eligible worker for each configuration, execute the operation and the tasks it depends on, and "
                                        "return each configuration's steps, output and diagnostics, plus a test summary when the runner is "
                                        "one the service reads (CTest, Bazel, pytest). Executions read a fixed source revision. "
                                        "Use operation prepare_analysis to publish analysis for the selected revision. "
                                        "If the result is running, call execute again with its retry arguments to read the same job."> {
    // An interim tool stays out of tools/list and stays callable until the surface tool that replaces it is connected.
    static constexpr bool listed = false;
    static constexpr mcp::tool_annotations annotations{
        .readOnlyHint = false, .destructiveHint = true, .idempotentHint = false, .openWorldHint = true, .title = "Execute project code"};

    struct input {
        injected<supplied::project> project{};
        json::described<"What to run: an operation such as build or test, a task, an output, or a run configuration with its own parameters, "
                        "environment and limits",
                        std::optional<std::string>>
            operation{};
        json::described<"Build configurations to run; omit to select the defaults", std::optional<std::vector<std::string>>> configurations{};
        json::described<"Targets, if the operation accepts them; configured targets if absent", std::optional<std::vector<std::string>>> targets{};
        json::described<"Test filter, if the operation accepts one", std::optional<std::string>> filter{};
        json::described<"Test labels, if the operation accepts them", std::optional<std::string>> labels{};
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
        const auto& operation = in.operation.value();
        if (!operation)
            throw tool_error(nodes::code::invalid_record, "name an operation");
        if (operation == "prepare_analysis") {
            if (in.configurations.value() || in.targets.value() || in.filter.value() || in.labels.value() || in.fresh.value())
                throw tool_error("invalid_argument", "Pass preparation parameters in analysis, including analysis.configuration.");
            auto preparation = in.analysis.value().value_or(language_query::preparation{});
            language_query::input request{.project = project,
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
        const auto e = co_await detail::with_discovered(s, config::resolve(*s.snapshot(), project));
        std::vector<detail::planned_job> jobs;
        const auto& chosen = *operation;
        const bool observe_tests = chosen == "test" && !in.filter.value() && !in.labels.value() && !in.targets.value();
        for (const auto config : e.pick(in.configurations.value().value_or(std::vector<std::string>{}), chosen))
            jobs.push_back(detail::operation(
                config.get(),
                {.target = chosen,
                 .parameters = {.targets = in.targets.value().value_or(std::vector<std::string>{}), .filter = in.filter.value(), .labels = in.labels.value()}},
                observe_tests));
        const bool cacheable = chosen == "build";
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
            if (in.operation.value() || in.configurations.value() || in.targets.value() || in.filter.value() || in.labels.value() || in.fresh.value() ||
                in.analysis.value())
                throw tool_error("invalid_argument", "Use job to read the fixed execution result.");
            work = co_await s.job_queue().running_execution(s.core, *in.job.value(), project, actor);
            if (in.version.value() && *in.version.value() != work->request.version)
                throw tool_error("invalid_argument", "The execution job already fixes its revision.");
            if (in.cancel.value().value_or(false) && !work->done())
                co_await s.job_queue().cancel(s.core, work->id, actor);
        } else {
            if (!in.operation.value())
                throw tool_error("invalid_argument", "Name an operation.");
            auto settings = s.snapshot();
            services pinned{settings, s.workers, s.files, s.core, s.queue};
            const auto preparation = in.operation.value() == "prepare_analysis";
            const bool replace_pending = !in.version.value();
            auto view = in.version.value().value_or("");
            const std::string line{"main"};
            const auto head = co_await node_call(pinned, project, {.action = "head", .worldline = line, .revision = view}, actor, true);
            in.version = head.version;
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

struct artifact : tool<"artifact",
                       "Retrieve a build/test/run export or execution log by its project and digest. "
                       "Use the export metadata returned by execution tools. Read bounded base64 chunks, "
                       "decode them in offset order into a local file, and preserve its executable flag. "
                       "Continue at next_offset until eof; no source synchronization is required.",
                       &read_only_annotations> {
    // An interim tool stays out of tools/list and stays callable until the surface tool that replaces it is connected.
    static constexpr bool listed = false;
    struct input {
        injected<supplied::project> project{};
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

} // namespace tools

export namespace tools::surface {
struct start_run : tool<"run",
                        "Run an operation, task, task output or run configuration on the current source. Returns the conclusion, "
                        "diagnostics, failed tests, the log tail and outputs when it finishes within a short budget; otherwise the "
                        "job name to pass to wait_for.",
                        &execution_annotations> {
    using input = run_input;
    struct conclusion_view {
        // passed or failed.
        std::string status;
        double seconds = 0;
        // Answered from an earlier equal run instead of executing.
        bool cached = false;
    };
    struct diagnostic_view {
        std::string path;
        std::uint32_t line = 0, column = 0;
        std::string severity, message, task;
    };
    struct failure_view {
        std::string name, detail;
    };
    struct tests_view {
        std::uint32_t total = 0, failed = 0, skipped = 0;
        std::vector<failure_view> failures{};
    };
    struct output_view {
        std::string name, path, digest;
        std::uint64_t size = 0;
        bool executable = false;
    };
    struct output {
        std::string revision, target, job;
        std::optional<conclusion_view> conclusion{};
        std::optional<std::string> error{};
        std::vector<diagnostic_view> diagnostics{};
        std::optional<tests_view> tests{};
        std::string log{};
        std::vector<output_view> outputs{};
        // While the job runs: the stages it has finished and the one it is in.
        std::vector<std::string> stages{};
        std::optional<std::string> stage{};
    };

    static auto present(const output& out) -> std::string {
        auto text = std::format("{} {} ", out.revision, out.target);
        if (!out.conclusion) {
            text += std::format("running, job {}", out.job);
            for (const auto& stage : out.stages)
                text += "\ndone: " + stage;
            if (out.stage)
                text += "\nnow: " + *out.stage;
            return text + "\nCall wait_for with this job.";
        }
        const auto& c = *out.conclusion;
        if (c.status == "cancelled")
            return text + std::format("cancelled, job {}", out.job);
        text += std::format("{} in {:.1f}s{}, job {}", c.status, c.seconds, c.cached ? " from cache" : "", out.job);
        if (out.error)
            text += "\nerror: " + *out.error;
        for (const auto& d : out.diagnostics) {
            text += '\n';
            if (!d.path.empty())
                text += d.column ? std::format("{}:{}:{}: ", d.path, d.line, d.column) : d.line ? std::format("{}:{}: ", d.path, d.line) : d.path + ": ";
            text += std::format("{}: {}", d.severity, d.message);
            if (!d.task.empty() && d.task != out.target)
                text += " [" + d.task + "]";
        }
        if (out.tests) {
            text += std::format("\ntests: {} of {} failed", out.tests->failed, out.tests->total);
            if (out.tests->skipped)
                text += std::format(", {} skipped", out.tests->skipped);
            for (const auto& f : out.tests->failures) {
                text += "\n- " + f.name;
                if (f.detail.empty())
                    continue;
                text += ':';
                for (const auto line : f.detail | std::views::split('\n'))
                    text += "\n    " + std::string{std::string_view{line}};
            }
        }
        if (!out.log.empty())
            text += "\n```\n" + out.log + (out.log.ends_with('\n') ? "" : "\n") + "```";
        for (const auto& o : out.outputs)
            text += std::format("\noutput {}: {} ({} bytes{}, sha256 {})", o.name, o.path, o.size, o.executable ? ", executable" : "", o.digest);
        return text;
    }

    // The end of a step's output, cut at a line start.
    static auto tail(std::string_view log) -> std::string {
        if (log.size() <= constants::run_log_tail)
            return std::string{log};
        auto rest = log.substr(log.size() - constants::run_log_tail);
        if (const auto line = rest.find('\n'); line != std::string_view::npos)
            rest.remove_prefix(line + 1);
        return std::string{rest};
    }

    static auto concluded(output out, const results& done) -> output {
        if (done.results.empty())
            throw tool_error("failed", "The run produced no result.");
        const auto& r = done.results.front();
        if (r.error_code == "no_worker")
            throw tool_error("unmet_requires", r.error);
        out.conclusion = conclusion_view{.status = r.ok ? "passed" : "failed", .seconds = r.seconds, .cached = r.reuse == "cache"};
        if (!r.error.empty())
            out.error = r.error;
        for (const auto& d : r.diagnostics)
            out.diagnostics.push_back({d.file, d.line, d.column, d.severity, d.message, d.task});
        if (r.tests) {
            out.tests = tests_view{r.tests->total, r.tests->failed, r.tests->skipped};
            for (const auto& name : r.tests->failed_tests) {
                const auto detail = r.tests->failure_details.find(name);
                out.tests->failures.push_back({name, detail == r.tests->failure_details.end() ? "" : detail->second});
            }
        }
        // The log of the step that failed, or of the last step when all passed.
        const auto failed = std::ranges::find_if(r.steps, [](const step_result& step) { return step.exit_code != 0; });
        if (failed != r.steps.end())
            out.log = tail(failed->output);
        else if (!r.steps.empty())
            out.log = tail(r.steps.back().output);
        for (const auto& file : r.exports)
            out.outputs.push_back({file.name, file.path, file.digest.str(), file.size, file.executable});
        // Each step's full log and report files are outputs too.
        for (const auto& step : r.steps) {
            if (step.log && step.log->delivery_error.empty())
                out.outputs.push_back({"log/" + step.name, step.name + ".log", step.log->digest.str(), step.log->size});
            for (const auto& file : step.reports)
                if (file.delivery_error.empty())
                    out.outputs.push_back({file.name, file.path, file.digest.str(), file.size});
        }
        return out;
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto project = project_of(in);
        auto target = std::move(in.target.value());
        auto settings = s.snapshot();
        services pinned{settings, s.workers, s.files, s.core, s.queue};
        const auto effective = co_await detail::with_discovered(pinned, config::resolve(*settings, project));
        std::vector<std::string> names;
        if (in.configuration.value())
            names.push_back(*in.configuration.value());
        const auto& config = effective.pick(names, target).front().get();
        try {
            builds::resolve(config.build, target);
        } catch (const std::invalid_argument& error) {
            throw tool_error("unknown_target", std::format("{} in configuration {}", error.what(), config.name));
        }
        const bool plain = !in.targets.value() && !in.filter.value() && !in.labels.value() && !in.args.value();
        auto job = detail::operation(config,
                                     {.target = target,
                                      .parameters = {.targets = in.targets.value().value_or(std::vector<std::string>{}),
                                                     .args = in.args.value().value_or(std::vector<std::string>{}),
                                                     .filter = in.filter.value(),
                                                     .labels = in.labels.value()}},
                                     target == "test" && plain);
        for (auto& [key, value] : in.env.value().value_or(builds::environment{}))
            job.config.env.insert_or_assign(key, value);
        const std::string line{"main"};
        const auto head = co_await node_call(pinned, project, {.action = "head", .worldline = line}, actor, true);
        // The cache answers only builds until adapters declare which tasks may be cached.
        const bool cacheable = target == "build";
        auto perform = [settings, context, project, actor, target, cacheable, line, version = head.version,
                        job = std::move(job)](services& zero, mcp::notifier& progress) mutable -> coroutine::task<results> {
            services frozen{settings, zero.workers, zero.files, zero.core, zero.queue};
            context.project = project;
            std::vector<detail::planned_job> jobs;
            jobs.push_back(std::move(job));
            co_return co_await execute_all(frozen, context, project, target, cacheable, false, std::move(jobs), progress, line, version, actor, false);
        };
        output out{.revision = revision_name(head.labels.get().revision_name, head.version), .target = target, .job = {}};
        if (!context.bounded_execution || !s.queue) {
            auto done = co_await perform(s, note);
            co_return concluded(std::move(out), done);
        }
        auto work = co_await s.job_queue().start_execution(
            s.core, backlog::execution_request{project, line, out.revision, worlds::identity_key(actor), in.handle.value(), target}, std::move(perform));
        co_await follow(s, *work, std::chrono::steady_clock::now() + constants::run_budget, note);
        co_return observed(*work);
    }

    // Waits until the job finishes or the deadline passes, passing its progress on.
    static auto follow(services& s, const backlog::execution_ticket& work, std::chrono::steady_clock::time_point deadline, mcp::notifier& note)
        -> coroutine::task<> {
        auto io = s.workers.io_context().get_scheduler(s.core);
        std::string last;
        while (!work.done() && std::chrono::steady_clock::now() < deadline) {
            if (auto progress = work.progress(); progress != last) {
                last = std::move(progress);
                note({.method = "notifications/progress", .params = json::object{{"message", last}}});
            }
            co_await execution::schedule_after(
                io, std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds{50}, deadline - std::chrono::steady_clock::now()));
        }
    }

    // A job as run reports it: its result once finished, else the stages it has passed.
    static auto observed(const backlog::execution_ticket& work) -> output {
        output out{.revision = work.request.version, .target = work.request.target, .job = mnemonic::numbered(work.id)};
        if (!work.done()) {
            out.stages = work.stages();
            out.stage = work.progress();
            return out;
        }
        // result() throws a cancelled job's error before `out` is handed on.
        try {
            const auto& done = work.result();
            return concluded(std::move(out), done);
        } catch (const tool_error& e) {
            if (e.code != "cancelled")
                throw;
        }
        out.conclusion = conclusion_view{.status = "cancelled"};
        return out;
    }

    // The job a name from run stands for, when this caller started it in the project.
    static auto named(services& s, const std::string& project, const std::string& name, const worlds::actor& actor)
        -> coroutine::task<std::shared_ptr<backlog::execution_ticket>> {
        const auto id = mnemonic::number_of(name);
        if (id && s.queue)
            try {
                co_return co_await s.job_queue().running_execution(s.core, *id, project, actor);
            } catch (const tool_error& e) {
                if (e.code != "not_found")
                    throw;
            }
        throw tool_error("unknown_job", std::format("No job {} in this project; run returns job names.", name));
    }
};

struct wait_for : tool<"wait_for",
                       "Wait until a job finishes or a locked scope is released. Returns the finished job's result, or the "
                       "scope's current content. Returns waiting when the service timeout passes first.",
                       &read_only_annotations> {
    using input = wait_input;
    struct output {
        enum class state_kind : std::uint8_t { not_locked, released, finished, waiting };
        // The revision the state was seen at.
        std::string revision;
        state_kind state = state_kind::not_locked;
        std::vector<locks::holder> locks{};
        std::optional<read::output> content{};
        // A job's result as a finished run returns it, or its stages while it still runs.
        std::optional<start_run::output> job{};
    };

    static auto present(const output& out) -> std::string {
        if (out.job)
            return start_run::present(*out.job);
        if (out.state == output::state_kind::waiting)
            return std::format("{} waiting\n{}", out.revision, locks::describe(out.locks));
        return std::format("{} {}\n", out.revision, json::enum_spelling(out.state)) + (out.content ? read::present(*out.content) : std::string{});
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        if (in.job.value() && in.path.value())
            throw tool_error("invalid_argument", "name a job or a path, not both");
        if (!in.job.value() && !in.path.value())
            throw tool_error("invalid_argument", "name the job or the locked path to wait for");
        const auto& project = in.project.value();
        const auto& handle = in.handle.value();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{config::resolve(*s.snapshot(), project).limits.wait_seconds};
        if (in.job.value()) {
            const auto work = co_await start_run::named(s, project, *in.job.value(), actor);
            co_await start_run::follow(s, *work, deadline, note);
            auto job = start_run::observed(*work);
            const auto state = job.conclusion ? output::state_kind::finished : output::state_kind::waiting;
            co_return output{.revision = job.revision, .state = state, .job = std::move(job)};
        }
        const auto where = locations::parse(*in.path.value());
        auto io = s.workers.io_context().get_scheduler(s.core);
        output out;
        std::optional<semantic::place> seen;
        for (;;) {
            auto [revision, held] = co_await locks::on<locks::whose::others>(s, project, handle, where, actor, seen);
            out.revision = std::move(revision);
            if (held.empty())
                break;
            out.state = output::state_kind::released;
            if (std::chrono::steady_clock::now() >= deadline) {
                out.state = output::state_kind::waiting;
                out.locks = std::move(held);
                co_return out;
            }
            co_await execution::schedule_after(
                io, std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds{200}, deadline - std::chrono::steady_clock::now()));
        }
        // A released path entry may still have no file behind it; then the release is the whole answer.
        std::optional<tool_error> absent;
        try {
            out.content = co_await read::run(s, context, {.project = project, .handle = handle, .path = *in.path.value()}, note, actor);
            out.revision = out.content->revision;
        } catch (const tool_error& e) {
            absent = e;
        }
        if (absent && (absent->code != "not_found" || out.state != output::state_kind::released))
            throw *absent;
        co_return out;
    }
};

struct query : tool<"query",
                    "Read without waiting: a job's state, result and outputs; one output's content; the lock on a scope; "
                    "or, with no arguments, this handle's jobs and locks.",
                    &read_only_annotations> {
    using input = query_input;
    struct output {
        std::string revision;
        std::optional<std::string> path{};
        std::vector<locks::holder> locks{};
        // The job named, or with no arguments the jobs this handle has running.
        std::optional<start_run::output> job{};
        std::vector<start_run::output> jobs{};
        // The output named with the job: its text, or a link to download it.
        struct fetched_view {
            std::string name, digest;
            std::uint64_t size = 0;
            std::optional<std::string> text{};
            std::optional<std::string> url{};
            std::optional<std::string> expires{};
        };
        std::optional<fetched_view> fetched{};
    };

    static auto present(const output& out) -> std::string {
        if (out.fetched) {
            const auto& f = *out.fetched;
            auto text =
                std::format("{} job {} output {} ({} bytes, sha256 {})", out.revision, out.job ? out.job->job : std::string{}, f.name, f.size, f.digest);
            if (f.text)
                return text + "\n```\n" + *f.text + (f.text->ends_with('\n') || f.text->empty() ? "" : "\n") + "```";
            return text + std::format("\ndownload: {}\nThe link expires at {}.", *f.url, *f.expires);
        }
        if (out.job)
            return start_run::present(*out.job);
        auto text = std::format("{} {}\n", out.revision, out.path.value_or("this handle"));
        for (const auto& job : out.jobs)
            text += std::format("job {} runs {}{}\n", job.job, job.target, job.stage ? ", now: " + *job.stage : std::string{});
        if (out.locks.empty())
            return text + (out.path ? "not locked\n" : "holds no locks\n");
        return text + locks::describe(out.locks);
    }

    // Text that reads as UTF-8 without control bytes other than whitespace is returned inline.
    static auto readable(std::string_view bytes) -> bool {
        if (bytes.find('\0') != std::string_view::npos)
            return false;
        for (std::size_t i = 0; i < bytes.size();) {
            const auto c = static_cast<unsigned char>(bytes[i]);
            const std::size_t length = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 0;
            if (!length || i + length > bytes.size())
                return false;
            if (length == 1 && c < 0x20 && c != '\n' && c != '\r' && c != '\t')
                return false;
            for (std::size_t k = 1; k < length; ++k)
                if ((static_cast<unsigned char>(bytes[i + k]) >> 6) != 0x2)
                    return false;
            i += length;
        }
        return true;
    }

    static auto fetch(services& s, const mcp::call_context& context, const std::string& project, const start_run::output& job, const std::string& name)
        -> coroutine::task<output::fetched_view> {
        const auto found = std::ranges::find(job.outputs, name, &start_run::output_view::name);
        if (found == job.outputs.end()) {
            std::string names;
            for (const auto& o : job.outputs)
                names += (names.empty() ? "" : ", ") + o.name;
            throw tool_error("unknown_output", names.empty() ? std::format("job {} has no outputs", job.job)
                                                             : std::format("job {} has no output '{}'; its outputs are {}", job.job, name, names));
        }
        output::fetched_view out{.name = found->name, .digest = found->digest, .size = found->size};
        if (found->size <= constants::output_inline_bytes) {
            std::string bytes;
            if (found->size) {
                jobs::source_bytes read;
                try {
                    read = co_await s.files.read_export(s.core, project, {found->digest, 0, found->size});
                } catch (const delivery::export_not_found&) {
                    throw tool_error("unknown_output", std::format("output '{}' of job {} is no longer stored; run the target again", name, job.job));
                }
                const auto& part = read.parts.at(0);
                bytes.assign(reinterpret_cast<const char*>(part.bytes.data()), part.bytes.size());
            }
            if (readable(bytes)) {
                out.text = std::move(bytes);
                co_return out;
            }
        }
        if (context.address.empty())
            throw tool_error("unavailable", "this connection has no address to build a download link on");
        const auto expires = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now() + constants::download_lifetime);
        const auto seconds = expires.time_since_epoch().count();
        out.url = std::format("{}/downloads/{}/{}?expires={}&signature={}", context.address, project, found->digest, seconds,
                              keyring::link_signature(project, found->digest, seconds));
        out.expires = std::format("{:%FT%TZ}", expires);
        co_return out;
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        if (in.job.value() && in.path.value())
            throw tool_error("invalid_argument", "name a job or a path, not both");
        if (in.output.value() && !in.job.value())
            throw tool_error("invalid_argument", "output names an output of a job; name the job too");
        const auto& project = in.project.value();
        const auto& handle = in.handle.value();
        if (in.job.value()) {
            const auto work = co_await start_run::named(s, project, *in.job.value(), actor);
            auto job = start_run::observed(*work);
            if (in.output.value()) {
                if (!job.conclusion)
                    throw tool_error("unknown_output", std::format("job {} is still running and has no outputs yet; wait_for it first", job.job));
                auto fetched = co_await fetch(s, context, project, job, *in.output.value());
                co_return output{.revision = job.revision, .job = std::move(job), .fetched = std::move(fetched)};
            }
            co_return output{.revision = job.revision, .job = std::move(job)};
        }
        if (in.path.value()) {
            std::optional<semantic::place> seen;
            auto [revision, held] = co_await locks::on<locks::whose::everyone>(s, project, handle, locations::parse(*in.path.value()), actor, seen);
            co_return output{.revision = std::move(revision), .path = *in.path.value(), .locks = std::move(held)};
        }
        auto reply = co_await node_call(s, project, {.action = "scope_list", .session = handle}, actor, true);
        auto& held = reply.coordination.get().locks;
        std::erase_if(held, [&](const nodes::scope_lock& lock) { return lock.session != handle; });
        output out{.revision = revision_name(reply.labels.get().revision_name, reply.version), .locks = locks::holders(std::move(held))};
        if (s.queue)
            for (const auto& work : co_await s.job_queue().executions_of(s.core, project, handle))
                out.jobs.push_back(start_run::observed(*work));
        co_return out;
    }
};

struct cancel : tool<"cancel", "Cancel a job. Returns its state afterwards.", &write_annotations> {
    using input = cancel_input;
    using output = start_run::output;

    static auto present(const output& out) -> std::string { return start_run::present(out); }

    static auto run(services& s, mcp::call_context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto& project = in.project.value();
        const auto work = co_await start_run::named(s, project, in.job.value(), actor);
        if (!work->done()) {
            // A job that finishes meanwhile is no longer queued; its result is the answer.
            try {
                co_await s.job_queue().cancel(s.core, work->id, actor);
            } catch (const config::not_found&) {
            }
            co_await start_run::follow(s, *work, std::chrono::steady_clock::now() + constants::cancel_wait, note);
        }
        co_return start_run::observed(*work);
    }
};

} // namespace tools::surface

export namespace tools {
// Sent to every client at initialization.
inline constexpr std::string_view guidance =
    "Use read, grep and symbol to find code, and edit, write, move and remove to change it. "
    "A write holds the smallest syntax scope it lands in until your agent ends. "
    "stale_scope means the scope changed after you read it: read it again and retry. "
    "scope_conflict names the agent holding the scope: change something else or wait_for it. "
    "usages and impact answer who depends on a symbol. "
    "Use configurations to list build and test targets, and run to start one; wait_for and query follow a running job. "
    "diff, undo and redo look at and reverse your own contributions.";

// The twenty tools of the surface, then the interim tools that answer until each surface tool is connected.
using standard = toolbox<surface::read, surface::grep, surface::edit, surface::write, surface::move, surface::remove, surface::start_run, surface::wait_for,
                         surface::query, surface::cancel, surface::configurations, surface::symbol, surface::usages, surface::impact, surface::diff,
                         surface::undo, surface::redo, surface::history, surface::fork, surface::configure, source_diff, symbol_inspect, symbol_relations,
                         symbol_check, project_info, contributions, operation_call, artifact>;
} // namespace tools
