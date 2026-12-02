module build;
import toolchain;

namespace builds {
auto adapter_of(const builder& b) -> std::string_view {
    return b.visit([](const auto& w) { return std::remove_cvref_t<decltype(w)>::name; });
}
auto schemas() -> const std::map<std::string, json::value, std::less<>>& {
    static const auto out = [] {
        std::map<std::string, json::value, std::less<>> out;
        [&]<class... W>(std::type_identity<json::tagged<"adapter", W...>>) {
            ((out[std::string{W::name}] = json::schema<typename W::implementation::options, json::defaults, json::strict>()), ...);
        }(std::type_identity<builder>{});
        return out;
    }();
    return out;
}
namespace {
auto describe(const builder& b) -> std::map<std::string, operation_spec, std::less<>> {
    return b.visit([](const auto& w) {
        using implementation = typename std::remove_cvref_t<decltype(w)>::implementation;
        implementation::validate(w.options);
        return implementation::describe(w.options);
    });
}
auto expand(const builder& b, std::string_view operation, const parameters& p) -> std::vector<step> {
    return b.visit([&](const auto& w) { return std::remove_cvref_t<decltype(w)>::implementation::expand(w.options, operation, p); });
}
auto needs_of(const builder& b) -> const requirements& {
    return b.visit([](const auto& w) -> const requirements& { return w.needs.get(); });
}
auto env_of(const builder& b) -> const environment& {
    return b.visit([](const auto& w) -> const environment& { return w.env; });
}
auto valid_name(std::string_view n) -> bool {
    return !n.empty() && std::ranges::all_of(n, [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-' || c == '.'; });
}
void name(std::string_view n) {
    if (!valid_name(n))
        throw std::invalid_argument("invalid build graph name");
}
using descriptions = std::map<std::string, std::map<std::string, operation_spec, std::less<>>, std::less<>>;
auto describe(const configuration& c) -> descriptions {
    descriptions out;
    for (auto& [id, b] : c.builders) {
        name(id);
        validate(needs_of(b));
        validate_environment(env_of(b));
        out[id] = describe(b);
        for (auto& [op, spec] : out[id]) {
            name(op);
            validate(spec.needs);
            for (auto& p : spec.parameters)
                if (p != "targets" && p != "args" && p != "filter" && p != "labels" && p != "parallel")
                    throw std::invalid_argument("unknown operation parameter: " + p);
            for (auto& [port, type] : spec.inputs) {
                name(port);
                if (type.empty())
                    throw std::invalid_argument("input type is empty");
            }
            for (auto& [port, artifact] : spec.outputs) {
                name(port);
                if (artifact.type.empty())
                    throw std::invalid_argument("output type is empty");
                if (artifact.kind != "file" && artifact.kind != "directory")
                    throw std::invalid_argument("output kind must be file or directory");
                artifacts::find(artifact.type, [&]<class F>(F) {
                    if (artifact.kind != F::kind)
                        throw std::invalid_argument("a " + artifact.type + " output must be a " + std::string{F::kind});
                });
                relative(artifact.path);
            }
            for (auto& p : spec.source_dirs)
                relative(p, true);
            for (auto& p : spec.build_dirs)
                relative(p);
        }
    }
    return out;
}
auto spec_of(const configuration& c, const descriptions& d, const std::string& id) -> const operation_spec& {
    auto t = c.tasks.find(id);
    if (t == c.tasks.end())
        throw std::invalid_argument("unknown build task: " + id);
    auto b = d.find(t->second.builder);
    if (b == d.end())
        throw std::invalid_argument("unknown builder: " + t->second.builder);
    auto op = b->second.find(t->second.operation);
    if (op == b->second.end())
        throw std::invalid_argument("builder does not provide operation: " + id + "/" + t->second.operation);
    return op->second;
}
auto output(const configuration& c, const descriptions& d, const reference& r) -> const artifact& {
    auto& spec = spec_of(c, d, r.task);
    auto out = spec.outputs.find(r.output);
    if (out == spec.outputs.end())
        throw std::invalid_argument("task does not provide output: " + r.task + "/" + r.output);
    return out->second;
}
auto order(const configuration& c, const std::vector<std::string>& roots) -> std::vector<std::string> {
    std::map<std::string, int, std::less<>> visited;
    std::vector<std::string> ordered;
    auto visit = [&](this auto&& self, const std::string& id) -> void {
        auto it = c.tasks.find(id);
        if (it == c.tasks.end())
            throw std::invalid_argument("unknown build task: " + id);
        if (visited[id] == 1)
            throw std::invalid_argument("build task dependency cycle at: " + id);
        if (visited[id] == 2)
            return;
        visited[id] = 1;
        for (auto& before : it->second.after)
            self(before);
        for (auto& [_, input] : it->second.inputs)
            self(input.task);
        visited[id] = 2;
        ordered.push_back(id);
    };
    for (auto& root : roots)
        visit(root);
    return ordered;
}
void bind_inputs(std::string& value, const std::map<std::string, reference, std::less<>>& inputs, const configuration& c, const descriptions& d) {
    for (auto& [port, input] : inputs) {
        auto key = "${input:" + port + "}";
        auto path = "${tree}/" + output(c, d, input).path;
        std::size_t pos = 0;
        while ((pos = value.find(key, pos)) != std::string::npos) {
            value.replace(pos, key.size(), path);
            pos += path.size();
        }
    }
    if (value.find("${input:") != std::string::npos)
        throw std::invalid_argument("unbound build input in step");
    if (value.find('\0') != std::string::npos)
        throw std::invalid_argument("build argument contains a null character");
}
void positive(const limits& l) {
    if ((l.timeout_s && !*l.timeout_s) || (l.max_memory_bytes && !*l.max_memory_bytes) || (l.max_cpu_seconds && !*l.max_cpu_seconds))
        throw std::invalid_argument("build limits must be positive");
}
// A report file is a plain name in ${reports}.
void plain_report(const std::string& file, std::string_view task) {
    if (file.empty() || file == "." || file == ".." || file.find_first_of("/\\:") != std::string::npos || file.contains('\0') || file.contains("${"))
        throw std::invalid_argument(std::format("a report of task {} is a plain file name in ${{reports}}: {}", task, file));
}
// Reports are plain names in ${reports}, named once, each read by a known protocol.
void report_list(const std::vector<report>& list, std::string_view task) {
    for (std::size_t i = 0; i < list.size(); ++i) {
        auto& r = list[i];
        plain_report(r.file, task);
        if (!report_protocols::known(r.protocol)) {
            std::string names;
            for (auto n : report_protocols::names)
                names += (names.empty() ? "" : ", ") + std::string{n};
            throw std::invalid_argument(std::format("unknown report protocol {} of task {} (protocols: {})", r.protocol, task, names));
        }
        for (std::size_t j = 0; j < i; ++j)
            if (list[j].file == r.file)
                throw std::invalid_argument(std::format("task {} names the report {} twice", task, r.file));
    }
}
void check(const configuration& c, const descriptions& d) {
    validate(c.needs.get());
    validate_environment(c.env);
    positive(c.limits);
    distinct_names<"builder", "task", "operation", "run configuration">(c.builders, c.tasks, c.operations, c.runs);
    std::vector<std::string> all;
    for (auto& [id, task] : c.tasks) {
        name(id);
        auto& spec = spec_of(c, d, id);
        require(spec, task.parameters);
        report_list(task.reports, id);
        for (auto& [port, type] : spec.inputs)
            if (!task.inputs.contains(port))
                throw std::invalid_argument("required build input is unbound: " + id + "/" + port);
        for (auto& [port, input] : task.inputs) {
            name(port);
            auto expected = spec.inputs.find(port);
            if (expected == spec.inputs.end() || output(c, d, input).type != expected->second)
                throw std::invalid_argument("build input type mismatch: " + id + "/" + port);
        }
        all.push_back(id);
    }
    order(c, all);
    for (auto& [id, op] : c.operations) {
        name(id);
        for (const auto& [label, path] : op.exports) {
            name(label);
            content::checked_path(path);
        }
        if (op.tasks.empty())
            throw std::invalid_argument("build operation has no tasks: " + id);
        auto tasks = order(c, op.tasks);
        if (op.receiver && !std::ranges::contains(tasks, *op.receiver))
            throw std::invalid_argument("operation " + id + " receives parameters in a task it does not run: " + *op.receiver);
    }
    for (auto& [id, ref] : c.outputs) {
        name(id);
        output(c, d, ref);
    }
    for (auto& [id, r] : c.runs) {
        name(id);
        validate_environment(r.env);
        positive(r.limits);
        if (r.working_dir)
            relative(*r.working_dir, true);
    }
}
void reports(const step& value, const std::string& task) {
    auto plain = [&](const std::string& file) { plain_report(file, task); };
    report_list(value.reports, task);
    if (value.standard_output)
        plain(*value.standard_output);
    if (value.generation && !value.generation->manifest.empty()) {
        plain(value.generation->manifest);
        if (std::ranges::any_of(value.reports, [&](const auto& report) { return report.file == value.generation->manifest; }))
            throw std::invalid_argument("generated manifest duplicates another report of task " + task);
    }
}
// The tasks a target asks for, the one of them that takes the request's parameters, and the output it asks for; a run
// configuration adds the tasks that run first, its own parameters, environment, limits and working directory.
struct selection {
    std::vector<std::string> roots;
    std::optional<std::string> receiver{};
    std::optional<reference> output{};
    std::vector<std::string> before{};
    builds::parameters parameters{};
    environment env{};
    builds::limits limits{};
    std::optional<std::string> working_dir{};
};
// A name a run configuration starts or runs first: anything but another run configuration.
auto runnable_target(const configuration& c, std::string_view run, std::string_view name) -> target {
    auto found = find(c, name);
    if (!found)
        throw std::invalid_argument(std::format("run configuration {} names an unknown target {}", run, name));
    if (std::holds_alternative<run_target>(*found))
        throw std::invalid_argument(std::format("run configuration {} names another run configuration {}", run, name));
    return *std::move(found);
}
auto select(const configuration& c, const target& chosen) -> selection {
    return std::visit(
        [&]<class Target>(const Target& selected) -> selection {
            if constexpr (std::same_as<Target, operation_target>) {
                const auto& op = c.operations.at(selected.name);
                if (op.receiver)
                    return {op.tasks, op.receiver};
                if (op.tasks.size() == 1)
                    return {op.tasks, op.tasks.front()};
                return {op.tasks};
            } else if constexpr (std::same_as<Target, task_target>)
                return {{selected.name}, selected.name};
            else if constexpr (std::same_as<Target, reference>)
                return {{selected.task}, selected.task, selected};
            else {
                const auto& r = c.runs.at(selected.name);
                auto out = select(c, runnable_target(c, selected.name, r.target));
                for (const auto& first : r.before)
                    for (auto& root : select(c, runnable_target(c, selected.name, first)).roots)
                        if (!std::ranges::contains(out.before, root))
                            out.before.push_back(std::move(root));
                out.parameters = r.parameters;
                out.env = r.env;
                out.limits = r.limits;
                out.working_dir = r.working_dir;
                return out;
            }
        },
        chosen);
}
// Parameters a request sets over the ones it starts from: targets replace, arguments add, the rest replace when set.
void merge(builds::parameters& into, const builds::parameters& over) {
    if (!over.targets.empty())
        into.targets = over.targets;
    into.args.insert(into.args.end(), over.args.begin(), over.args.end());
    if (over.filter)
        into.filter = over.filter;
    if (over.labels)
        into.labels = over.labels;
    if (over.parallel)
        into.parallel = over.parallel;
}
auto plan_of(const configuration& c, const descriptions& d, const selection& chosen, const parameters& requested_parameters) -> plan {
    auto tasks = order(c, chosen.before);
    const auto first = tasks.size();
    for (auto& id : order(c, chosen.roots))
        if (!std::ranges::contains(tasks, id))
            tasks.push_back(std::move(id));
    auto parameters = chosen.parameters;
    merge(parameters, requested_parameters);
    std::optional<std::string> receiver;
    if (!requested(parameters).empty() || chosen.working_dir) {
        if (!chosen.receiver)
            throw std::invalid_argument("the target has several final tasks; name the one that takes parameters as the operation's receiver");
        receiver = chosen.receiver;
    }
    plan out{.needs = c.needs.get(), .env = c.env, .limits = chosen.limits};
    for (const auto& [key, value] : chosen.env)
        out.env[key] = value;
    auto add = [](auto& into, const auto& values) {
        for (auto& v : values)
            if (!std::ranges::contains(into, v))
                into.push_back(v);
    };
    for (auto& id : tasks) {
        auto& t = c.tasks.at(id);
        auto& b = c.builders.at(t.builder);
        auto& spec = spec_of(c, d, id);
        auto p = t.parameters;
        if (receiver == id)
            merge(p, parameters);
        require(spec, p);
        combine(out.needs, needs_of(b));
        combine(out.needs, spec.needs);
        add(out.source_dirs, spec.source_dirs);
        add(out.build_dirs, spec.build_dirs);
        task_plan task{.name = id, .dependencies = t.after, .first_step = out.steps.size()};
        // A task the run configuration asks for waits for the ones it runs first.
        if (out.tasks.size() >= first)
            for (const auto& before : chosen.before)
                if (!std::ranges::contains(task.dependencies, before))
                    task.dependencies.push_back(before);
        for (auto& [_, input] : t.inputs)
            if (!std::ranges::contains(task.dependencies, input.task))
                task.dependencies.push_back(input.task);
        for (auto& [port, artifact] : spec.outputs)
            task.outputs.push_back({id + "/" + port, artifact.type, artifact.path, artifact.kind});
        auto steps = expand(b, t.operation, p);
        if (steps.empty())
            throw std::invalid_argument("adapter produced no steps: " + id);
        for (auto& [port, artifact] : spec.outputs)
            steps.back().outputs.push_back({id + "/" + port, artifact.type, artifact.path, artifact.kind});
        if (t.generated_manifest) {
            if (t.generated_manifest->empty() || task.outputs.empty())
                throw std::invalid_argument("generated task requires a manifest file and declared outputs: " + id);
            for (auto& step : steps)
                step.generation = generation{.producer = id, .outputs = task.outputs};
            steps.back().generation->manifest = *t.generated_manifest;
        }
        for (auto& step : steps) {
            for (const auto& [port, ref] : t.inputs) {
                const auto artifact = output(c, d, ref);
                step.inputs.push_back({port, artifact.type, artifact.path, artifact.kind});
            }
            step.name = steps.size() == 1 ? id : id + "/" + step.name;
            step.reports.insert(step.reports.end(), t.reports.begin(), t.reports.end());
            reports(step, id);
            if (step.argv.empty() || step.argv.front().empty())
                throw std::invalid_argument("build step has no executable");
            if (receiver == id && chosen.working_dir)
                step.cwd = *chosen.working_dir;
            relative(step.cwd, true);
            auto env = env_of(b);
            for (auto& [key, value] : step.env)
                env[key] = value;
            step.env = std::move(env);
            validate_environment(step.env);
            for (auto& arg : step.argv)
                bind_inputs(arg, t.inputs, c, d);
            for (auto& [_, value] : step.env)
                bind_inputs(value, t.inputs, c, d);
            out.steps.push_back(std::move(step));
        }
        task.step_count = out.steps.size() - task.first_step;
        out.tasks.push_back(std::move(task));
    }
    for (auto& [id, ref] : c.outputs)
        if (std::ranges::contains(tasks, ref.task)) {
            auto& artifact = output(c, d, ref);
            out.contexts.push_back({id, artifact.type, artifact.path, artifact.kind});
        }
    if (const auto& selected = chosen.output; selected && std::ranges::none_of(c.outputs, [&](const auto& named) {
                                                  return named.second.task == selected->task && named.second.output == selected->output;
                                              })) {
        auto& artifact = output(c, d, *selected);
        out.contexts.push_back({selected->task + "/" + selected->output, artifact.type, artifact.path, artifact.kind});
    }
    return out;
}
void replace_all(std::string& text, std::string_view token, std::string_view with) {
    std::size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        text.replace(pos, token.size(), with);
        pos += with.size();
    }
}
} // namespace

auto operations_of(const builder& b) -> std::map<std::string, operation_spec, std::less<>> { return describe(b); }
void validate(const configuration& c) {
    for (const auto& path : c.relocatable_build_dirs)
        relative(path, false);
    auto d = describe(c);
    check(c, d);
    for (auto& [op, _] : c.operations)
        plan_of(c, d, select(c, operation_target{op}), {});
    for (auto& [run, _] : c.runs)
        plan_of(c, d, select(c, run_target{run}), {});
}
auto find(const configuration& c, std::string_view name) -> std::optional<target> {
    if (c.operations.contains(name))
        return operation_target{std::string{name}};
    if (c.tasks.contains(name))
        return task_target{std::string{name}};
    if (const auto output = c.outputs.find(name); output != c.outputs.end())
        return output->second;
    if (c.runs.contains(name))
        return run_target{std::string{name}};
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos)
        if (const auto task = c.tasks.find(name.substr(0, dot)); task != c.tasks.end()) {
            reference selected{task->first, std::string{name.substr(dot + 1)}};
            if (spec_of(c, describe(c), selected.task).outputs.contains(selected.output))
                return selected;
        }
    return std::nullopt;
}
auto resolve(const configuration& c, std::string_view name) -> target {
    if (auto found = find(c, name))
        return *std::move(found);
    std::string names;
    auto offer = [&](const auto& group) {
        for (const auto& [offered, _] : group)
            names += (names.empty() ? "" : ", ") + offered;
    };
    offer(c.operations);
    offer(c.tasks);
    offer(c.outputs);
    offer(c.runs);
    throw std::invalid_argument("unknown target " + std::string{name} + " (targets: " + (names.empty() ? "none" : names) + ")");
}
auto runs_of(const configuration& c, std::string_view task, const std::vector<runnable>& found) -> std::map<std::string, run, std::less<>> {
    std::map<std::string, run, std::less<>> out;
    const auto source = c.tasks.find(task);
    if (source == c.tasks.end())
        return out;
    const auto task_for = [&](std::string_view operation) -> std::optional<std::string> {
        const auto found_task = std::ranges::find_if(
            c.tasks, [&](const auto& entry) { return entry.second.builder == source->second.builder && entry.second.operation == operation; });
        return found_task == c.tasks.end() ? std::nullopt : std::optional{found_task->first};
    };
    const auto free = [&](const std::string& id) {
        return valid_name(id) && !c.builders.contains(id) && !c.tasks.contains(id) && !c.operations.contains(id) && !c.outputs.contains(id) &&
               !c.runs.contains(id);
    };
    // A test suite's name matched whole, as a regular expression the test runner reads.
    const auto exactly = [](std::string_view name) {
        std::string pattern{"^"};
        for (const char ch : name) {
            if (std::string_view{R"(\^$.|?*+()[]{})"}.contains(ch))
                pattern += '\\';
            pattern += ch;
        }
        return pattern + "$";
    };
    const auto test = task_for("test");
    const auto start = task_for("run");
    for (const auto& item : found) {
        if (!free(item.name))
            continue;
        if (item.kind == runnable_kind::test_suite && test)
            out.insert_or_assign(item.name, run{.target = *test, .parameters = {.filter = exactly(item.name)}});
        else if (item.kind == runnable_kind::executable && start && !item.path.empty())
            out.try_emplace(item.name, run{.target = *start, .parameters = {.targets = {item.path}}});
    }
    return out;
}
void adopt(configuration& c, const std::map<std::string, run, std::less<>>& discovered) {
    for (const auto& [name, value] : discovered)
        if (!c.builders.contains(name) && !c.tasks.contains(name) && !c.operations.contains(name) && !c.outputs.contains(name))
            c.runs.try_emplace(name, value);
}
auto prepare(const configuration& c, const request& request) -> plan {
    auto d = describe(c);
    check(c, d);
    return plan_of(c, d, select(c, resolve(c, request.target)), request.parameters);
}
auto prepare_inputs(const configuration& c, const std::vector<input>& bindings) -> plan {
    auto descriptions = describe(c);
    check(c, descriptions);
    if (!c.enabled)
        throw std::invalid_argument("analysis build configuration is disabled");
    if (bindings.empty())
        return {.needs = c.needs.get(), .env = c.env};
    std::vector<std::string> roots;
    std::vector<context> inputs;
    std::map<std::string, std::string, std::less<>> paths;
    std::set<std::pair<std::string, std::string>> selected_outputs;
    for (const auto& binding : bindings) {
        const auto& ref = binding.producer;
        const auto& artifact = output(c, descriptions, ref);
        if (artifact.type != binding.type)
            throw std::invalid_argument("analysis input type mismatch: " + ref.task + "/" + ref.output);
        if (!selected_outputs.emplace(ref.task, ref.output).second)
            continue;
        const auto id = ref.task + "/" + ref.output;
        if (auto existing = paths.find(artifact.path); existing != paths.end() && existing->second != id)
            throw std::invalid_argument("analysis producers write the same artifact: " + artifact.path);
        paths.emplace(artifact.path, id);
        if (!std::ranges::contains(roots, ref.task))
            roots.push_back(ref.task);
        inputs.push_back({id, artifact.type, artifact.path, artifact.kind});
    }
    auto out = plan_of(c, descriptions, {.roots = std::move(roots)}, {});
    out.contexts = std::move(inputs);
    return out;
}
auto locate(step value, const std::filesystem::path& tree, const toolset& tools, std::uint32_t jobs, const std::filesystem::path& reports,
            const std::filesystem::path& dependency_cache, const std::filesystem::path& dependency_upstream, const toolset& sdks, toolset* used_tools) -> step {
    auto root = std::filesystem::absolute(tree);
    auto bind = [&](std::string& text) {
        if (text.contains("${cache:"))
            throw std::invalid_argument("cache placeholders are reserved for managed binary sources");
        replace_all(text, "${tree}", root.generic_string());
        replace_all(text, "${jobs}", std::to_string(jobs));
        if (!reports.empty())
            replace_all(text, "${reports}", std::filesystem::absolute(reports).generic_string());
        auto substitute = [&](std::string_view prefix, const toolset& paths, bool required) {
            std::size_t at = 0;
            while ((at = text.find(prefix, at)) != std::string::npos) {
                const auto end = text.find('}', at);
                if (end == std::string::npos)
                    throw std::invalid_argument("unterminated placeholder in build step");
                const auto name = text.substr(at + prefix.size(), end - at - prefix.size());
                if (required) {
                    if (!toolchain::valid_sdk_name(name))
                        throw std::invalid_argument("invalid SDK name: " + name);
                } else
                    tool_name(name);
                const auto mapped = paths.find(name);
                if (required && mapped == paths.end())
                    throw std::invalid_argument("no selected SDK named " + name);
                const auto& replacement = mapped == paths.end() ? name : mapped->second;
                if (!required && used_tools)
                    used_tools->emplace(name, replacement);
                text.replace(at, end + 1 - at, replacement);
                at += replacement.size();
            }
        };
        substitute("${tool:", tools, false);
        substitute("${sdk:", sdks, true);
    };
    for (auto& arg : value.argv)
        bind(arg);
    for (auto& [name, v] : value.env) {
        if (name == "VCPKG_BINARY_SOURCES" && v == "clear;files,${cache:vcpkg},readwrite") {
            if (dependency_cache.empty())
                throw std::invalid_argument("vcpkg dependency cache is not configured");
            if (!dependency_upstream.empty()) {
                const auto writable = std::filesystem::weakly_canonical(std::filesystem::absolute(dependency_cache / "vcpkg"));
                const auto upstream = std::filesystem::weakly_canonical(std::filesystem::absolute(dependency_upstream / "vcpkg"));
                const auto [left, right] = std::mismatch(writable.begin(), writable.end(), upstream.begin(), upstream.end());
                if (left == writable.end() || right == upstream.end())
                    throw std::invalid_argument("writable dependency cache must not overlap the published upstream cache");
            }
            auto source = [](const std::filesystem::path& cache) {
                std::string escaped;
                for (char c : std::filesystem::absolute(cache / "vcpkg").generic_string()) {
                    if (c == '`' || c == ',' || c == ';')
                        escaped += '`';
                    escaped += c;
                }
                return ";files," + escaped;
            };
            v = "clear";
            if (!dependency_upstream.empty())
                v += source(dependency_upstream) + ",read";
            v += source(dependency_cache) + ",readwrite";
        } else
            bind(v);
    }
    relative(value.cwd, true);
    value.cwd = (value.cwd.empty() ? root : root / value.cwd).string();
    if (!value.argv.empty() && value.argv[0].find_first_of("/\\") != std::string::npos && !builds::absolute_path(value.argv[0]))
        value.argv[0] = (root / content::checked_path(value.argv[0])).generic_string();
    return value;
}
auto collect(const step& bound, const std::filesystem::path& reports, const std::filesystem::path& tree) -> reading {
    constexpr std::uintmax_t max_bytes = 16u << 20;
    auto root = std::filesystem::absolute(tree);
    reading out;
    auto append = [&](const report& r, const std::filesystem::path& path, std::uintmax_t& remaining) {
        reading found;
        try {
            const auto bytes = std::filesystem::file_size(path);
            if (bytes > remaining)
                throw std::runtime_error("larger than 16 MiB in total");
            remaining -= bytes;
            std::ifstream input{path, std::ios::binary};
            found = report_protocols::read(r.protocol, std::string{std::istreambuf_iterator<char>{input}, {}});
        } catch (const std::exception& e) {
            out.diagnostics.push_back({.severity = "error", .message = std::format("the {} report {} could not be read: {}", r.protocol, r.file, e.what())});
            return;
        }
        for (auto& d : found.diagnostics) {
            std::filesystem::path file{d.file};
            auto rel = (file.is_absolute() ? file : std::filesystem::path{bound.cwd} / file).lexically_normal().lexically_relative(root);
            if (!rel.empty() && *rel.begin() != "..")
                d.file = rel.generic_string();
            d.task = bound.name;
            out.diagnostics.push_back(std::move(d));
        }
        if (found.tests) {
            if (!out.tests)
                out.tests.emplace();
            out.tests->total += found.tests->total;
            out.tests->failed += found.tests->failed;
            out.tests->skipped += found.tests->skipped;
            std::ranges::move(found.tests->failed_tests, std::back_inserter(out.tests->failed_tests));
            out.tests->failure_details.merge(found.tests->failure_details);
            std::ranges::move(found.tests->skipped_tests, std::back_inserter(out.tests->skipped_tests));
        }
        if (found.runnables) {
            if (!out.runnables)
                out.runnables.emplace();
            for (auto& found_runnable : *found.runnables) {
                if (!found_runnable.path.empty()) {
                    const std::filesystem::path path{found_runnable.path};
                    const auto file = path.is_absolute() ? path : std::filesystem::path{bound.cwd} / path;
                    const auto relative = file.lexically_normal().lexically_relative(root);
                    if (relative.empty() || *relative.begin() == "..")
                        continue;
                    found_runnable.path = relative.generic_string();
                }
                if (!std::ranges::contains(*out.runnables, found_runnable))
                    out.runnables->push_back(std::move(found_runnable));
            }
        }
        for (const auto& [test, paths] : found.coverage) {
            auto& observed = out.coverage[test];
            for (const std::filesystem::path path : paths) {
                const auto file = path.is_absolute() ? path : std::filesystem::path{bound.cwd} / path;
                const auto relative = file.lexically_normal().lexically_relative(root);
                if (!relative.empty() && *relative.begin() != "..")
                    observed.insert(relative.generic_string());
            }
        }
    };
    for (const auto& r : bound.reports) {
        const auto path = reports / r.file;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        auto remaining = max_bytes;
        if (!r.directory) {
            if (std::filesystem::is_regular_file(status))
                append(r, path, remaining);
        } else if (std::filesystem::is_directory(status)) {
            std::vector<std::filesystem::path> files;
            for (const auto& child : std::filesystem::directory_iterator(path, ec))
                if (std::filesystem::is_regular_file(child.symlink_status()))
                    files.push_back(child.path());
            std::ranges::sort(files);
            for (const auto& file : files)
                append(r, file, remaining);
        }
    }
    return out;
}
auto inspect(const context& artifact, const std::filesystem::path& tree) -> artifact_result {
    relative(artifact.path);
    auto path = std::filesystem::absolute(tree);
    for (const auto& part : std::filesystem::path(artifact.path)) {
        path /= part;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
            throw std::runtime_error("build artifact goes through a symlink: " + artifact.name);
    }
    artifact_result out{.name = artifact.name, .type = artifact.type, .path = path.string(), .kind = artifact.kind};
    if (artifact.kind == "directory") {
        if (!std::filesystem::is_directory(path))
            throw std::runtime_error("missing build directory artifact: " + artifact.name);
        return out;
    }
    if (!std::filesystem::is_regular_file(path))
        throw std::runtime_error("missing build artifact: " + artifact.name);
    std::uint64_t max_bytes = 0;
    std::uint64_t (*check)(std::string_view) = nullptr;
    artifacts::find(artifact.type, [&]<class F>(F) {
        max_bytes = F::max_bytes;
        check = &F::check;
    });
    if (max_bytes && std::filesystem::file_size(path) > max_bytes)
        throw std::runtime_error(artifact.type + " artifact exceeds " + std::to_string(max_bytes >> 20) + " MiB: " + artifact.name);
    std::ifstream input{path, std::ios::binary};
    if (!input)
        throw std::runtime_error("cannot read build artifact: " + artifact.name);
    content::sha256 hash;
    std::string body;
    std::array<char, 16384> buffer;
    while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
        auto bytes = std::span{buffer}.first(static_cast<std::size_t>(input.gcount()));
        hash.update(std::as_bytes(bytes));
        if (check)
            body.append(bytes.data(), bytes.size());
    }
    if (input.bad())
        throw std::runtime_error("cannot read build artifact: " + artifact.name);
    out.digest = content::to_hex(hash.finish());
    if (check)
        out.units = check(body);
    return out;
}
} // namespace builds
