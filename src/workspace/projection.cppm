module workspace;
import std;

namespace workspaces {
auto workspace::visible_document(const entry& n, std::string_view path) -> std::shared_ptr<const document> {
    if (!n || n->directory)
        not_a_file(path);
    if (!n->edits) {
        if (n->pinned_base)
            return n->facts->derive<document>("edit.document", std::string{path},
                                              [&] { return document::share(path, n->pinned_base, content::hash_of(*n->pinned_base)); });
        return source_store::stamped<true>(n->backing).visible(path);
    }
    return n->values->visible.demand([&] { return std::make_shared<const document>(path, operations_of(*n)); });
}

auto workspace::project_file(const entry& n, std::string_view path, std::optional<std::reference_wrapper<const checked_document>> checked)
    -> std::shared_ptr<const projection> {
    if (!n || n->directory)
        not_a_file(path);
    if (!n->edits)
        return std::make_shared<const projection>(checked ? checked->get().visible : visible_document(n, path));
    return n->values->complete.demand([&] {
        auto visible = visible_document(n, path);
        if (!syntax::supports(path) || (checked ? checked->get().errors.empty() : visible->clean()))
            return std::make_shared<const projection>(std::move(visible));
        const auto buffer = operations_of(*n);
        const auto& runs = *buffer;
        std::map<std::int64_t, std::vector<syntax::byte_range>, std::greater<>> suspects;
        const auto& errors_at = checked ? checked->get().errors : visible->error_ranges();
        for (const auto& range : errors_at) {
            const auto around = visible->scope(range.first, range.second);
            for (const auto& hit : runs.attribute(around.first, around.second))
                if (const auto owner = static_cast<std::int64_t>(hit.id.revision); owner && !std::ranges::contains(suspects[owner], range))
                    suspects[owner].push_back(range);
        }
        auto held = hold();
        const auto active = [&](std::int64_t r) { return this->active(r, n->revision); };
        projection result{std::move(visible)};
        std::set<std::int64_t> filtered;
        for (const auto& [suspect, errors] : suspects) {
            if (filtered.contains(suspect) || !active(suspect))
                continue;
            auto without = filtered;
            for (std::vector<std::int64_t> pending{suspect}; !pending.empty();) {
                const auto write = pending.back();
                pending.pop_back();
                if (without.insert(write).second)
                    pending.append_range(blocking(write, false, active));
            }
            held.unlock();
            auto pieces = runs.visible([&](const run_id& id) { return without.contains(static_cast<std::int64_t>(id.revision)); });
            const auto [start, before_end, after_end] = crdt::changed_range(result.document->text(), pieces->text());
            const syntax::replacement edit{start, before_end, pieces->text().substr(start, after_end - start)};
            const auto shift = static_cast<std::ptrdiff_t>(after_end) - static_cast<std::ptrdiff_t>(before_end);
            auto candidate = std::make_shared<const document>(*result.document, std::move(pieces), std::span{&edit, 1});
            const auto with = result.document->scope(start, before_end), lacking = candidate->scope(start, after_end);
            const auto first = std::min(with.first, lacking.first);
            const auto last = std::max(with.second, static_cast<std::size_t>(static_cast<std::ptrdiff_t>(lacking.second) - shift));
            const auto improves = result.document->errors_within(first, last) >
                                  candidate->errors_within(first, static_cast<std::size_t>(static_cast<std::ptrdiff_t>(last) + shift));
            held.lock();
            if (!improves)
                continue;
            for (const auto write : without)
                if (!filtered.contains(write))
                    result.filtered.push_back({write, suspect, errors});
            filtered = std::move(without);
            result.document = std::move(candidate);
            if (result.document->clean())
                break;
        }
        return std::make_shared<const projection>(std::move(result));
    });
}

auto workspace::incomplete(const projection& view, std::string_view handle) const -> std::vector<incomplete_write> {
    std::vector<incomplete_write> mine;
    for (const auto& write : view.filtered)
        if (!handle.empty() && change_at(write.revision).handle == handle)
            mine.push_back(write);
    return mine;
}
}
