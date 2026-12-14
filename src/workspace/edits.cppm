module workspace;
import std;
import dependencies;

namespace workspaces {
auto workspace::write(access& held, std::string_view path, std::span<const syntax::replacement> edits, const author& by) -> std::shared_ptr<const document> {
    content::checked_path(path);
    const auto observed = revision();
    const auto old = find(snapshot(), path);
    if (old && old->directory)
        throw std::invalid_argument(std::format("expected {} not to be a directory", path));
    std::optional<base_blob> pin;
    std::shared_ptr<const std::string> pinned;
    auto base = old && !old->edits ? base_of(old, path) : nullptr;
    if (old && !old->edits && !base && !old->backing.empty())
        pin = base_blob{journal_, pin_key_for(old, path), {}};
    held.unlock();
    auto previous = engine::evaluate("edit.before", path, [&]() -> std::shared_ptr<const document> {
        if (!old)
            return std::make_shared<document>(path, "");
        if (base && !old->pinned_base)
            return document::share(path, base, content::hash_of(*base));
        return visible_document(old, path);
    });
    const bool same = old && std::ranges::all_of(edits, [&](const auto& e) { return previous->text().substr(e.start, e.end - e.start) == e.text; });
    std::vector<scope_edit> spans;
    if (!same) {
        for (const auto& e : edits)
            spans.push_back({e.start, e.end, e.text.size(), previous->placed(e.start, e.end)});
        if (pin) {
            pinned = previous->bytes();
            pin->digest = previous->digest().str();
            engine::evaluate("edit.pin", pin->path, [&] { objects_.save(previous->digest(), *pinned); });
        }
    }
    held.lock();
    const auto before = revision();
    if (observed != before) {
        if (!old && find(snapshot(), path))
            return {};
        for (auto part = fs::path{path}; !part.empty(); part = part.parent_path()) {
            const auto at = touches_.find(part.generic_string());
            if (at != touches_.end() && !at->second.empty() && at->second.back() > observed)
                return {};
        }
    }
    if (same) {
        held.commit(revision());
        return previous;
    }
    change c{before + 1, change_kind::write, std::string{path}, {}, sql::encoded{std::make_shared<operations>()}, by.handle, by.prompt, now()};
    auto prior = old && old->values ? old->values->predecessor : nullptr;
    auto values = std::make_shared<edit_values>(c.revision);
    values->predecessor = previous;
    values->operations.demand([&] {
        operation(c.revision);
        crdt::text_buffer<run_id> runs;
        if (old && old->edits)
            runs = crdt::text_buffer<run_id>{*operations_of(*old)};
        else if (!previous->text().empty())
            runs.insert({}, {}, std::string{previous->text()});
        auto& ops = *c.edit->item;
        for (const auto& e : edits) {
            engine::evaluate("edit.replacement", std::format("{}@{}#{}", journal_, c.revision, ops.size()), [&] {
                auto op = runs.replacement(run_id{static_cast<std::uint64_t>(c.revision), replica_, ops.size()}, e.start, e.end, std::string{e.text});
                runs.apply(op);
                ops.push_back(std::move(op));
            });
        }
        return std::make_shared<const crdt::text_buffer<run_id>>(std::move(runs));
    });
    auto next = values->visible.demand([&] {
        const auto state = values->operations.get();
        return prior && state->equals(prior->text()) ? std::move(prior) : std::make_shared<const document>(previous, state, c.edit->item, edits);
    });
    const bool created = !old && !has_tombstone(snapshot(), path) && !pinned_bases_.contains(path) && !created_empty_.contains(path);
    if (!pin && created)
        pin = base_blob{journal_, std::string{path}, {}};
    c.journal = journal_;
    c.spans = sql::encoded{std::move(spans)};
    auto tree = transition(c, std::move(values), pinned);
    adopt(std::move(c), std::move(tree));
    held.commit(before, pin ? std::span<const base_blob>{&*pin, 1} : std::span<const base_blob>{});
    if (pinned)
        pinned_bases_.emplace(pin->path, pinned);
    if (created)
        created_empty_.emplace(path);
    return next;
}

auto workspace::toggle(std::int64_t write, bool activate, const author& by) -> std::string {
    if (write < 1 || write > revision() || change_at(write).kind != change_kind::write)
        throw std::invalid_argument(std::format("expected @{} to be a write", write));
    const auto wanted = change_at(write);
    if (active(write) == activate)
        throw std::invalid_argument(std::format("expected @{} not to be {} already", write, activate ? "active" : "undone"));
    const auto path = wanted.path;
    const auto old = find(snapshot(), path);
    bool reached = false;
    for (auto at = old; at && !reached; at = at->previous)
        reached = at->revision == write;
    if (!reached)
        throw std::invalid_argument(std::format("expected {}, written by @{}, not to be moved or removed since", path, write));
    auto involved = blocking(write, activate, [&](std::int64_t r) { return active(r); });
    if (!involved.empty()) {
        std::string list;
        for (const auto r : involved)
            list += std::format("{}@{}", list.empty() ? "" : ", ", r);
        throw dependency_conflict(activate ? std::format("expected the writes @{} builds on to be active: {}", write, list)
                                           : std::format("expected no active writes to build on @{}: {}", write, list),
                                  std::move(involved));
    }
    const auto before = visible_document(old, path);
    change c{revision() + 1, activate ? change_kind::redo : change_kind::undo, path, {}, wanted.edit, by.handle, by.prompt, now()};
    c.target = write;
    auto values = std::make_shared<edit_values>(c.revision);
    values->operations.demand([&] {
        operation(c.revision);
        change_at(write);
        auto runs = *operations_of(*old);
        if (activate)
            for (const auto& op : *c.edit->item)
                runs.apply(op);
        else
            for (const auto& op : *c.edit->item | std::views::reverse)
                runs.revert(op);
        return std::make_shared<const crdt::text_buffer<run_id>>(std::move(runs));
    });
    auto after = values->visible.demand([&] { return std::make_shared<const document>(path, values->operations.get()); });
    const auto [start, old_end, new_end] = crdt::changed_range(before->text(), after->text());
    c.spans = sql::encoded{std::vector<scope_edit>{{start, old_end, new_end - start, before->placed(start, old_end)}}};
    publish(std::move(c), std::move(values));
    return path;
}

auto workspace::toggle_range(std::span<const std::int64_t> targets, bool activate, const author& by) -> std::vector<std::string> {
    std::vector<std::string> paths;
    paths.reserve(targets.size());
    for (const auto write : targets)
        paths.push_back(engine::evaluate(activate ? "edit.restore" : "edit.retract", std::to_string(write), [&] { return toggle(write, activate, by); }));
    return paths;
}

void workspace::remove(std::string_view path, const author& by) {
    content::checked_path(path);
    if (!find(snapshot(), path))
        throw std::invalid_argument(std::format("expected {} to exist", path));
    publish({revision() + 1, change_kind::remove, std::string{path}, {}, {}, by.handle, by.prompt, now()});
}

void workspace::move(std::string_view from, std::string_view to, const author& by) {
    content::checked_path(from);
    content::checked_path(to);
    const auto src = find(snapshot(), from);
    if (!src)
        throw std::invalid_argument(std::format("expected {} to exist", from));
    if (from == to)
        return;
    if (inside(fs::path{to}, fs::path{from}) || inside(fs::path{from}, fs::path{to}))
        throw std::invalid_argument(std::format("expected {} and {} not to contain each other", from, to));
    if (const auto dst = find(snapshot(), to); dst && (dst->directory != src->directory || (dst->directory && !names(dst).empty())))
        throw std::invalid_argument(std::format("expected {} to be absent or replaceable by {}", to, from));
    publish({revision() + 1, change_kind::move, std::string{from}, std::string{to}, {}, by.handle, by.prompt, now()});
}
}
