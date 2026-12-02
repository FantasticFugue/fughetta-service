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

// What a name of a build configuration defines.
enum class definition_kind : std::uint8_t { builder, task, operation, output, run };

namespace configured {
inline auto input_text(const pipeline::input& in) -> std::string {
    if (const auto* local = std::get_if<builds::reference>(&in))
        return local->task + '.' + local->output;
    const auto& other = std::get<builds::project_reference>(in);
    return std::format("{}/{}.{}", other.project, other.configuration, other.output);
}
inline auto inputs_text(const json::some<pipeline::input>& inputs) -> std::string {
    std::vector<std::string> parts;
    for (const auto& in : inputs)
        parts.push_back(input_text(in));
    return files::join(parts);
}
inline auto fields_of(const json::value& schema) -> std::vector<std::string> {
    std::vector<std::string> out;
    if (const auto object = schema.to_object())
        if (const auto properties = object->get("properties"))
            if (const auto names = properties->to_object())
                for (const auto& [name, _] : *names)
                    out.push_back(name);
    return out;
}
inline auto builder_name(const pipeline::builder& b) -> std::string {
    return std::visit([](const auto& chosen) { return std::string{chosen.visit([](const auto& w) { return std::remove_cvref_t<decltype(w)>::name; })}; }, b);
}
inline auto provider_description(std::string_view provider) -> std::optional<language::description> {
    for (auto& description : language::providers::describe())
        if (description.id == provider)
            return std::move(description);
    return std::nullopt;
}
// The fields a builder of `adapter`, or of `provider`, accepts; empty for a name no build system or provider has.
template <class Tagged> auto builder_fields(std::string_view name) -> std::vector<std::string> {
    std::vector<std::string> out;
    [&]<class... W>(std::type_identity<std::tuple<W...>>) {
        (void)((name == W::name && (out = fields_of(json::schema<W, json::defaults, json::strict>()), true)) || ...);
    }(std::type_identity<typename Tagged::alternatives>{});
    return out;
}
inline auto spec_of(const pipeline::configuration& c, const pipeline::task& t) -> std::optional<builds::operation_spec> {
    const auto builder = c.builders.find(t.builder);
    if (builder == c.builders.end())
        return std::nullopt;
    const auto* build = std::get_if<builds::builder>(&builder->second);
    if (!build)
        return std::nullopt;
    try {
        auto operations = builds::operations_of(*build);
        if (auto found = operations.find(t.operation); found != operations.end())
            return std::move(found->second);
    } catch (const std::invalid_argument&) {
    }
    return std::nullopt;
}
inline auto kind_text(definition_kind kind) -> std::string_view {
    constexpr std::array names{"builder", "task", "operation", "output", "run configuration"};
    return names[std::to_underlying(kind)];
}
} // namespace configured

struct configurations : tool<"configurations",
                             "List build configurations and their operations and run configurations; with configuration, its builders, tasks, "
                             "operations and outputs; with target, its definition, inputs, outputs, parameters and the fields its builder accepts.",
                             &read_only_annotations> {
    using input = configurations_input;
    struct summary {
        std::string name;
        bool is_default = false, enabled = true;
        std::vector<std::string> operations{}, runs{};
    };
    struct builder_entry {
        std::string name, uses;
        bool analyzes = false;
    };
    struct task_entry {
        std::string name, builder;
        std::optional<std::string> operation{};
        std::vector<std::string> after{};
        std::map<std::string, std::string, std::less<>> inputs{};
    };
    struct operation_entry {
        std::string name;
        std::vector<std::string> tasks{};
    };
    struct output_entry {
        std::string name, from;
    };
    struct run_entry {
        std::string name, target;
        bool discovered = false;
    };
    struct graph {
        std::string name;
        bool is_default = false, enabled = true;
        std::vector<builder_entry> builders{};
        std::vector<task_entry> tasks{};
        std::vector<operation_entry> operations{};
        std::vector<output_entry> outputs{};
        std::vector<run_entry> runs{};
    };
    struct port {
        std::string name, type;
        std::optional<std::string> path{}, from{};
    };
    struct offer {
        std::string name;
        std::vector<std::string> parameters{};
        std::vector<port> inputs{}, outputs{};
    };
    struct target_entry {
        std::string configuration, name;
        definition_kind kind = definition_kind::task;
        json::value definition{};
        std::vector<port> inputs{}, outputs{};
        std::vector<std::string> parameters{};
        std::vector<std::string> required_tools{};
        // A builder's operations and the schema of its options.
        std::vector<offer> operations{};
        std::optional<json::value> options{};
    };
    struct output {
        std::vector<summary> configurations{};
        std::optional<graph> configuration{};
        std::optional<target_entry> target{};
    };
    using discovered_runs = std::map<std::string, builds::run, std::less<>>;

    static auto offer_of(std::string name, const builds::operation_spec& spec) -> offer {
        offer out{.name = std::move(name), .parameters = {spec.parameters.begin(), spec.parameters.end()}};
        for (const auto& [port, type] : spec.inputs)
            out.inputs.push_back({.name = port, .type = type});
        for (const auto& [port, artifact] : spec.outputs)
            out.outputs.push_back({.name = port, .type = artifact.type, .path = artifact.path});
        return out;
    }

    // What `name` defines in configuration `configuration`, if anything.
    static auto describe(const pipeline::configuration& c, const std::string& configuration, const std::string& name, const discovered_runs& discovered = {})
        -> std::optional<target_entry> {
        target_entry out{.configuration = configuration, .name = name};
        if (const auto builder = c.builders.find(name); builder != c.builders.end()) {
            out.kind = definition_kind::builder;
            out.definition = json::to_value(builder->second);
            if (const auto* build = std::get_if<builds::builder>(&builder->second)) {
                out.options = builds::schemas().at(std::string{builds::adapter_of(*build)});
                try {
                    for (const auto& [operation, spec] : builds::operations_of(*build))
                        out.operations.push_back(offer_of(operation, spec));
                } catch (const std::invalid_argument&) {
                }
            } else if (auto description = configured::provider_description(configured::builder_name(builder->second))) {
                out.options = std::move(description->configuration_schema);
                for (const auto& p : description->ports)
                    (p.direction == language::port_direction::output ? out.outputs : out.inputs).push_back({.name = p.name, .type = p.type});
            }
            return out;
        }
        if (const auto task = c.tasks.find(name); task != c.tasks.end()) {
            out.kind = definition_kind::task;
            out.definition = json::to_value(task->second);
            auto from = [&](const std::string& port) -> std::optional<std::string> {
                if (const auto connected = task->second.inputs.find(port); connected != task->second.inputs.end())
                    return configured::inputs_text(connected->second);
                return std::nullopt;
            };
            if (const auto spec = configured::spec_of(c, task->second)) {
                auto offered = offer_of(name, *spec);
                out.parameters = std::move(offered.parameters);
                out.outputs = std::move(offered.outputs);
                out.inputs = std::move(offered.inputs);
                out.required_tools = spec->needs.tools;
            } else if (const auto builder = c.builders.find(task->second.builder); builder != c.builders.end()) {
                if (auto description = configured::provider_description(configured::builder_name(builder->second)))
                    for (const auto& p : description->ports)
                        (p.direction == language::port_direction::output ? out.outputs : out.inputs).push_back({.name = p.name, .type = p.type});
            }
            for (auto& p : out.inputs)
                p.from = from(p.name);
            for (const auto& [port, _] : task->second.inputs)
                if (!std::ranges::contains(out.inputs, port, &port::name))
                    out.inputs.push_back({.name = port, .type = "", .from = from(port)});
            return out;
        }
        if (const auto operation = c.operations.find(name); operation != c.operations.end()) {
            out.kind = definition_kind::operation;
            out.definition = json::to_value(operation->second);
            for (const auto& task : operation->second.tasks)
                if (const auto found = c.tasks.find(task); found != c.tasks.end())
                    if (const auto spec = configured::spec_of(c, found->second)) {
                        for (const auto& parameter : spec->parameters)
                            if (!std::ranges::contains(out.parameters, parameter))
                                out.parameters.push_back(parameter);
                        for (const auto& [port, artifact] : spec->outputs)
                            out.outputs.push_back({.name = task + '.' + port, .type = artifact.type, .path = artifact.path});
                    }
            return out;
        }
        if (const auto named = c.outputs.find(name); named != c.outputs.end()) {
            out.kind = definition_kind::output;
            out.definition = json::to_value(named->second);
            for (const auto& reference : named->second) {
                port produced{.name = reference.task + '.' + reference.output, .type = ""};
                if (const auto task = c.tasks.find(reference.task); task != c.tasks.end())
                    if (const auto spec = configured::spec_of(c, task->second))
                        if (const auto artifact = spec->outputs.find(reference.output); artifact != spec->outputs.end()) {
                            produced.type = artifact->second.type;
                            produced.path = artifact->second.path;
                        }
                out.outputs.push_back(std::move(produced));
            }
            return out;
        }
        const auto run = c.runs.find(name);
        const auto found = discovered.find(name);
        if (run == c.runs.end() && found == discovered.end())
            return std::nullopt;
        const auto& chosen = run != c.runs.end() ? run->second : found->second;
        out.kind = definition_kind::run;
        out.definition = json::to_value(chosen);
        if (auto target = describe(c, configuration, chosen.target); target && target->kind != definition_kind::run) {
            out.parameters = std::move(target->parameters);
            out.outputs = std::move(target->outputs);
        }
        return out;
    }

    static auto graph_of(const pipeline::configuration& c, std::string name, bool is_default, const discovered_runs& discovered) -> graph {
        graph out{.name = std::move(name), .is_default = is_default, .enabled = c.enabled};
        for (const auto& [id, b] : c.builders)
            out.builders.push_back({.name = id, .uses = configured::builder_name(b), .analyzes = std::holds_alternative<language::provider>(b)});
        for (const auto& [id, t] : c.tasks) {
            task_entry entry{.name = id, .builder = t.builder, .operation = t.operation.empty() ? std::nullopt : std::optional{t.operation}, .after = t.after};
            for (const auto& [port, inputs] : t.inputs)
                entry.inputs.emplace(port, configured::inputs_text(inputs));
            out.tasks.push_back(std::move(entry));
        }
        for (const auto& [id, o] : c.operations)
            out.operations.push_back({.name = id, .tasks = o.tasks});
        for (const auto& [id, references] : c.outputs) {
            std::vector<std::string> parts;
            for (const auto& r : references)
                parts.push_back(r.task + '.' + r.output);
            out.outputs.push_back({.name = id, .from = files::join(parts)});
        }
        for (const auto& [id, r] : c.runs)
            out.runs.push_back({.name = id, .target = r.target});
        for (const auto& [id, r] : discovered)
            if (!c.runs.contains(id))
                out.runs.push_back({.name = id, .target = r.target, .discovered = true});
        return out;
    }

    static auto present_target(const target_entry& t) -> std::string {
        auto ports = [](const std::vector<port>& list) {
            std::vector<std::string> parts;
            for (const auto& p : list) {
                auto text = p.name;
                if (!p.type.empty())
                    text += ": " + p.type;
                if (p.path)
                    text += " at " + *p.path;
                if (p.from)
                    text += " <- " + *p.from;
                parts.push_back(std::move(text));
            }
            return files::join(parts);
        };
        auto text = std::format("{} {} in {}\n{}\n", configured::kind_text(t.kind), t.name, t.configuration, json::write(t.definition));
        if (!t.inputs.empty())
            text += "inputs: " + ports(t.inputs) + '\n';
        if (!t.outputs.empty())
            text += "outputs: " + ports(t.outputs) + '\n';
        if (!t.parameters.empty())
            text += "parameters: " + files::join(t.parameters) + '\n';
        if (!t.required_tools.empty())
            text += "requires tools: " + files::join(t.required_tools) + '\n';
        for (const auto& o : t.operations) {
            text += "operation " + o.name;
            if (!o.parameters.empty())
                text += " (" + files::join(o.parameters) + ')';
            if (!o.inputs.empty())
                text += "; inputs " + ports(o.inputs);
            if (!o.outputs.empty())
                text += "; outputs " + ports(o.outputs);
            text += '\n';
        }
        if (t.options)
            text += "options: " + json::write(*t.options) + '\n';
        return text;
    }

    static auto present(const output& out) -> std::string {
        if (out.target)
            return present_target(*out.target);
        std::string text;
        if (const auto& g = out.configuration) {
            text = g->name + (g->is_default ? " (default)" : "") + (g->enabled ? "" : " (disabled)") + '\n';
            for (const auto& b : g->builders)
                text += std::format("builder {}: {}{}\n", b.name, b.uses, b.analyzes ? " (analysis)" : "");
            for (const auto& t : g->tasks) {
                text += std::format("task {}: {}{}", t.name, t.builder, t.operation ? '.' + *t.operation : std::string{});
                for (const auto& [port, from] : t.inputs)
                    text += std::format("; {} <- {}", port, from);
                if (!t.after.empty())
                    text += "; after " + files::join(t.after);
                text += '\n';
            }
            for (const auto& o : g->operations)
                text += std::format("operation {}: {}\n", o.name, files::join(o.tasks));
            for (const auto& o : g->outputs)
                text += std::format("output {}: {}\n", o.name, o.from);
            for (const auto& r : g->runs)
                text += std::format("run {}: {}{}\n", r.name, r.target, r.discovered ? " (found by a build)" : "");
            return text;
        }
        if (out.configurations.empty())
            return "No build configurations. Define one with configure.\n";
        for (const auto& c : out.configurations) {
            text += c.name + (c.is_default ? " (default)" : "") + (c.enabled ? "" : " (disabled)");
            text += ": operations " + (c.operations.empty() ? std::string{"none"} : files::join(c.operations));
            if (!c.runs.empty())
                text += "; runs " + files::join(c.runs);
            text += '\n';
        }
        return text;
    }

    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        const auto project = project_of(in);
        const auto snapshot = s.snapshot();
        const auto saved = config::expanded(*snapshot, project);
        const auto effective = co_await detail::with_discovered(s, config::resolve(*snapshot, project));
        auto discovered = [&](const std::string& name) -> discovered_runs {
            const auto found = effective.configs.find(name);
            return found == effective.configs.end() ? discovered_runs{} : found->second.build.runs;
        };
        const auto is_default = [&](const std::string& name) { return std::ranges::contains(effective.default_configurations, name); };
        output out;
        const auto& target = in.target.value();
        auto named = in.configuration.value();
        if (!named && target) {
            const auto defines = [&](const std::string& name) {
                const auto c = saved.configurations.find(name);
                return c != saved.configurations.end() && describe(c->second, name, *target, discovered(name)).has_value();
            };
            for (const auto& name : effective.default_configurations)
                if (!named && defines(name))
                    named = name;
            for (const auto& [name, _] : saved.configurations)
                if (!named && defines(name))
                    named = name;
            if (!named)
                throw tool_error("unknown_target", std::format("No configuration defines {}. Configured: {}.", *target,
                                                               config::effective::configured_names(saved.configurations)));
        }
        if (!named) {
            for (const auto& [name, c] : saved.configurations) {
                summary entry{.name = name, .is_default = is_default(name), .enabled = c.enabled};
                for (const auto& [operation, _] : c.operations)
                    entry.operations.push_back(operation);
                for (const auto& [run, _] : discovered(name))
                    entry.runs.push_back(run);
                out.configurations.push_back(std::move(entry));
            }
            co_return out;
        }
        const auto c = saved.configurations.find(*named);
        if (c == saved.configurations.end())
            throw tool_error("unknown_configuration",
                             std::format("No build configuration {}. Configured: {}.", *named, config::effective::configured_names(saved.configurations)));
        if (!target) {
            out.configuration = graph_of(c->second, *named, is_default(*named), discovered(*named));
            co_return out;
        }
        out.target = describe(c->second, *named, *target, discovered(*named));
        if (!out.target) {
            const auto g = graph_of(c->second, *named, false, discovered(*named));
            std::vector<std::string> names;
            for (const auto& b : g.builders)
                names.push_back(b.name);
            for (const auto& t : g.tasks)
                names.push_back(t.name);
            for (const auto& o : g.operations)
                names.push_back(o.name);
            for (const auto& o : g.outputs)
                names.push_back(o.name);
            for (const auto& r : g.runs)
                names.push_back(r.name);
            throw tool_error("unknown_target", std::format("{} defines no {}. Defined: {}.", *named, *target, names.empty() ? "nothing" : files::join(names)));
        }
        co_return out;
    }
};

struct configure : tool<"configure",
                        "Define a task, operation, builder, output or run configuration in a build configuration, creating the configuration "
                        "when needed. Omit value to delete the target.",
                        &write_annotations> {
    static constexpr bool main_agent_only = true;
    using input = configure_input;
    struct output {
        std::uint64_t revision = 0;
        std::string configuration, target;
        definition_kind kind = definition_kind::task;
        bool deleted = false, created_configuration = false;
        std::optional<configurations::target_entry> definition{};
    };

    static auto present(const output& out) -> std::string {
        auto text = std::format("{} {} {} in {}{} (settings revision {})\n", out.deleted ? "Deleted" : "Defined", configured::kind_text(out.kind), out.target,
                                out.configuration, out.created_configuration ? ", a new configuration" : "", out.revision);
        if (out.definition)
            text += configurations::present_target(*out.definition);
        return text;
    }

    static auto kind_of(const pipeline::configuration& c, const std::string& target, const std::optional<json::value>& value) -> definition_kind {
        if (c.builders.contains(target))
            return definition_kind::builder;
        if (c.tasks.contains(target))
            return definition_kind::task;
        if (c.operations.contains(target))
            return definition_kind::operation;
        if (c.outputs.contains(target))
            return definition_kind::output;
        if (c.runs.contains(target))
            return definition_kind::run;
        if (!value)
            throw tool_error("unknown_target", std::format("Nothing named {} is defined.", target));
        const auto object = value->to_object();
        if (!object)
            throw tool_error("invalid", "value is a JSON object: a builder names adapter or provider, a task builder, an operation tasks, an output "
                                        "task and output, a run configuration target.");
        const auto has = [&](std::string_view field) { return object->find(field) != object->end(); };
        if (has("adapter") || has("provider"))
            return definition_kind::builder;
        if (has("builder"))
            return definition_kind::task;
        if (has("tasks"))
            return definition_kind::operation;
        if (has("target"))
            return definition_kind::run;
        if (has("task") && has("output"))
            return definition_kind::output;
        throw tool_error("invalid", std::format("{} is new and its value names none of: adapter or provider (a builder), builder (a task), tasks (an "
                                                "operation), task and output (an output), target (a run configuration).",
                                                target));
    }

    template <class T> static auto decode(const json::value& value, definition_kind kind, const std::string& target, std::vector<std::string> accepted) -> T {
        auto decoded = json::from_value<T, json::defaults, json::strict>(value);
        if (!decoded)
            throw tool_error(
                "invalid", std::format("{} {}: {}. Accepted fields: {}.", configured::kind_text(kind), target, decoded.error().what(), files::join(accepted)));
        return std::move(*decoded);
    }

    static auto builder_of(const json::value& value, const std::string& target) -> pipeline::builder {
        const auto object = value.to_object().value_or(json::object{});
        const auto named = [&](std::string_view field) -> std::string {
            const auto found = object.find(field);
            return found == object.end() ? std::string{} : found->second.to_string().value_or("");
        };
        if (object.find("adapter") != object.end()) {
            const auto adapter = named("adapter");
            auto fields = configured::builder_fields<builds::builder>(adapter);
            if (fields.empty()) {
                std::vector<std::string> known;
                for (const auto& [name, _] : builds::schemas())
                    known.push_back(name);
                throw tool_error("invalid", std::format("builder {}: unknown adapter '{}'. Adapters: {}.", target, adapter, files::join(known)));
            }
            const auto options = configured::fields_of(builds::schemas().at(adapter));
            if (!options.empty())
                std::ranges::replace(fields, std::string{"options"}, "options (" + files::join(options) + ')');
            return decode<builds::builder>(value, definition_kind::builder, target, std::move(fields));
        }
        const auto provider = named("provider");
        auto fields = configured::builder_fields<language::provider>(provider);
        if (fields.empty()) {
            std::vector<std::string> known;
            for (const auto& description : language::providers::describe())
                known.push_back(description.id);
            throw tool_error("invalid", std::format("builder {}: unknown provider '{}'. Providers: {}.", target, provider, files::join(known)));
        }
        if (auto description = configured::provider_description(provider))
            if (const auto options = configured::fields_of(description->configuration_schema); !options.empty())
                std::ranges::replace(fields, std::string{"options"}, "options (" + files::join(options) + ')');
        return decode<language::provider>(value, definition_kind::builder, target, std::move(fields));
    }

    // Defines or deletes `target` of `c`.
    static void place(pipeline::configuration& c, definition_kind kind, const std::string& target, const std::optional<json::value>& value) {
        auto set = [&]<class T>(auto& map) {
            if (!value) {
                map.erase(target);
                return;
            }
            map.insert_or_assign(target, decode<T>(*value, kind, target, configured::fields_of(json::schema<T, json::defaults, json::strict>())));
        };
        switch (kind) {
        case definition_kind::builder:
            if (value)
                c.builders.insert_or_assign(target, builder_of(*value, target));
            else
                c.builders.erase(target);
            break;
        case definition_kind::task:
            set.template operator()<pipeline::task>(c.tasks);
            break;
        case definition_kind::operation:
            set.template operator()<builds::operation>(c.operations);
            break;
        case definition_kind::output:
            set.template operator()<builds::reference>(c.outputs);
            break;
        case definition_kind::run:
            set.template operator()<builds::run>(c.runs);
            break;
        }
    }

    // `saved` with configuration `name` of a preset written out, the defaults the presets gave kept.
    static auto materialized(config::settings saved, const std::string& name) -> config::settings {
        if (!saved.presets)
            return saved;
        const auto preset = saved.presets->find(name);
        if (preset == saved.presets->end())
            return saved;
        if (saved.default_configurations.empty())
            saved.default_configurations = config::expanded(saved).default_configurations;
        saved.configurations.emplace(name, recipes::expand(name, preset->second));
        saved.presets->erase(preset);
        if (saved.presets->empty())
            saved.presets.reset();
        return saved;
    }

    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        if (!s.edit_settings)
            throw tool_error("unavailable", "This service cannot change settings.");
        const auto project = project_of(in);
        output out{.configuration = in.configuration.value(), .target = in.target.value()};
        const auto& value = in.value.value();
        try {
            config::check_name("configuration", out.configuration);
            config::check_name("target", out.target);
            co_await s.edit_settings([&](config::store& st) {
                const auto doc = st.current();
                const auto* saved = doc->find(project);
                if (!saved)
                    throw config::not_found(std::format("unknown project '{}'", project));
                auto next = materialized(*saved, out.configuration);
                auto existing = next.configurations.find(out.configuration);
                if (existing == next.configurations.end()) {
                    if (!value)
                        throw tool_error("unknown_configuration", std::format("No build configuration {}.", out.configuration));
                    existing = next.configurations.emplace(out.configuration, pipeline::configuration{}).first;
                    out.created_configuration = true;
                }
                auto& c = existing->second;
                out.kind = kind_of(c, out.target, value);
                place(c, out.kind, out.target, value);
                out.deleted = !value;
                config::validate(next, std::format("configurations.{}", out.configuration));
                if (value)
                    out.definition = configurations::describe(c, out.configuration, out.target);
                st.put_project(project, std::move(next), config::revision_of(*doc, project));
                out.revision = config::revision_of(*st.current(), project);
            });
        } catch (const tool_error&) {
            throw;
        } catch (const builds::name_conflict& e) {
            throw tool_error("name_conflict", e.what());
        } catch (const config::not_found&) {
            throw;
        } catch (const std::invalid_argument& e) {
            const std::string_view message = e.what();
            throw tool_error(message.starts_with("build task dependency cycle") ? "cycle" : "invalid", std::string{message});
        }
        co_return out;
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
using standard =
    toolbox<surface::read, surface::grep, surface::edit, surface::write, surface::move, surface::remove, surface::start_run, surface::wait_for, surface::query,
            surface::cancel, surface::configurations, surface::symbol, surface::usages, surface::impact, surface::diff, surface::undo, surface::redo,
            surface::history, surface::fork, surface::configure, source_diff, symbol_inspect, symbol_relations, symbol_check, operation_call, artifact>;
} // namespace tools
