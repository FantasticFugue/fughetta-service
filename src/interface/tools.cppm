export module tools;
import utility;
import constants;
import std;
import json;
import coroutine;
import async;
import meta;
import mcp;
import markdown;
import configuration;
import principal;
import content;
import durability;
import native;
export import :support;
export import :reading;
export import :editing;

export namespace tools {
struct agent_scope {
    std::string path;
    std::string since;
};
struct agent_view {
    std::string handle;
    std::optional<std::string> parent{};
    std::string worldline;
    std::int64_t last_call_at{};
    std::string last_tool;
    std::vector<std::string> open{};
    std::vector<agent_scope> scopes{};
};
struct agents_view {
    std::vector<agent_view> agents{};
};

inline auto agents_of(services& s, std::string project) -> coroutine::task<agents_view> {
    co_return co_await surface::files::execute(s, "edit.agents", [&s, project = std::move(project)]() -> agents_view {
        agents_view out;
        for (auto& seen : s.present(project)) {
            agent_view agent{.handle = seen.handle,
                             .worldline = seen.worldline,
                             .last_call_at = seen.last_call,
                             .last_tool = std::move(seen.last_tool),
                             .open = std::move(seen.open)};
            if (!seen.parent.empty())
                agent.parent = std::move(seen.parent);
            auto view = s.workspace(project, seen.worldline);
            {
                auto lock = view->hold();
                for (const auto& held : view->held_by(agent.handle)) {
                    const auto document = view->parsed(view->snapshot(), held.scope.module);
                    agent.scopes.push_back({surface::files::scope_label(held.scope, *document), std::format("@{}", held.revision)});
                }
            }
            out.agents.push_back(std::move(agent));
        }
        return out;
    });
}

inline constexpr std::string_view guidance =
    "Use read and grep to inspect files, edit, write, move and remove to change them, "
    "pass the revision shown by read as base_revision when editing. After stale_scope read the latest scope and reconcile the patch. Use "
    "query to see who last wrote a scope.";

using standard = toolbox<surface::read, surface::grep, surface::diagnostics, surface::build, surface::edit, surface::write, surface::move, surface::remove,
                         surface::query, surface::undo, surface::redo, surface::worldlines>;
}
