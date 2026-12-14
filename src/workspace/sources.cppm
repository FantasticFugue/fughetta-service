export module sources;
import std;
import canonical;
import fields;
import kernel;
import content;
export import projectmodel;
import durability;
import syntax;
import coroutine;
import async;
import json;
export import engine;
export import workspace;

export namespace workspaces {
[[noreturn]] inline void absent_source(std::string_view path) { throw std::invalid_argument(std::format("expected source {} to exist", path)); }

inline void sandbox_arguments(io::command& command) {
    auto& args = command.argv;
    auto end = std::ranges::find(args, "--");
    if (end == args.end() || end - args.begin() < 1024)
        return;
    for (auto it = args.begin() + 1; it != end; ++it) {
        command.standard_input.append(*it);
        command.standard_input.push_back('\0');
    }
    args.erase(args.begin() + 1, end);
    args.insert(args.begin() + 1, {"--args", "0"});
}

class world {
public:
    world(std::shared_ptr<workspace> space, execution::thread_pool& pool, std::optional<std::int64_t> revision = {}, std::string observer = {})
        : space_(std::move(space)), pool_(pool) {
        observer_ =
            std::make_shared<const std::string>(observer.empty() ? std::string{} : std::format("{}{}{}", space_->journal(), engine::separator, observer));
        auto held = space_->hold();
        revision_ = revision.value_or(space_->revision());
        tree_ = space_->snapshot(revision_);
        id_ = std::make_shared<const std::string>(std::format("{}@{}:{}", space_->journal(), revision_, ++serial_));
    }

    metrics::admission compilation{};
    engine::dependency_index::ticket interest{};

    auto id() const -> std::string_view { return *id_; }
    auto root() const -> const std::filesystem::path& { return space_->root(); }
    auto client() const -> std::string_view { return *observer_; }
    auto observer() const -> std::string_view { return observing_ ? client() : std::string_view{}; }
    auto unobserved() const -> world {
        auto copy = *this;
        copy.observing_ = false;
        copy.interest = {};
        return copy;
    }
    auto revision() const -> std::int64_t { return revision_; }

    auto incomplete(const std::string& path, std::string_view handle) const -> std::optional<std::vector<incomplete_write>> {
        auto view = complete(path);
        if (!view)
            return std::nullopt;
        return incomplete(*view, handle);
    }

    auto incomplete(const projection& view, std::string_view handle) const -> std::vector<incomplete_write> {
        auto held = space_->hold();
        return space_->incomplete(view, handle);
    }

    auto blame(const std::string& path, std::size_t begin, std::size_t end) const -> std::vector<blame_entry> {
        const auto view = complete(path);
        if (!view)
            not_a_file(path);
        std::set<std::int64_t> filtered;
        for (const auto& write : view->filtered)
            filtered.insert(write.revision);
        auto held = space_->hold();
        return space_->attribute(path, begin, end, revision_, filtered);
    }

    auto complete(const std::string& path) const -> std::shared_ptr<const projection> {
        auto& source = locate(path);
        if (!source.file || source.file->directory)
            return {};
        return project(path, source);
    }

    template <class value> auto projection_cell(const std::string& path, const std::string& key) const -> std::shared_ptr<engine::resident<value>> {
        auto& source = locate(path);
        if (!source.file || source.file->directory)
            return {};
        if (source.external())
            return source.read().facts->parsed.template cell<value>(key);
        return project(path, source)->document->facts.template cell<value>(key);
    }

    template <bool materialize> auto host(const std::filesystem::path& path) const -> hosted_file {
        auto& slot = [&]() -> host_slot& {
            std::lock_guard held(view_->mutex);
            return view_->hosts[path];
        }();
        std::call_once(slot.inspected, [&] {
            slot.status = durability::inspect(path);
            if (slot.status.directory)
                slot.file.digest = "directory";
            else if (slot.status.regular)
                slot.file = source_store::stamped<materialize>(path, slot.status);
        });
        if constexpr (materialize) {
            std::call_once(slot.loaded, [&] {
                if (slot.status.regular && !slot.file.bytes)
                    slot.file.bytes = source_store::stamped<true>(path, slot.status).bytes;
            });
            return slot.file;
        } else
            return {.digest = slot.file.digest};
    }

    auto host_paths() const -> std::size_t {
        std::lock_guard held(view_->mutex);
        return view_->hosts.size();
    }

    auto look(const engine::world_input& given) const -> content::hash {
        namespace input = engine::input;
        return std::visit(
            [&]<class input_type>(const input_type& seen) -> content::hash {
                if constexpr (std::same_as<input_type, input::layout>)
                    return layout({seen.pattern})->digest;
                else if constexpr (std::same_as<input_type, input::host>)
                    return host<false>(seen.path).digest;
                else if constexpr (std::same_as<input_type, input::exists> || std::same_as<input_type, input::directory>) {
                    const auto& file = locate(seen.path).file;
                    if (!file || file->directory != std::same_as<input_type, input::directory>)
                        return {};
                    return file->directory ? content::hash{"directory"} : content::hash{"file"};
                } else {
                    const auto& path = seen.path;
                    auto& source = locate(path);
                    if (!source.file || source.file->directory)
                        return {};
                    if (!syntax::supports(path))
                        throw std::invalid_argument(std::format("expected a declaration grammar for {}", path));
                    const auto compute = [&] {
                        const auto value = project(path, source);
                        if constexpr (std::same_as<input_type, input::module_name>)
                            return content::refer(value->document->modules().provides).blob();
                        else if constexpr (std::same_as<input_type, input::locations>)
                            return value->document->locations();
                        else
                            return content::refer(value->document->slices().get()).blob();
                    };
                    static constexpr std::string_view fact = std::same_as<input_type, input::module_name> ? "module"
                                                             : std::same_as<input_type, input::locations> ? "locations"
                                                                                                          : "declarations";
                    return *edit_graph(path).template derive<content::hash>("edit.fact", std::format("{}:{}", fact, path),
                                                                            [&] { return std::make_shared<const content::hash>(compute()); });
                }
            },
            given);
    }

    auto file(const std::string& path) const -> hosted_file {
        auto& source = locate(path);
        if (!source.file || source.file->directory)
            return {};
        if (source.external())
            return source.read();
        const auto& doc = project(path, source)->document;
        return {doc->digest(), doc->bytes()};
    }

    auto stage(const cas::directory& files, const std::string& path) const -> content::hash {
        auto& source = locate(path);
        if (!source.file || source.file->directory)
            absent_source(path);
        const auto key = digest(path, source);
        files.materialize(key, [&] { return file(path).bytes; });
        return key;
    }

    auto staged(const cas::directory& files, projectmodel::source_set selection) const -> std::shared_ptr<const projectmodel::inputs> {
        auto group = inventory(selection, false);
        for (const auto& [path, key] : group->files)
            files.materialize(key, [&] { return file(path).bytes; });
        return group;
    }

    auto layout(projectmodel::source_set selection = {}) const -> std::shared_ptr<const projectmodel::source_layout> {
        std::call_once(view_->enumerated, [&] {
            auto listing = space_->listing(tree_);
            std::lock_guard lock(view_->mutex);
            std::shared_ptr<directory_snapshot> adjusted;
            for (const auto& [path, source] : view_->sources) {
                const auto at = listing->entries.find(path);
                if ((at == listing->entries.end() && !source.file) ||
                    (at != listing->entries.end() && source.file && source.file->directory == at->second->directory))
                    continue;
                if (!adjusted) {
                    adjusted = std::make_shared<directory_snapshot>();
                    adjusted->entries = listing->entries;
                }
                if (source.file)
                    adjusted->entries[path] = source.file;
                else
                    adjusted->entries.erase(path);
            }
            view_->listing = adjusted ? adjusted : listing;
        });
        return view_->listing->select(selection.pattern);
    }

    auto inputs(projectmodel::source_set selection = {}) const -> std::shared_ptr<const projectmodel::inputs> { return inventory(selection, true); }

    auto edit_graph(const std::string& path) const -> const engine::projections& {
        auto& source = locate(path);
        if (source.file && !source.file->directory) {
            if (source.external())
                return source.read().facts->parsed;
            if (source.file->values)
                return source.file->values->graph;
            if (source.file->facts)
                return *source.file->facts;
        }
        return source.local;
    }
    using operations = std::shared_ptr<const crdt::text_buffer<run_id>>;
    auto runs(const std::string& path) const -> operations {
        const auto& n = locate(path).file;
        return n && n->edits ? workspace::operations_of(*n) : operations{};
    }
    auto visible(const std::string& path, const operations& buffer) const -> std::shared_ptr<const document> {
        auto& source = locate(path);
        if (buffer) {
            auto doc = source.file->values->visible.demand([&] { return std::make_shared<const document>(path, buffer); });
            doc->pieces();
            return doc;
        }
        if (source.external()) {
            const auto& file = source.read();
            return file.visible(path);
        }
        return space_->visible_document(source.file, path);
    }
    auto filtered(const std::string& path, const checked_document& checked) const -> std::shared_ptr<const projection> {
        return project(path, locate(path), std::cref(checked));
    }

private:
    auto inventory(projectmodel::source_set selection, bool pin) const -> std::shared_ptr<const projectmodel::inputs> {
        auto& group = [&]() -> selection_slot& {
            std::lock_guard lock(view_->mutex);
            return view_->groups[std::string{selection.pattern}];
        }();
        std::call_once(group.once, [&] {
            const auto names = layout(selection);
            std::vector<std::reference_wrapper<source_slot>> files;
            files.reserve(names->paths.size());
            {
                std::lock_guard lock(view_->mutex);
                for (const auto& path : names->paths)
                    files.emplace_back(listed(path));
            }
            std::vector<content::hash> digests(files.size());
            pool_.get().parallel_for(files.size(), [&](std::size_t i) {
                auto& source = files[i].get();
                digests[i] = pin && source.external() ? source.read().digest : digest(names->paths[i], source);
            });
            group.inputs = names->materialize(digests);
            if (pin)
                std::call_once(group.pinned, [] {});
        });
        if (pin)
            std::call_once(group.pinned, [&] {
                auto names = layout(selection);
                pool_.get().parallel_for(names->paths.size(), [&](std::size_t i) {
                    auto& source = locate(names->paths[i]);
                    if (source.external())
                        source.read();
                });
            });
        return group.inputs;
    }

    struct source_slot {
        explicit source_slot(entry value) : file(std::move(value)) {}
        entry file;
        engine::projections local;
        std::once_flag loaded, identified;
        content::hash fingerprint;
        hosted_file raw;
        auto external() const -> bool { return !file->edits && !file->pinned_base && !file->backing.empty(); }
        auto read() -> const hosted_file& {
            std::call_once(loaded, [&] {
                auto current = source_store::stamped<true>(file->backing);
                std::call_once(identified, [&] { fingerprint = current.digest; });
                if (fingerprint != current.digest)
                    throw std::runtime_error(std::format("expected {} unchanged during evaluation", file->backing.string()));
                raw = std::move(current);
            });
            return raw;
        }
    };
    struct selection_slot {
        std::once_flag once, pinned;
        std::shared_ptr<const projectmodel::inputs> inputs;
    };
    struct host_slot {
        std::once_flag inspected, loaded;
        durability::file_stamp status;
        hosted_file file;
    };
    struct source_view {
        std::map<std::filesystem::path, host_slot> hosts;
        std::once_flag enumerated;
        std::mutex mutex;
        std::map<std::string, source_slot> sources;
        std::map<std::string, selection_slot> groups;
        std::shared_ptr<const directory_snapshot> listing;
    };
    inline static std::atomic_uint64_t serial_{};
    std::shared_ptr<source_view> view_ = std::make_shared<source_view>();

    auto digest(const std::string& path, source_slot& source) const -> content::hash {
        if (!source.external())
            return project(path, source)->document->digest();
        std::call_once(source.identified, [&] { source.fingerprint = source_store::stamped<false>(source.file->backing, {}, true).digest; });
        return source.fingerprint;
    }

    auto listed(const std::string& path) const -> source_slot& {
        auto file = tree_;
        if (!path.empty()) {
            for (const auto part : std::views::split(std::string_view{path}, '/')) {
                auto it = file->children.find(std::string_view{part.begin(), part.end()});
                if (it == file->children.end()) {
                    auto known = view_->listing->entries.find(path);
                    file = known == view_->listing->entries.end() ? entry{} : known->second;
                    break;
                }
                file = it->second;
                if (!file)
                    break;
            }
        }
        return view_->sources.try_emplace(path, std::move(file)).first->second;
    }

    auto locate(const std::string& path) const -> source_slot& {
        std::lock_guard lock(view_->mutex);
        if (auto it = view_->sources.find(path); it != view_->sources.end())
            return it->second;
        if (view_->listing)
            return listed(path);
        return view_->sources.try_emplace(path, space_->find(tree_, path)).first->second;
    }

    auto project(const std::string& path, source_slot& source, std::optional<std::reference_wrapper<const checked_document>> checked = {}) const
        -> std::shared_ptr<const projection> {
        if (source.file->edits)
            return space_->project_file(source.file, path, checked);
        return edit_graph(path).derive<projection>("edit.base", path, [&] {
            if (!source.external())
                return space_->project_file(source.file, path, checked);
            const auto& file = source.read();
            return std::make_shared<const projection>(checked ? checked->get().visible : file.visible(path));
        });
    }

    std::shared_ptr<workspace> space_;
    std::reference_wrapper<execution::thread_pool> pool_;
    std::shared_ptr<const std::string> observer_;
    bool observing_ = true;
    std::int64_t revision_{};
    entry tree_;
    std::shared_ptr<const std::string> id_;
};

namespace edit {
struct stage {
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using diagnostic_type = std::string;
    static auto place(const world& view, const std::string& path) -> const engine::projections& { return view.edit_graph(path); }
};
struct operations : stage {
    static constexpr std::string_view name = "edit.operations";
    using value_type = world::operations;
    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        if ((co_await context.read(engine::input::exists{path})).empty())
            co_return {.diagnostics = {path + " is not a source"}};
        auto buffer = co_await context.local("edit.replay", path, [&] { return context.world().runs(path); });
        co_return {.value = std::move(buffer)};
    }
};
struct visible : stage {
    static constexpr std::string_view name = "edit.visible";
    using value_type = std::shared_ptr<const document>;
    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto state = co_await context.template read<operations>(path);
        if (!state->value)
            co_return {.diagnostics = state->diagnostics};
        auto doc = co_await context.local("edit.materialize", path, [&] { return context.world().visible(path, *state->value); });
        co_return {.value = std::move(doc)};
    }
};
struct parse : stage {
    static constexpr std::string_view name = "edit.syntax";
    using value_type = checked_document;
    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto doc = co_await context.template read<visible>(path);
        if (!doc->value)
            co_return {.diagnostics = doc->diagnostics};
        checked_document checked{*doc->value};
        if (syntax::supports(path))
            checked.errors = co_await context.local("edit.errors", path, [&] { return checked.visible->error_ranges(); });
        co_return {.value = std::move(checked)};
    }
};
struct complete : stage {
    static constexpr std::string_view name = "edit.complete";
    using value_type = std::shared_ptr<const projection>;
    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto checked = co_await context.template read<parse>(path);
        if (!checked->value)
            co_return {.diagnostics = checked->diagnostics};
        auto projected = co_await context.local("edit.projection", path, [&] { return context.world().filtered(path, *checked->value); });
        co_return {.value = std::move(projected)};
    }
};
struct locations : stage {
    static constexpr std::string_view name = "edit.locations";
    using value_type = content::hash;
    static auto identity(const engine::outcome<value_type, diagnostic_type>& result) -> content::hash { return result.value.value_or(content::hash{}); }
    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto file = co_await context.template read<complete>(path);
        if (!file->value)
            co_return {.diagnostics = file->diagnostics};
        auto key = co_await context.local("edit.coordinates", path, [&] { return (*file->value)->document->locations(); });
        context.adopt({{engine::read_kind::environment, engine::input::locations{path}, key}});
        co_return {.value = std::move(key)};
    }
};
struct modules : stage {
    static constexpr std::string_view name = "edit.modules";
    using value_type = syntax::module_links;
    static auto identity(const engine::outcome<value_type, diagnostic_type>& result) -> content::hash { return content::refer(result).blob(); }
    static auto project(const value_type& links, const engine::projection& view) -> content::hash {
        if (engine::facet(view, "provides"))
            return content::refer(links.provides).blob();
        throw std::invalid_argument("expected a known module projection");
    }
    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto file = co_await context.template read<complete>(path);
        if (!file->value)
            co_return {.diagnostics = file->diagnostics};
        auto links = co_await context.local("edit.imports", path, [&] { return (*file->value)->document->modules(); });
        context.adopt({{engine::read_kind::environment, engine::input::module_name{path}, content::refer(links.provides).blob()}});
        co_return {.value = std::move(links)};
    }
};
}
using edit_actions = engine::actions<edit::operations, edit::visible, edit::parse, edit::complete, edit::locations, edit::modules>;

struct source {
    std::string path;
    engine::producer origin{};

    template <class producer> static auto generated(std::string path, const typename producer::subject_type& subject) -> source {
        return {std::move(path), engine::producer_of<producer>(subject)};
    }
};

struct sliced {
    slice_set symbols{};
};

struct generated_source {
    content::hash text, declarations, locations;
    static auto project(const std::map<std::string, generated_source>& sources, const engine::projection& view) -> content::hash {
        const auto wanted = std::get_if<engine::part::facet>(&view);
        if (!wanted)
            throw std::invalid_argument("expected generated source projection");
        const auto found = sources.find(wanted->argument);
        if (found == sources.end())
            return {};
        if (wanted->name == "declarations")
            return found->second.declarations;
        if (wanted->name == "locations")
            return found->second.locations;
        throw std::invalid_argument("expected a known generated projection");
    }
    template <class context_type> static auto publish(context_type& context, const std::string& path, std::string text) -> generated_source {
        const auto raw = context.save_product(text);
        const auto doc = document::share(path, std::make_shared<const std::string>(std::move(text)), raw);
        return {raw, context.save_product(canonical::write(doc->slices().get())), doc->locations()};
    }
};

struct slices {
    static constexpr std::string_view name = "slices";
    static constexpr std::uint32_t revision = 1;
    using subject_type = source;
    using value_type = sliced;
    using diagnostic_type = std::string;

    static auto declaration_key(const source& subject) -> engine::node_id {
        return engine::node_of(subject.origin, engine::part::facet{"declarations", subject.path});
    }

    struct arguments {
        content::hash declarations;
        meta::skip<std::shared_ptr<const projection>> file{};
    };
    struct bound {
        source subject;
        arguments inputs;
    };
    template <class context_type> static auto input(context_type& context, const source& subject) -> coroutine::task<arguments> {
        if (!subject.origin.empty())
            co_return arguments{co_await context.read(engine::read_kind::derived, declaration_key(subject))};
        const auto file = co_await context.template read<edit::complete>(subject.path);
        auto digest = co_await context.read(engine::input::declarations{subject.path});
        co_return arguments{std::move(digest), {file->value.value_or(nullptr)}};
    }
    static auto bind(const source& subject, arguments& inputs, engine::identity&) -> bound { return {subject, std::move(inputs)}; }
    template <class context_type>
    static auto run(context_type& context, const bound& request) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto& [subject, inputs] = request;
        if (subject.origin.empty()) {
            const auto& file = inputs.file.get();
            if (!file)
                co_return {.diagnostics = {subject.path + " is not a source"}};
            co_return {.value = sliced{file->document->slices()}};
        }
        const auto& digest = inputs.declarations;
        if (digest.empty())
            co_return {.diagnostics = {"missing generated source " + subject.path}};
        const auto bytes = co_await context.store().get(context.scheduler(), digest);
        if (!bytes)
            throw std::runtime_error(std::format("expected generated source {} in the content store", subject.path));
        auto members = co_await io::blocking(context.scheduler(), context.pool(), [&] { return canonical::read<slice_set::underlying_type>(*bytes); });
        if (!members)
            throw std::runtime_error(std::format("expected valid generated declarations for {}", subject.path));
        co_return {.value = sliced{std::move(*members)}};
    }

    using selection_type = std::vector<std::uint64_t>;
    static auto select(const engine::outcome<value_type, diagnostic_type>& result, const selection_type& offsets) -> std::vector<std::string> {
        std::vector<std::string> groups;
        if (!result.value)
            return groups;
        for (auto position : offsets)
            if (const auto owner = result.value->symbols.owner(position, position + 1); owner && !std::ranges::contains(groups, owner->get().id))
                groups.push_back(owner->get().id);
        return groups;
    }

    static auto project(const value_type& whole, const engine::projection& view) -> content::hash {
        const auto& symbols = whole.symbols;
        if (const auto listed = std::get_if<engine::part::facet>(&view)) {
            if (listed->name == "catalog" || listed->name == "origins") {
                content::sha256 digest;
                for (const auto& member : symbols) {
                    digest.update(canonical::write(member.id));
                    if (listed->name == "origins")
                        digest.update(canonical::write(member.origin));
                }
                return content::to_hex(digest.finish());
            }
            if (listed->name == "group") {
                content::sha256 digest;
                bool any = false;
                for (const auto& symbol : symbols)
                    if (entity::within(symbol.id, listed->argument)) {
                        digest.update(std::format("{}\n{}\n", symbol.id, symbol.contract.view()));
                        any = true;
                    }
                return any ? content::to_hex(digest.finish()) : content::hash{};
            }
        }
        const auto contract = std::get_if<engine::part::contract>(&view);
        const auto body = std::get_if<engine::part::body>(&view);
        if (!contract && !body)
            throw std::invalid_argument("expected a contract or body slice projection");
        const auto found = symbols.find(contract ? contract->id : body->id);
        if (!found)
            return {};
        return contract ? found->get().contract.blob() : found->get().body.blob();
    }
};
template <class context_type>
auto compiler_input(context_type& context, const std::string& path, const engine::producer& origin = {}, bool signatures = false)
    -> coroutine::task<content::hash> {
    const source subject{path, origin};
    const auto listing = co_await context.template read<slices>(subject, engine::part::facet{"catalog"});
    if (!listing->value)
        throw std::runtime_error(std::format("expected a declaration catalog for {}", path));
    content::sha256 digest;
    for (const auto& member : listing->value->symbols) {
        digest.update(canonical::write(member.id));
        digest.update(canonical::write(context.template project<slices>(subject, listing, engine::part::contract{member.id})));
        if (!signatures)
            digest.update(canonical::write(context.template project<slices>(subject, listing, engine::part::body{member.id})));
    }
    const auto locations = origin.empty() ? co_await context.template read<edit::locations, true>(path)
                                          : co_await context.read(engine::read_kind::derived, engine::node_of(origin, engine::part::facet{"locations", path}));
    digest.update(locations.view());
    co_return content::to_hex(digest.finish());
}

template <class context_type> auto adopt_inputs(context_type& context, std::vector<engine::read> reads, bool signatures = false) -> coroutine::task<void> {
    std::set<std::string> paths;
    std::erase_if(reads, [&](const engine::read& item) {
        const auto declared = item.node.as<engine::input::declarations>();
        const auto located = item.node.as<engine::input::locations>();
        if (!declared && !located)
            return false;
        paths.emplace(declared ? declared->path : located->path);
        return true;
    });
    context.adopt(std::move(reads));
    for (const auto& path : paths)
        co_await compiler_input(context, path, {}, signatures);
}

inline void observe_source(const world& snapshot, std::vector<engine::read>& reads, const std::string& path) {
    for (const engine::world_input& given : {engine::world_input{engine::input::declarations{path}}, engine::world_input{engine::input::locations{path}}})
        reads.push_back({engine::read_kind::environment, engine::node_id{given}, snapshot.look(given)});
}
}
