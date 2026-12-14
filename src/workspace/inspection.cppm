export module inspection;
import std;
import coroutine;
import async;
import syntax;
export import pipeline;
export import semantics;

export namespace inspection {
using semantics::lines;
using semantics::selection;

struct request {
    syntax::language_id language{};
    std::string path;
    std::variant<std::monostate, std::string, lines> selection{};
    bool object{};
    std::optional<std::vector<std::string>> link{};

    std::vector<pipeline::task> tasks{};

    auto selecting() const -> bool { return !std::holds_alternative<std::monostate>(selection); }
    auto named() const -> std::string { return std::holds_alternative<std::string>(selection) ? std::get<std::string>(selection) : std::string{}; }
    auto ranged() const -> bool { return std::holds_alternative<lines>(selection); }
    auto producing() const -> bool { return object || link.has_value(); }
    auto selected() const -> inspection::selection {
        inspection::selection target{.path = path, .emit = producing()};
        if (ranged())
            target.range = std::get<lines>(selection);
        else
            target.name = named();
        return target;
    }
};

struct origin {
    std::int64_t revision{};
    std::string author;
};

struct diagnostic {
    std::string path;
    std::uint64_t begin{}, end{};
    std::string code;
    semantics::level severity{};
    std::string message;
    std::vector<origin> writes{};
};

struct report {
    std::int64_t revision{};
    std::vector<diagnostic> diagnostics{};
    std::string scope = "incomplete_writes";
    std::vector<semantics::occurrence> symbols{};
    std::optional<std::string> object{}, executable{};
};

struct declaration_lookup {
    bool handled{};
    std::optional<syntax::byte_range> range{};
    std::string error{};
};

template <class kernel_type, class lookup_type> struct session {

    kernel_type& graph;
    typename kernel_type::scheduler_type scheduler;
    const typename kernel_type::world_type& world;
    report& out;

    void projected() const { out.scope = "incomplete_writes_and_compiler_projection"; }

    void append(std::string_view path, std::string_view code, std::span<const semantics::diagnostic> diagnostics) const {
        for (const auto& d : diagnostics)
            out.diagnostics.push_back({d.path.empty() ? std::string{path} : d.path, d.offset, d.end, std::string{code}, d.severity, d.message});
    }

    void unavailable(const std::string& path, std::string message) const {
        out.diagnostics.push_back({.path = path, .code = "unavailable", .severity = semantics::level::error, .message = std::move(message)});
    }

    template <class action_type> auto demand(typename action_type::subject_type subject) const {
        return graph.template demand<action_type>(scheduler, world, std::move(subject));
    }

    template <class work_type> auto blocking(work_type&& work) const { return io::blocking(scheduler, graph.pool(), std::forward<work_type>(work)); }

    template <class selected_type> void present(const selected_type& selected, std::string_view path, std::string_view code, bool diagnostics) const {
        if (selected->value)
            out.symbols = *selected->value;
        if (diagnostics)
            append(path, code, selected->diagnostics);
    }

    auto select(selection target, std::string path, std::string_view code, bool diagnostics) const -> coroutine::task<> {
        present(co_await demand<lookup_type>(std::move(target)), path, code, diagnostics);
    }

    template <class action_type> auto diagnose(typename action_type::subject_type subject, std::string path, std::string_view code) const -> coroutine::task<> {
        const auto issues = co_await pipeline::diagnose<action_type>(graph, scheduler, world, std::move(subject));
        append(path, code, issues);
    }

    template <class domain_type> auto produce(pipeline::entry from, std::string_view code) const -> coroutine::task<> {
        const bool executable = from.mode == pipeline::build_mode::executable;
        const auto path = from.path;
        const auto built = co_await pipeline::verify<domain_type>(graph, scheduler, world, std::move(from));
        std::vector<semantics::diagnostic> issues;
        for (const auto& failed : built->diagnostics) {
            auto issue = failed.diagnostic;
            if (issue.path.empty())
                issue.path = failed.at.module;
            issues.push_back(std::move(issue));
        }
        const auto begin = out.diagnostics.size();
        append(path, code, issues);
        std::vector<pipeline::entity> unlocated;
        for (const auto& failure : built->diagnostics)
            if (!failure.at.name.empty() && failure.diagnostic.end <= failure.diagnostic.offset)
                unlocated.push_back(failure.at);
        if (!unlocated.empty()) {
            const auto blamed = co_await pipeline::attribute<typename pipeline::index_of<domain_type>::type>(graph, scheduler, world, unlocated);
            for (auto&& [issue, failure] : std::views::zip(out.diagnostics | std::views::drop(begin), built->diagnostics)) {
                if (issue.end > issue.begin)
                    continue;
                const auto owner = std::ranges::find(blamed, failure.at, &pipeline::blamed::at);
                if (owner != blamed.end())
                    for (const auto& write : owner->writes)
                        issue.writes.push_back({write.revision, write.handle});
            }
        }
        if (built->value) {
            out.object = built->value->object.str();
            if (executable)
                out.executable = built->value->executable.str();
        }
    }
};
}
