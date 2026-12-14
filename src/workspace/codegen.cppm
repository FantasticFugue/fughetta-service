export module codegen;
import std;
import fields;
import json;
import utility;
import content;
import coroutine;
import async;
import native;
import toolchain;
import syntax;
import compiler;
export import pipeline;
export import semantics;

export namespace codegen {
using semantics::definition;
using semantics::diagnostic;

struct region {
    pipeline::entity at{};
    std::vector<syntax::byte_range> origin{};
};

struct defined_at {
    pipeline::entity at{};
    bool shared{};
};

using member = pipeline::member<diagnostic>;

struct attributed {
    std::vector<member> members{};
    std::map<std::string, defined_at> defined{};
};

template <class context_type> auto regions(context_type& context, std::vector<std::string> paths) -> coroutine::task<std::vector<region>> {
    std::ranges::sort(paths);
    paths.erase(std::ranges::unique(paths).begin(), paths.end());
    const auto sliced = co_await context.template read_all<pipeline::slices>(
        paths | std::views::transform([](const std::string& path) { return pipeline::source{path}; }) | std::ranges::to<std::vector>(),
        engine::part::facet{"origins"});
    std::vector<region> out;
    for (const auto& [path, found] : std::views::zip(paths, sliced))
        if (found->value)
            for (const auto& slice : found->value->symbols)
                if (!slice.origin.empty())
                    out.push_back({{path, slice.id}, slice.origin});
    std::ranges::stable_sort(out, std::greater{}, [](const region& entry) { return std::ranges::count(entry.at.name, '/'); });
    co_return out;
}

inline auto covers(const region& of, std::string_view path, std::uint64_t offset) -> bool {
    return of.at.module == path && std::ranges::any_of(of.origin, [&](const auto& span) { return span.first <= offset && offset < span.second; });
}

inline auto owners(std::span<const region> found, std::span<const definition> definitions) -> std::map<std::string, pipeline::entity> {
    std::map<std::string, pipeline::entity> out;
    for (const auto& item : definitions)
        if (const auto home = std::ranges::find_if(found, [&](const region& of) { return covers(of, item.path, item.offset); }); home != found.end())
            out.emplace(item.linkage, home->at);
    return out;
}

struct encode {
    static constexpr std::string_view name = "llvm.bitcode";
    static constexpr std::uint32_t revision = 1;
    static constexpr auto kind = engine::read_kind::immutable;
    struct subject_type {
        content::hash ir;
        meta::skip<std::shared_ptr<const compiler::encoder>> serialize{};
    };
    using value_type = content::hash;
    using diagnostic_type = diagnostic;
    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::string> {
        co_return std::string{toolchain::frontend};
    }
    template <class context_type>
    static auto run(context_type& context, const subject_type& component) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        const auto bytes = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            [[maybe_unused]] auto work = context.native_work();
            return std::make_shared<const std::string>(compiler::serialize(*component.serialize.get()));
        });
        co_return {.value = co_await context.publish(bytes, cas::layout::packed)};
    }
};

template <class context_type>
auto attribute(context_type& context, const std::string& path, std::span<const region> found, const std::map<std::string, pipeline::entity>& owner,
               cas::blob bitcode, std::span<const diagnostic> diagnostics, std::optional<decltype(compiler::split({}))> prepared = {})
    -> coroutine::task<attributed> {
    attributed out;
    for (const auto& item : found)
        out.members.push_back({.at = item.at});
    if (out.members.empty())
        out.members.push_back({.at = {path, {}}});
    bool failed = !bitcode && !prepared;
    const auto place = [&](const diagnostic& issue) {
        failed |= issue.severity == semantics::level::error;
        if (const auto home = std::ranges::find_if(found, [&](const region& of) { return covers(of, issue.path, issue.offset); }); home != found.end())
            out.members[static_cast<std::size_t>(home - found.begin())].diagnostics.push_back(issue);
        else {
            const pipeline::entity shared{path, {}};
            if (out.members.back().at != shared)
                out.members.push_back({.at = shared});
            out.members.back().diagnostics.push_back(issue);
        }
    };
    for (const auto& issue : diagnostics)
        place(issue);
    if (!failed) {
        auto split = prepared ? std::move(*prepared) : co_await io::blocking(context.scheduler(), context.pool(), [&] {
            [[maybe_unused]] auto work = context.native_work();
            return compiler::split(*bitcode);
        });
        if (!split.error.empty())
            place({.path = path, .severity = semantics::level::error, .message = std::move(split.error)});
        else {
            std::vector<encode::subject_type> requests;
            for (auto& part : split.parts)
                requests.push_back({part.ir, std::move(part.encode)});
            const auto parts = co_await context.template read_all<encode>(std::move(requests));
            const pipeline::entity shared{path, {}};
            for (const auto& [part, encoded] : std::views::zip(split.parts, parts)) {
                const auto& digest = encoded->value.value();
                auto names = part.defines;
                if (names.empty() && !part.linkage.empty())
                    names.push_back(part.linkage);
                std::optional<std::size_t> home;
                bool own = !names.empty();
                for (const auto& name : names) {
                    const auto at = owner.find(name);
                    if (at == owner.end()) {
                        own = false;
                        break;
                    }
                    const auto index = static_cast<std::size_t>(std::ranges::find(out.members, at->second, &member::at) - out.members.begin());
                    own = own && (!home || *home == index);
                    home = index;
                }
                if (own) {
                    out.members[*home].slices.push_back(digest);
                    out.members[*home].defines.append_range(names);
                } else {
                    if (out.members.back().at != shared)
                        out.members.push_back({.at = shared});
                    out.members.back().slices.push_back(digest);
                    out.members.back().defines.append_range(names);
                }
                for (const auto& name : names)
                    out.defined.insert_or_assign(name, defined_at{own ? out.members[*home].at : shared, !own});
            }
        }
    }
    std::erase_if(out.members, [](const member& item) { return item.diagnostics.empty() && item.slices.empty(); });
    if (failed) {
        if (out.members.empty())
            out.members.push_back(
                {.at = {path, {}}, .diagnostics = {{.path = path, .severity = semantics::level::error, .message = "compilation produced no output"}}});
        for (auto& item : out.members)
            item.failed = true;
    }
    co_return out;
}

template <class facts_type>
auto project_compiled(const engine::outcome<facts_type, diagnostic>& facts, const engine::projection& view) -> std::optional<content::hash> {
    const auto& value = *facts.value;
    if (engine::facet(view, "roots"))
        return content::refer(value.members | std::views::transform(&member::at) | std::ranges::to<std::vector>()).blob();
    if (std::holds_alternative<engine::part::member>(view))
        return pipeline::project_member(value.members, view);
    if (const auto defines = engine::facet(view, "defines")) {
        const auto found = value.defined.find(defines->argument);
        return found == value.defined.end() ? content::hash{} : content::refer(found->second).blob();
    }
    return std::nullopt;
}

struct llvm_domain {
    static constexpr std::string_view backend_name = "llvm.object";
    static constexpr std::string_view spec = toolchain::backend;
    using diagnostic = codegen::diagnostic;

    template <class context_type>
    static auto generate(context_type& context, const pipeline::backend_key& key) -> coroutine::task<engine::outcome<pipeline::backend_unit, diagnostic>> {
        const auto bytes = co_await context.store().get(context.scheduler(), key.slice);
        if (!bytes)
            throw std::runtime_error("expected llvm bitcode in the content store");
        auto object = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            [[maybe_unused]] auto work = context.native_work();
            return compiler::object(*bytes);
        });
        if (!object.bytes)
            co_return {.diagnostics = {diagnostic{.severity = semantics::level::error, .message = std::move(object.error)}}};
        pipeline::backend_unit output{.spec = key.spec, .slice = key.slice, .externals = std::move(object.externals)};
        output.products.entries.emplace("object", co_await context.publish(std::move(object.bytes)));
        co_return {.value = std::move(output)};
    }
};

using backend = pipeline::backend<llvm_domain>;

}

namespace codegen {
struct link_output {
    std::filesystem::path path;
    ~link_output() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
};

template <class context_type>
auto finish(context_type& context, const io::command& command, const link_output& output) -> coroutine::task<engine::outcome<content::hash, diagnostic>> {
    auto admitted = std::optional{co_await context.admit()};
    auto child = io::spawn_process(context.scheduler(), command);
    std::array<std::byte, 4096> chunk{};
    std::string messages;
    while (const auto count = co_await child.read_some(chunk))
        messages += util::text_of(std::span{chunk}.first(count));
    const auto code = co_await io::async_wait(child);
    admitted.reset();
    if (code != 0)
        co_return {.diagnostics = {diagnostic{.severity = semantics::level::error, .message = std::format("linker exited with {} {}", code, messages)}}};
    auto image = co_await io::blocking(context.scheduler(), context.pool(), [&] {
        auto bytes = cas::read_blob(output.path);
        if (!bytes)
            throw std::runtime_error("expected linker output");
        return bytes;
    });
    co_return {.value = co_await context.publish(std::move(image))};
}

template <class context_type> auto fresh_output(context_type& context) -> std::filesystem::path {
    return context.store().local_files().root() / std::format("link-{}-{}", std::random_device{}(), std::random_device{}());
}
}

export namespace codegen {
struct assemble {
    static constexpr std::string_view name = "llvm.assemble";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::vector<content::hash>;
    using value_type = content::hash;
    using diagnostic_type = diagnostic;

    template <class context_type>
    static auto input(context_type& context, const subject_type&) -> coroutine::task<std::tuple<content::hash, content::hash, std::string>> {
        const auto linker = co_await context.read(engine::input::host{std::string{toolchain::linker}});
        co_return std::tuple{content::hash{}, linker, std::string{}};
    }

    template <class context_type>
    static auto run(context_type& context, const subject_type& objects) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        const link_output output{fresh_output(context)};
        const link_output archive{output.path.string() + ".a"};
        std::vector<cas::blob> members(objects.size());
        co_await coroutine::when_all(std::views::iota(0uz, objects.size()) | std::views::transform([&](std::size_t i) -> coroutine::task<> {
                                         members[i] = co_await context.store().get(context.scheduler(), objects[i]);
                                         if (!members[i])
                                             throw std::runtime_error("expected every relocatable link object in the content store");
                                     }));
        const auto error = co_await io::blocking(context.scheduler(), context.pool(), [&] { return compiler::write_archive(archive.path, members); });
        if (!error.empty())
            throw std::runtime_error("expected an archive of the relocatable link objects: " + error);
        const io::command command{.argv = {toolchain::linker, "-r", "-o", output.path.string(), "--whole-archive", archive.path.string()},
                                  .cwd = context.store().local_files().root()};
        co_return co_await finish(context, command, output);
    }
};

struct executable {
    static constexpr std::string_view name = "llvm.link";
};

template <class policy_type> struct linker {
    static constexpr std::string_view name = policy_type::name;
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::vector<content::hash>;
    using value_type = content::hash;
    using diagnostic_type = diagnostic;

    template <class context_type>
    static auto input(context_type& context, const subject_type&) -> coroutine::task<std::tuple<content::hash, content::hash, std::string>> {
        const auto linker = co_await context.read(engine::input::host{std::string{toolchain::linker}});
        const auto driver = co_await context.read(engine::input::host{std::string{toolchain::driver}});
        co_return std::tuple{driver, linker, std::string{toolchain::library}};
    }

    template <class context_type>
    static auto run(context_type& context, const subject_type& objects) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        const auto& files = context.store().local_files();
        const link_output output{fresh_output(context)};
        io::command command{.argv = {toolchain::driver, toolchain::library, std::string{"--ld-path="} + toolchain::linker, "-o", output.path.string()},
                            .cwd = files.root()};
        for (const auto& object : objects)
            command.argv.push_back(files.path(object).string());
        if constexpr (requires { policy_type::extend(context, command.argv); })
            co_await policy_type::extend(context, command.argv);
        co_return co_await finish(context, command, output);
    }
};

using link = linker<executable>;

struct image {
    content::hash object{}, executable{};
};

template <class linker_type, class context_type>
auto link_units(context_type& context, const std::vector<pipeline::backend_unit>& units, const pipeline::entry& from)
    -> coroutine::task<engine::outcome<image, diagnostic>> {
    std::vector<content::hash> objects;
    for (const auto& item : units)
        if (const auto found = item.products.entries.find("object"); found != item.products.entries.end() && !std::ranges::contains(objects, found->second))
            objects.push_back(found->second);
    if (objects.empty())
        co_return {.diagnostics = {{.path = from.path, .severity = semantics::level::error, .message = "nothing to link"}}};
    if (from.mode == pipeline::build_mode::executable) {
        const auto first = objects.front();
        const auto linked = co_await context.template read<linker_type>(std::move(objects));
        if (!linked->value)
            co_return {.diagnostics = linked->diagnostics};
        co_return {.value = image{.object = first, .executable = *linked->value}, .diagnostics = linked->diagnostics};
    }
    if (objects.size() == 1)
        co_return {.value = image{.object = objects.front()}};
    const auto merged = co_await context.template read<assemble>(std::move(objects));
    if (!merged->value)
        co_return {.diagnostics = merged->diagnostics};
    co_return {.value = image{.object = *merged->value}, .diagnostics = merged->diagnostics};
}

using actions = engine::actions<encode, backend, assemble, link>;
}
