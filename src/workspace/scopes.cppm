module workspace;
import std;
import dependencies;

namespace workspaces {
void workspace::update_scopes(std::vector<holding>& held, const change& c) {
    if ((c.kind != change_kind::write && c.kind != change_kind::undo && c.kind != change_kind::redo) || !c.spans)
        return;
    for (const auto& span : c.spans->item)
        std::erase_if(held, [&](const holding& h) { return entity::related(h.scope, span.scope); });
    if (c.kind == change_kind::write && !c.handle.empty())
        for (const auto& span : c.spans->item)
            if (!std::ranges::contains(held, span.scope, &holding::scope))
                held.push_back({span.scope, c.revision});
}

auto workspace::ownership(const entry& file) const -> std::shared_ptr<const std::vector<holding>> {
    return file->values->scopes.demand([&] {
        auto held = std::make_shared<std::vector<holding>>();
        std::vector<std::int64_t> pending{file->revision};
        for (auto base = file->previous; base && base->edits; base = base->previous) {
            if (auto values = base->retained.lock())
                if (auto ready = values->scopes.get()) {
                    *held = *ready;
                    break;
                }
            pending.push_back(base->revision);
        }
        for (auto revision : pending | std::views::reverse)
            update_scopes(*held, change_at(revision));
        return held;
    });
}

auto workspace::advance(scope_claim& claim) -> std::int64_t {
    return engine::evaluate("edit.advance", claim.path, [&]() -> std::int64_t {
        std::vector<std::int64_t> relevant;
        for (auto path = fs::path{claim.path}; !path.empty(); path = path.parent_path())
            touched_after(path.generic_string(), claim.revision, revision(), relevant);
        std::ranges::sort(relevant);
        for (auto rev : relevant) {
            const auto& c = change_at(rev);
            if (c.kind != change_kind::write) {
                if (inside(claim.path, c.path) || (!c.destination.empty() && inside(claim.path, c.destination)))
                    return c.revision;
                continue;
            }
            if (c.path != claim.path)
                continue;
            const auto& changes = footprints(c);
            for (auto& edit : claim.edits) {
                for (const auto& other : changes)
                    if (entity::related(edit.scope, other.scope) || (other.begin < edit.end && edit.begin < other.end))
                        return c.revision;
                const auto first = edit.begin;
                for (const auto& other : changes) {
                    if (other.end > first)
                        continue;
                    auto shift = [&](std::size_t pos) { return pos - (other.end - other.begin) + other.inserted; };
                    edit.begin = shift(edit.begin);
                    edit.end = shift(edit.end);
                }
            }
        }
        claim.revision = revision();
        return 0;
    });
}

auto workspace::acquire_scope(std::shared_ptr<scope_claim> claim) -> std::int64_t {
    if (auto blocked = advance(*claim))
        return blocked;
    std::erase_if(claims_, [](const auto& weak) { return weak.expired(); });
    for (const auto& weak : claims_) {
        auto active = weak.lock();
        if (!active || active->path != claim->path)
            continue;
        auto projected = *active;
        if (advance(projected))
            continue;
        for (const auto& a : projected.edits)
            for (const auto& b : claim->edits)
                if (entity::related(a.scope, b.scope))
                    return busy;
    }
    claims_.push_back(claim);
    return 0;
}

auto workspace::blank(std::string_view path, const holding& h) -> bool {
    const auto document = parsed(snapshot(), path);
    if (h.scope == entity::root)
        return document->text().find_first_not_of(" \t\r\n") == std::string_view::npos;
    return document->fragments(h.scope).empty();
}

auto workspace::held_in(std::string_view path, std::span<const std::string> scopes) -> std::vector<held_scope> {
    std::vector<held_scope> out;
    if (auto file = find(snapshot(), path); file && file->values)
        for (const auto& h : *ownership(file))
            if ((scopes.empty() || std::ranges::any_of(scopes, [&](const auto& scope) { return entity::related(h.scope, scope); })) && !blank(path, h))
                out.push_back(described(path, h));
    return out;
}

auto workspace::held_under(std::string_view path) -> std::vector<held_scope> {
    std::vector<held_scope> out;
    const auto walk = [&](this auto&& self, const entry& item, const std::string& file) -> void {
        if (!item)
            return;
        if (item->directory)
            for (const auto& [name, child] : item->children)
                self(child, file.empty() ? name : file + "/" + name);
        else if (item->values)
            for (const auto& h : *ownership(item))
                if (!blank(file, h))
                    out.push_back(described(file, h));
    };
    walk(find(snapshot(), path), std::string{path});
    return out;
}

auto workspace::held_by(std::string_view handle) -> std::vector<held_scope> {
    auto out = held_under({});
    std::erase_if(out, [&](const held_scope& h) { return h.handle != handle; });
    return out;
}
}
