module;
#include <sqlite3.h>
module engine;
import :state;
import std;
import number;
import constants;
import mnemonic;
import selector;
import content;
import codec;
import kernel;
import durability;
import archive;
import json;
import nodestore;
import difference;

namespace nodes {
using namespace persistence;

static auto stored_strings(const std::string& text) -> std::vector<std::string> {
    auto parsed = json::read<std::vector<std::string>>(text);
    if (!parsed)
        fail(nodes::code::storage_failure, "stored string array is unreadable");
    return std::move(*parsed);
}

void local_node::impl::require_project_history(const std::vector<std::string>& frontier) {
    ensure_kernel();
    // A revision of any direction stays readable: a handle names the revision it read without naming its direction.
    auto known = head.value();
    for (auto& [_, added] : direction_heads())
        known.insert(known.end(), added.begin(), added.end());
    if (std::ranges::any_of(frontier, [&](const auto& event) { return !source.includes(known, event); }))
        fail("stale_frontier", "the revision is outside this project history");
}

auto local_node::impl::direction_head(std::string_view name) -> std::optional<std::vector<std::string>> {
    statement row{*db, "SELECT frontier_json FROM directions WHERE name=?1"};
    row.text(1, name);
    if (!row.next())
        return std::nullopt;
    return stored_strings(row.data(0));
}

auto local_node::impl::direction_heads() -> std::map<std::string, std::vector<std::string>, std::less<>> {
    std::map<std::string, std::vector<std::string>, std::less<>> out;
    statement rows{*db, "SELECT name,frontier_json FROM directions"};
    while (rows.next())
        out.emplace(rows.data(0), stored_strings(rows.data(1)));
    return out;
}

auto local_node::impl::session_direction(std::string_view session) -> std::string {
    if (session.empty())
        return {};
    const auto saved = coordination("session-name:" + std::string{session});
    if (!saved)
        return {};
    const auto& fields = saved->object();
    const auto found = fields.find("direction");
    return found == fields.end() ? std::string{} : found->second.text();
}

auto local_node::impl::contribution_direction(const std::string& id) -> std::string {
    const auto saved = coordination("receipt-direction:" + id);
    return saved ? saved->at("name").text() : std::string{};
}

auto local_node::impl::requested_direction(const node_request& in) -> std::string {
    if (!in.worldline.empty() && in.worldline != "main")
        return in.worldline;
    return session_direction(in.session);
}

void local_node::impl::enter_direction(std::string name) {
    if (name.empty())
        return;
    if (!direction_head(name))
        fail("not_found", "no direction named " + name);
    direction = std::move(name);
    main_head = head;
    join_direction();
}

void local_node::impl::join_direction() {
    if (direction.empty() || !head)
        return;
    auto added = direction_head(direction);
    if (!added)
        fail("not_found", "no direction named " + direction);
    ensure_kernel();
    auto joined = *head;
    joined.insert(joined.end(), added->begin(), added->end());
    head = source.frontier(std::move(joined));
}

// Every direction's current state, the main line joined with it, keeps a revision number, so a handle on it can name what it read.
void local_node::impl::number_directions() {
    if (!head)
        return;
    ensure_kernel();
    for (auto& [name, added] : direction_heads()) {
        auto joined = *head;
        joined.insert(joined.end(), added.begin(), added.end());
        joined = source.frontier(std::move(joined));
        const auto id = version(joined);
        if (!revision_label(id).empty())
            continue;
        record_revision(id, joined, *source.projection(joined), version(*head));
        name_revision(id);
    }
}

void local_node::impl::leave_direction() {
    if (direction.empty())
        return;
    head = std::move(main_head);
    main_head.reset();
    direction.clear();
}

// The path prefix an undo or redo narrows its selection to.
static auto selected_path(const node_request& in) -> std::string_view {
    const auto& scope = in.contributions.history_scope;
    return scope && scope->path_prefix ? std::string_view{*scope->path_prefix} : std::string_view{};
}

auto local_node::impl::fork(const node_request& in) -> node_reply {
    const auto& name = in.target;
    if (const auto refusal = selector::direction_refusal(name))
        fail("invalid_argument", std::string{*refusal});
    transaction tx{*db};
    refresh_external();
    if (direction_head(name))
        fail("name_conflict", "a direction named " + name + " already exists");
    std::vector<std::string> start;
    if (const auto& from = in.contributions.select; !from.empty()) {
        auto added = direction_head(from);
        if (!added)
            fail("not_found", "no direction named " + from + "; a direction starts from another direction or from main");
        start = std::move(*added);
    }
    statement insert{*db, "INSERT INTO directions(name,frontier_json) VALUES(?1,?2)"};
    insert.text(1, name);
    insert.text(2, json::write(start));
    insert.next();
    use_direction(name, clock_now(), in.session_idle ? in.session_idle : constants::session_idle_seconds);
    number_directions();
    tx.commit();
    auto out = identity();
    out.worldline = name;
    out.frontier = start;
    return out;
}

void local_node::impl::expand_writes(node_request& in) {
    if (std::ranges::none_of(in.edits, [](const auto& change) { return change.kind == edit_kind::write; }))
        return;
    std::map<std::string_view, std::size_t> counts;
    for (const auto& change : in.edits)
        if (change.kind != edit_kind::mode)
            ++counts[change.path];
    const auto observed = source.projection(in.expected);
    std::vector<edit> expanded;
    for (const auto& change : in.edits) {
        if (change.kind != edit_kind::write) {
            expanded.push_back(change);
            continue;
        }
        if (counts.at(change.path) != 1)
            fail("invalid_argument", "write must be the only change to " + change.path + " in the batch");
        const auto& path = change.path;
        const auto& file = observed->path(path);
        if (file.kind != content::kind::text)
            fail("invalid_argument", path + " is not a text file in the observed revision");
        for (const auto& range : difference::text_edits(file.content(), change.text)) {
            edit part = change;
            part.kind = edit_kind::edit;
            part.offset = range.offset;
            part.count = range.count;
            part.text = range.replacement;
            expanded.push_back(std::move(part));
        }
    }
    in.edits = std::move(expanded);
}

auto local_node::impl::effects(const node_request& in, const std::vector<std::string>& heads) -> value::array {
    auto state_owner = source.projection(heads);
    const auto& state = *state_owner;
    value::array effects;
    auto property = [&](std::string file, std::string type, value v) {
        effects.emplace_back(value::map{{"file", std::move(file)}, {"type", std::move(type)}, {"value", std::move(v)}});
    };
    auto insert = [&](const std::string& file, element left, element right, const std::string& text, bool merge_at_anchor = false) {
        if (text.empty())
            return;
        value::map effect{{"file", file}, {"left", left.encoded()}, {"right", right.encoded()}, {"text", text}, {"type", "insert"}};
        if (merge_at_anchor)
            effect["merge_at_anchor"] = true;
        effects.emplace_back(std::move(effect));
    };
    auto erase = [&](const source_file& file, std::uint64_t offset, std::uint64_t count) {
        value::array selected;
        for (auto& f : file.span(offset, count))
            selected.push_back(value::map{{"count", f.count}, {"first", f.first}, {"run", f.run}});
        if (selected.size() > codec::collection_limit)
            fail(nodes::code::resource_limit, "deletion target collection limit");
        if (!selected.empty())
            effects.emplace_back(value::map{{"file", file.id}, {"targets", std::move(selected)}, {"type", "erase"}});
    };
    if (in.action == "reverse" || in.action == "redo") {
        const bool desired = in.action == "redo";
        std::vector<std::string> targets;
        if (in.contributions.select.empty()) {
            if (!source.includes(heads, in.target))
                fail("not_found", "the contribution is outside the observed revision");
            targets.push_back(in.target);
        } else
            targets = selection(in.contributions.select, heads, in.session, selected_path(in));
        // A contribution's own changes; a contribution that reversed others has none of its own, and redoing it restores the changes it
        // reversed.
        std::vector<std::string> selected;
        for (const auto& id : targets) {
            const auto& target = get(id, "batch");
            if (target.at("tool").text() == "source.reverse/1") {
                if (desired)
                    std::ranges::copy(kernel::compensated_selections(target.at("effects")), std::back_inserter(selected));
            } else
                std::ranges::copy(source.effect_ids(id), std::back_inserter(selected));
        }
        selected = vector_set(std::move(selected));
        const auto locate_files = [&](const std::string& contribution, std::vector<source_excerpt>& locations,
                                      std::set<std::pair<std::string, std::string>>& shown, const std::vector<std::string>& files) {
            const auto label = selection_label(contribution);
            for (const auto& id : files) {
                const auto found = state.files.find(id);
                const auto hidden = state.hidden.find(id);
                const auto path = found != state.files.end() ? found->second->path : hidden != state.hidden.end() ? hidden->second->path : std::string{};
                if (shown.emplace(label, path).second)
                    locations.push_back({.range = {.path = path}, .type = "dependency", .contribution = label});
            }
            if (files.empty() && shown.emplace(label, "").second)
                locations.push_back({.type = "dependency", .contribution = label});
        };
        if (adopt_base) {
            // Contributions that come along with the adopted ones but were not selected stay off in this projection.
            std::vector<std::string> left_out;
            for (const auto& [number, event] : source.numbered_contributions(heads)) {
                const std::string id{event};
                if (source.includes(*adopt_base, id) || std::ranges::contains(targets, id))
                    continue;
                for (auto& effect : source.effect_ids(id))
                    if (source.active(heads, effect))
                        left_out.push_back(std::move(effect));
            }
            left_out = vector_set(std::move(left_out));
            if (const auto missing = source.missing_dependencies(heads, selected, {left_out.begin(), left_out.end()}); !missing.empty()) {
                std::vector<source_excerpt> locations;
                std::set<std::pair<std::string, std::string>> shown;
                for (const auto& id : missing)
                    locate_files(id, locations, shown, {});
                refuse_edit("dependency_conflict", "This selection depends on contributions that are not selected. Select them too.", in, heads,
                            std::move(locations), {});
            }
            std::erase_if(selected, [&](const auto& id) { return source.active(heads, id); });
            if (!left_out.empty())
                effects.emplace_back(value::map{{"selections", strings(left_out)}, {"type", "activate"}, {"value", false}});
            if (!selected.empty())
                effects.emplace_back(value::map{{"selections", strings(selected)}, {"type", "activate"}, {"value", true}});
            return effects;
        }
        const auto pending = std::ranges::count_if(selected, [&](const auto& id) { return source.active(heads, id) != desired; });
        if (selected.empty())
            fail("invalid_argument", "the selection has no reversible changes");
        if (pending == 0)
            fail(nodes::code::source_conflict, desired ? "the selection is already active" : "the selection was already reversed");
        std::erase_if(selected, [&](const auto& id) { return source.active(heads, id) == desired; });
        if (desired) {
            // Redo only what stands on active text: a contribution that wrote into text another, inactive contribution inserted needs
            // that one selected too.
            if (const auto missing = source.missing_dependencies(heads, selected); !missing.empty()) {
                std::vector<source_excerpt> locations;
                std::set<std::pair<std::string, std::string>> shown;
                for (const auto& id : missing)
                    locate_files(id, locations, shown, {});
                refuse_edit("dependency_conflict", "This selection depends on inactive contributions. Select them too.", in, heads, std::move(locations), {});
            }
        } else {
            auto dependencies = source.compensation_dependency_records(heads, selected);
            if (in.contributions.include_dependents) {
                while (!dependencies.empty()) {
                    for (const auto& dependent : dependencies) {
                        const auto active = source.effect_ids(dependent.contribution);
                        for (const auto& effect : active)
                            if (source.active(heads, effect))
                                selected.push_back(effect);
                    }
                    selected = vector_set(std::move(selected));
                    dependencies = source.compensation_dependency_records(heads, selected);
                }
            } else if (std::ranges::any_of(dependencies, [&](const auto& dependency) { return !std::ranges::contains(in.decisions, dependency.conflict); })) {
                std::vector<source_excerpt> locations;
                std::vector<std::string> conflicts;
                std::set<std::pair<std::string, std::string>> shown;
                for (const auto& dependency : source.compensation_dependency_records<true>(heads, selected)) {
                    conflicts.push_back(dependency.conflict);
                    locate_files(dependency.contribution, locations, shown, dependency.files);
                }
                refuse_edit("dependency_conflict", "This selection has active dependents. Undo them first or select them too.", in, heads, std::move(locations),
                            vector_set(std::move(conflicts)));
            }
        }
        effects.emplace_back(value::map{{"selections", strings(selected)}, {"type", "activate"}, {"value", desired}});
    }
    if (!in.decisions.empty()) {
        auto conflicts = state.conflicts;
        if ((in.action == "reverse" || in.action == "resolve") && !in.target.empty()) {
            auto forecast = source.compensation_dependencies(heads, source.effect_ids(in.target));
            conflicts.insert(conflicts.end(), forecast.begin(), forecast.end());
        }
        for (auto& id : in.decisions)
            if (std::ranges::find(conflicts, id) == conflicts.end())
                fail(nodes::code::source_conflict, "resolution names an unobserved conflict");
        effects.emplace_back(value::map{{"selections", strings(vector_set(in.decisions))}, {"type", "resolve"}, {"value", true}});
    }
    if (in.action == "resolve" && !in.target.empty()) {
        if (!source.includes(heads, in.target))
            fail(nodes::code::invalid_record, "compensation target is outside selected history");
        if (!in.activation)
            fail(nodes::code::invalid_record, "activation resolution requires an explicit choice");
        effects.emplace_back(value::map{{"selections", strings(source.effect_ids(in.target))}, {"type", "activate"}, {"value", *in.activation}});
    }
    std::size_t created = 0;
    std::set<std::string, std::less<>> touched, modes, replaced;
    std::vector<std::reference_wrapper<const nodes::edit>> ordered_edits;
    ordered_edits.reserve(in.edits.size());
    // A file is placed only on a path that is free once the batch is done: one this batch empties, or one nobody holds.
    std::set<std::string, std::less<>> freed, placed;
    for (const auto& e : in.edits) {
        if (!e.document.empty() && e.kind != nodes::edit_kind::edit && e.kind != nodes::edit_kind::binary)
            fail(nodes::code::invalid_record, "only a content change names a file identity");
        if (e.kind != nodes::edit_kind::edit)
            ordered_edits.push_back(std::cref(e));
        if (e.kind == nodes::edit_kind::remove || e.kind == nodes::edit_kind::move)
            freed.insert(e.path);
        else if (e.kind == nodes::edit_kind::directory_move)
            for (auto it = state.paths.lower_bound(e.path + "/"); it != state.paths.end() && it->first.starts_with(e.path + "/"); ++it)
                freed.insert(it->first);
    }
    const auto text_begin = ordered_edits.size();
    for (const auto& edit : in.edits | std::views::reverse)
        if (edit.kind == nodes::edit_kind::edit)
            ordered_edits.push_back(std::cref(edit));
    // RGA visits later effects first at the same anchor. Emit the replacement before inserts at its start,
    // and emit coincident inserts in reverse request order so their projected text follows request order.
    std::ranges::stable_sort(std::span{ordered_edits}.subspan(text_begin), {},
                             [](const nodes::edit& edit) { return std::tuple{std::string_view{edit.path}, edit.offset, edit.count == 0}; });
    auto claim = [&](const std::string& path) {
        for (const auto& held : overlapping_paths(state.paths, path))
            if (!state.paths.find(held)->second->empty() && !freed.contains(held))
                fail(nodes::code::source_conflict, path + " overlaps " + held);
        for (const auto& held : overlapping_paths(placed, path))
            fail(nodes::code::source_conflict, path + " overlaps " + held);
        placed.insert(path);
    };
    std::string_view previous_path;
    std::uint64_t previous_begin = 0, previous_end = 0;
    for (const nodes::edit& e : ordered_edits) {
        checked_path(e.path);
        // A mode change combines with a content change of the same file; every other kind stands alone on its path.
        auto alone = [&] {
            if (!touched.insert(e.path).second)
                fail(nodes::code::invalid_record, "multiple edits of one path require separate observed batches");
        };
        if (e.kind == nodes::edit_kind::edit) {
            if (touched.contains(e.path))
                fail(nodes::code::invalid_record, "multiple edits of one path require separate observed batches");
        } else if (e.kind == nodes::edit_kind::mode) {
            if (!modes.insert(e.path).second || (touched.contains(e.path) && !replaced.contains(e.path)))
                fail(nodes::code::invalid_record, "multiple edits of one path require separate observed batches");
        } else if (e.kind == nodes::edit_kind::binary) {
            alone();
            replaced.insert(e.path);
        } else {
            if (modes.contains(e.path))
                fail(nodes::code::invalid_record, "multiple edits of one path require separate observed batches");
            alone();
        }
        if (e.kind == nodes::edit_kind::create || e.kind == nodes::edit_kind::binary_create) {
            claim(e.path);
            auto file = writer + ":" + in.operation + ":file:" + std::to_string(created++);
            property(file, "path", e.path);
            property(file, "presence", true);
            property(file, "mode", e.executable);
            if (e.kind == nodes::edit_kind::binary_create)
                property(file, "binary", digest_of(unhex(e.text)));
            else
                insert(file, {}, {}, e.text);
            continue;
        }
        if (e.kind == nodes::edit_kind::directory_move) {
            checked_path(e.target);
            bool found = false;
            std::vector<std::pair<std::string, std::string>> moved;
            auto prefix = e.path + "/";
            for (auto it = state.paths.lower_bound(prefix); it != state.paths.end() && it->first.starts_with(prefix); ++it)
                for (auto& id : *it->second)
                    moved.emplace_back(id, it->first);
            std::ranges::sort(moved);
            for (auto& [id, path] : moved) {
                auto destination = e.target + path.substr(e.path.size());
                claim(destination);
                property(id, "path", destination);
                found = true;
            }
            if (!found)
                fail(nodes::code::invalid_record, "directory has no source files");
            continue;
        }
        const auto& selected = [&]() -> const source_file& {
            if (e.document.empty())
                return state.path(e.path);
            if (const auto visible = state.files.find(e.document); visible != state.files.end())
                return *visible->second;
            if (const auto hidden = state.hidden.find(e.document); hidden != state.hidden.end())
                return *hidden->second;
            fail(nodes::code::invalid_record, "unknown selected file identity");
        }();
        // The manifest stores content. Character edits also need the original runs.
        const auto materialized =
            e.kind == nodes::edit_kind::edit && !selected.fragments_ready ? source.materialize(selected.id, heads) : std::shared_ptr<const source_file>{};
        const auto& file = materialized ? *materialized : selected;
        if (e.kind == nodes::edit_kind::move) {
            checked_path(e.target);
            // A move never replaces a file; a concurrent move onto one path stays a recorded path conflict.
            claim(e.target);
            property(file.id, "path", e.target);
        } else if (e.kind == nodes::edit_kind::remove)
            property(file.id, "presence", false);
        else if (e.kind == nodes::edit_kind::mode)
            property(file.id, "mode", e.executable);
        else if (e.kind == nodes::edit_kind::binary) {
            if (file.kind != content::kind::binary)
                fail(nodes::code::invalid_record, "binary replacement requires a binary document");
            property(file.id, "binary", digest_of(unhex(e.text)));
        } else if (e.kind == nodes::edit_kind::edit) {
            if (file.kind != content::kind::text)
                fail(nodes::code::invalid_record, "text edit requires a text document");
            const auto offset = e.offset, count = e.count;
            if (offset > file.size() || count > file.size() - offset)
                fail(nodes::code::invalid_record, "text edit outside observed source");
            if (previous_path != e.path) {
                previous_path = e.path;
                previous_begin = previous_end = 0;
            }
            if (offset < previous_end && previous_begin < offset + count)
                fail(nodes::code::invalid_record, "overlapping edits of one path require separate observed batches");
            if (count) {
                previous_begin = offset;
                previous_end = offset + count;
            }
            auto left = offset ? file.at(offset - 1) : element{};
            auto right = offset + count < file.size() ? file.at(offset + count) : element{};
            erase(file, offset, count);
            insert(file.id, left, right, e.text, merges_at_anchor(file, e));
        } else
            fail(nodes::code::invalid_record, "unsupported source edit kind");
    }
    return effects;
}

auto local_node::impl::publish(const node_request& given) -> node_reply {
    auto in = given;
    auto declared_tool = tool_name(in.tool, in.action);
    if (!content::is_hash(in.operation))
        fail(nodes::code::invalid_record, "operation ID must be 32-byte lowercase hex");
    if (!in.operation_input.empty() && !content::is_hash(in.operation_input))
        fail(nodes::code::invalid_record, "operation input must be a digest");
    if (in.mail || in.refusal || in.end_reason || in.after || !in.genesis_nonce.empty() || !in.parts.empty() || !in.configuration.empty() ||
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        !in.environment.empty() || in.force || !in.revision.empty() || in.max_bytes != 1024 * 1024 || in.limit != 100)
        fail(nodes::code::invalid_record, "source publication contains fields for another operation");
    if (in.activation && in.action != "resolve")
        fail(nodes::code::invalid_record, "activation choices belong to conflict resolution");
    if (in.contributions.include_dependents && in.action != "reverse")
        fail("invalid_argument", "include_dependents belongs to reverse");
    if (!in.source.empty())
        fail(nodes::code::invalid_record, "publish against the observed revision");
    if (!in.target.empty() && in.action != "reverse" && in.action != "redo" && in.action != "resolve")
        fail(nodes::code::invalid_record, "unexpected compensation target");
    if (in.action == "resolve" && !in.target.empty() && in.decisions.empty())
        fail(nodes::code::source_conflict, "activation resolution requires observed conflict decisions");
    auto request_digest = digest_of(codec::encode(request_body(in, project)));
    const auto& operation_input = in.operation_input.empty() ? request_digest : in.operation_input;
    if (auto result = retry(in, operation_input))
        return std::move(*result);
    if (!content::is_hash(in.owner))
        fail(nodes::code::invalid_record, "source publication requires an explicit writer identity");
    if (in.owner != writer)
        fail(nodes::code::outcome_unknown, "publication names another writer and its result is unavailable");
    interrupt_at("before_transaction");
    transaction tx{*db};
    refresh_external();
    if (auto result = retry(in, operation_input))
        return std::move(*result);
    ensure_kernel();
    dirty = true;
    // An agent write holds the scopes it edits for its handle. A sessionless publication never touches a session.
    if (in.hold && (in.action == "apply" || in.action == "reverse" || in.action == "redo"))
        in.session = writing_session(in);
    else
        in.hold = false;
    const auto prior = head.value();
    if ((in.expected.empty() && !prior.empty()) || in.expected != source.frontier(in.expected) ||
        std::ranges::any_of(in.expected, [&](const auto& event) { return !source.includes(prior, event); }))
        fail("stale_frontier", "expected source frontier is not part of this project history");
    check_read_set(in, prior, read_check::files);
    expand_writes(in);
    if (in.action == "reverse" || in.action == "redo")
        in.target = resolve_contribution(in.target);
    check_scope_locks(in, prior);
    check_read_set(in, prior, read_check::text);
    check_contracts(in, prior);
    const auto result_id = blob(in.result);
    std::vector<std::string> required;
    for (const auto& edit : in.edits)
        if (edit.kind == nodes::edit_kind::binary || edit.kind == nodes::edit_kind::binary_create)
            required.push_back(blob(unhex(edit.text)));
    // Redoing contributions this projection does not include adopts them: the batch descends from them, and their unselected
    // neighbours that come along are switched off.
    adopt_base.reset();
    if (in.action == "redo" && !in.contributions.select.empty()) {
        auto widened = prior;
        for (auto& [name, frontier] : direction_heads())
            std::ranges::copy(frontier, std::back_inserter(widened));
        widened = source.frontier(std::move(widened));
        auto expected = in.expected;
        for (auto& id : selection(in.contributions.select, widened, in.session, selected_path(in)))
            if (!source.includes(prior, id))
                expected.push_back(std::move(id));
        if (expected.size() != in.expected.size()) {
            in.expected = source.frontier(std::move(expected));
            adopt_base = prior;
        }
    }
    auto changes = effects(in, in.expected);
    auto batch = base_body("batch", project);
    batch["author"] = writer;
    batch["caller_operation"] = in.caller_operation;
    batch["dependencies"] = strings(source.dependencies(in.expected, changes, in.dependencies));
    batch["effect_digest"] = effects_digest(changes);
    batch["effects"] = std::move(changes);
    batch["intent"] = in.intent;
    batch["lamport"] = source.clock(in.expected);
    batch["operation"] = in.operation;
    batch["parents"] = strings(in.expected);
    batch["request_digest"] = request_digest;
    batch["required"] = strings(vector_set(std::move(required)));
    batch["result"] = result_id;
    batch["tool"] = declared_tool;
    const auto event = put(std::move(batch));
    auto heads = prior;
    heads.push_back(event);
    heads = source.frontier(std::move(heads));
    const auto projected = source.projection(heads);
    const auto previous = source.projection(prior);
    check_limits(in, *previous, *projected);
    if (in.action == "apply")
        check_concurrent_edits(in, prior, *previous, *projected, event);
    if ((in.action == "reverse" || in.action == "redo") && std::ranges::any_of(projected->conflicts, [&](const auto& conflict) {
            return conflict.starts_with("dependency:") && !std::ranges::contains(previous->conflicts, conflict);
        }))
        fail("dependency_conflict", adopt_base ? "This selection depends on contributions that are not selected. Select them too."
                                               : "A dependency changed after the observed revision. Read the current revision and retry.");
    // Concurrent creates and moves must not silently replace a path created after the observed snapshot.
    if (in.action == "apply") {
        auto now = source.projection(prior);
        auto observed = source.projection(in.expected);
        auto check_destination = [&](const std::string& path) {
            for (const auto& occupied : overlapping_paths(now->paths, path)) {
                auto before = observed->paths.find(occupied);
                for (const auto& id : *now->paths.find(occupied)->second)
                    if (before == observed->paths.end() || !before->second->contains(id))
                        fail(nodes::code::source_conflict, path + " was created since this batch read the source");
            }
        };
        for (auto& e : in.edits) {
            if (e.kind == nodes::edit_kind::create || e.kind == nodes::edit_kind::binary_create)
                check_destination(e.path);
            else if (e.kind == nodes::edit_kind::move)
                check_destination(e.target);
            else if (e.kind == nodes::edit_kind::directory_move) {
                auto prefix = e.path + "/";
                for (auto it = observed->paths.lower_bound(prefix); it != observed->paths.end() && it->first.starts_with(prefix); ++it)
                    check_destination(e.target + it->first.substr(e.path.size()));
            }
        }
    }
    interrupt_at("after_objects");
    const auto receipt_id = commit(in, operation_input, prior, heads, event, result_id);
    save_snapshot();
    auto out = receipt(receipt_id, false);
    interrupt_at("before_commit");
    check_history_locks(in, prior, heads);
    hold_scopes(in, prior, heads, event);
    // A handle has seen every file it creates.
    if (in.action == "apply" && in.hold)
        for (const auto& e : in.edits)
            if (e.kind == nodes::edit_kind::create || e.kind == nodes::edit_kind::binary_create)
                record_observation(in.session, version(heads), *projected, {.range = {e.path}, .whole = true});
    if (in.action == "apply") {
        out.reach = edit_reach(in, heads, event);
        if (out.reach == "declaration_touched" || out.reach == "ffi_boundary_touched")
            remember_contracts(in, heads, event);
    } else if (in.action == "reverse" || in.action == "redo") {
        const auto classification =
            classify_scopes({.action = "scope_classify", .worldline = in.worldline, .revision = version(heads), .target = version(prior)});
        const auto& changed = classification.classification.value();
        out.reach = changed.ffi_boundary_touched ? "ffi_boundary_touched"
                    : !changed.body_only         ? "declaration_touched"
                    : changed.sealed_body_only   ? "body_only"
                                                 : "syntax_body_only";
    }
    if (!out.reach.empty()) {
        statement reach{*db, "UPDATE receipts SET reach=?1 WHERE id=?2"};
        reach.text(1, out.reach);
        reach.text(2, out.receipt);
        reach.next();
    }
    out.coordination.get().session = in.session;
    tx.commit();
    dirty = false;
    interrupt_at("after_commit");
    return out;
}

auto local_node::impl::resolve_revision(const std::string& selection) -> std::string {
    if (selection.empty())
        return selection;
    const std::string_view requested{selection};
    const auto number = requested.starts_with('@') ? requested.substr(1) : std::string_view{};
    const bool numeric = !number.empty() && std::ranges::all_of(number, [](char c) { return c >= '0' && c <= '9'; });
    if (requested == "@head")
        return version(head.value());
    if (numeric) {
        const auto ordinal = util::parse_number<std::uint64_t>(number);
        if (!ordinal || *ordinal > std::numeric_limits<std::int64_t>::max())
            fail(nodes::code::invalid_record, "revision number is outside the supported range");
        statement revision{*db, "SELECT version FROM revision_numbers WHERE number=?1"};
        revision.number(1, *ordinal);
        if (!revision.next())
            fail(nodes::code::invalid_record, "project revision not found");
        return revision.data(0);
    }
    if (requested.starts_with('@'))
        fail(nodes::code::invalid_record, "select a numbered project revision");
    return selection;
}

auto local_node::impl::selected_heads(const std::string& selection) -> std::vector<std::string> {
    if (selection.empty() || selection == "@head")
        return head.value();
    const auto id = resolve_revision(selection);
    // A direction's current state is the main line joined with it, which no write may have numbered yet.
    if (id == version(head.value()))
        return head.value();
    statement revision{*db, "SELECT data FROM revisions WHERE id=?1"};
    revision.text(1, id);
    if (!revision.next())
        fail(nodes::code::invalid_record, "revision not found");
    auto heads = string_list(codec::decode(revision.data(0)).at("frontier"));
    if (version(heads) != id)
        fail(nodes::code::invalid_record, "revision does not identify the selected frontier");
    if (heads != head.value()) {
        ensure_kernel();
        require_project_history(heads);
    }
    return heads;
}

auto local_node::impl::content(const node_request& in) -> node_reply {
    if (in.parts.empty() || in.parts.size() > content_parts)
        fail(nodes::code::resource_limit, "a content request names 1 through 10000 parts");
    ensure_kernel();
    auto heads = selected_heads(in.revision);
    auto state_owner = source.projection(heads);
    std::map<std::string, const source_file*, std::less<>> files;
    for (auto& [id, file] : state_owner->files)
        if (file->present)
            files.emplace(file->digest, file.get());
    auto out = identity();
    out.frontier = heads;
    out.version = version(heads);
    // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
    std::uint64_t budget = 16 * 1024 * 1024;
    for (auto& part : in.parts) {
        auto found = files.find(part.id);
        if (found == files.end())
            fail(nodes::code::missing_objects, "no file of this version has digest " + part.id);
        auto& bytes = found->second->content();
        if (part.offset > bytes.size() || part.total > bytes.size() - part.offset || part.total > budget)
            fail(nodes::code::resource_limit, "content part is outside its file or the reply budget");
        budget -= part.total;
        out.parts.push_back({part.id, part.offset, bytes.size(), hex(std::string_view{bytes}.substr(part.offset, part.total))});
    }
    return out;
}

auto local_node::impl::mail(const node_request& in) -> node_reply {
    auto out = identity();
    auto read_message = [](statement& row) -> nodes::mail_message {
        return {.id = row.number(0), .at = row.number(1), .sender = row.data(2), .recipient = row.data(3), .body = row.data(4), .operation = row.data(5)};
    };
    if (in.action == "mail_list") {
        if (in.target.empty() || in.target.size() > 256 || !in.limit || in.limit > 100)
            fail(nodes::code::invalid_record, "d-mail reads require a recipient and a limit of 1 through 100");
        statement rows{*db, "SELECT id,at,sender,recipient,body,operation FROM dmail WHERE recipient=?1 AND id>?2 ORDER BY id LIMIT ?3"};
        rows.text(1, in.target);
        rows.number(2, in.after);
        rows.number(3, in.limit + 1);
        std::uint64_t bytes = 0;
        while (rows.next()) {
            auto message = read_message(rows);
            // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
            if (out.messages.size() == in.limit || bytes + message.body.size() > 4 * 1024 * 1024) {
                out.truncated = true;
                break;
            }
            bytes += message.body.size();
            out.messages.push_back(std::move(message));
        }
        return out;
    }
    if (!in.mail || in.mail->sender.empty() || !content::is_hash(in.operation))
        fail(nodes::code::invalid_record, "d-mail requires an authenticated sender, operation ID, recipient and body");
    const auto& value = *in.mail;
    // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
    if (value.recipient.empty() || value.recipient.size() > 256 || value.body.empty() || value.body.size() > 1024 * 1024 ||
        value.recipient.find('\0') != std::string::npos || value.body.find('\0') != std::string::npos)
        fail(nodes::code::invalid_record, "d-mail recipient must be 1 through 256 bytes and body 1 byte through 1 MiB of text");
    (void)scalars(value.recipient);
    (void)scalars(value.body);
    transaction tx{*db};
    statement prior{*db, "SELECT id,at,sender,recipient,body,operation FROM dmail WHERE sender=?1 AND operation=?2"};
    prior.text(1, value.sender);
    prior.text(2, in.operation);
    if (prior.next()) {
        auto previous = read_message(prior);
        if (previous.recipient != value.recipient || previous.body != value.body)
            fail(nodes::code::source_conflict, "d-mail operation ID was already used with another message");
        out.messages.push_back(std::move(previous));
        out.replayed = true;
        return out;
    }
    auto at = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    statement insert{*db, "INSERT INTO dmail(at,sender,recipient,body,operation) VALUES(?1,?2,?3,?4,?5)"};
    insert.number(1, at);
    insert.text(2, value.sender);
    insert.text(3, value.recipient);
    insert.text(4, value.body);
    insert.text(5, in.operation);
    insert.next();
    auto id = static_cast<std::uint64_t>(sqlite3_last_insert_rowid(db->handle));
    tx.commit();
    out.messages.push_back({.id = id, .at = at, .sender = value.sender, .recipient = value.recipient, .body = value.body, .operation = in.operation});
    return out;
}

} // namespace nodes
