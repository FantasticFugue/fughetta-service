export module workspace:state;
import std;
import dependencies;
import spdlog;
import json;
import canonical;
import content;
import projectmodel;
import durability;
import storage;
import syntax;
import difference;
import coroutine;
import native;
import kernel;
import mnemonic;
import constants;
import cas;
import number;
import async;
export import :records;
export import :document;
export import :tree;

export namespace workspaces {
[[noreturn]] inline void unknown_revision() { throw std::invalid_argument("expected a revision of this worldline"); }
[[noreturn]] inline void not_a_file(std::string_view path) { throw std::invalid_argument(std::format("expected {} to be a file", path)); }

class workspace {
    std::vector<std::weak_ptr<scope_claim>> claims_;

    fs::path root_, state_, service_state_;
    durability::dir_lock ownership_;
    std::string journal_;
    std::shared_ptr<workspace> parent_;
    std::int64_t fork_{};
    std::shared_ptr<storage::database> db_;
    std::uint64_t replica_ = (std::uint64_t{std::random_device{}()} << 32) | std::random_device{}();
    using revision_node = std::shared_ptr<engine::derived<node>>;
    revision_node head_, stem_;
    std::map<std::int64_t, revision_node> branches_;
    mutable std::map<std::int64_t, std::weak_ptr<edit_values>> files_;
    auto file_values(std::int64_t revision, std::shared_ptr<edit_values> live = {}) const -> std::shared_ptr<edit_values> {
        auto& slot = files_[revision];
        if (!live)
            live = slot.lock();
        if (!live)
            live = std::make_shared<edit_values>(revision);
        slot = live;
        return live;
    }
    struct timeline {
        std::size_t bases;
        timeline(std::size_t count, std::string journal) : bases(count), origin("edit.origin", std::move(journal)) {}
        engine::derived<node> origin;
        std::map<std::int64_t, revision_node> checkpoints;
    };
    mutable std::unique_ptr<timeline> history_;
    auto& versions() const {
        const auto bases = pinned_bases_.size() + created_empty_.size();
        if (!history_ || history_->bases != bases)
            history_ = std::make_unique<timeline>(bases, journal_);
        return *history_;
    }
    template <class read> auto from_parent(read&& from) const -> decltype(auto) {
        std::lock_guard held(parent_->mutex_);
        return from(std::as_const(*parent_));
    }
    auto owner(std::int64_t at) const -> const std::string& { return at > fork_ || !parent_ ? journal_ : parent_->owner(at); }
    void operation(std::int64_t at) const {
        engine::calculation::depend({{engine::read_kind::immutable, engine::mark{"edit.operation", {owner(at)}, at}, {}}, {}});
    }
    auto recorded(std::int64_t revision) const -> const change& {
        if (revision > fork_)
            return log_.at(static_cast<std::size_t>(revision - fork_ - 1));
        if (!parent_)
            unknown_revision();
        return from_parent([&](const workspace& from) -> const change& { return from.recorded(revision); });
    }
    auto revision_at(std::int64_t at) const -> revision_node {
        if (at == revision())
            return head_;
        if (auto kept = branches_.find(at); kept != branches_.end())
            return kept->second;
        return historical(at);
    }
    auto version(std::int64_t revision) const -> revision_node {
        return std::make_shared<engine::derived<node>>("edit.revision", std::format("{}@{}", journal_, revision));
    }
    struct disk_tree {
        std::mutex mutex;
        std::shared_ptr<engine::derived<directory_snapshot>> listing;
    };
    std::once_flag attach_disk_;

    std::shared_ptr<disk_tree> disk_;

    std::deque<change> log_;
    std::map<std::string, std::shared_ptr<const std::string>, std::less<>> pinned_bases_;
    std::set<std::string, std::less<>> created_empty_;
    std::map<std::int64_t, std::string> stored_buffers_;
    static inline std::atomic_uint64_t replayed_{};
    std::set<std::pair<std::string, std::int64_t>> checkpointed_;
    cas::directory objects_;
    std::map<std::int64_t, engine::derived<std::vector<std::int64_t>>> parents_;
    std::map<std::int64_t, std::vector<std::int64_t>> consumers_;
    std::map<std::int64_t, std::map<std::int64_t, engine::derived<bool>>> activity_;
    std::map<std::string, std::vector<std::int64_t>, std::less<>> touches_;
    void touched(const change& c, auto&& update) {
        update(touches_[c.path]);
        if (!c.destination.empty() && c.destination != c.path)
            update(touches_[c.destination]);
    }
    void touched_after(const std::string& path, std::int64_t after, std::int64_t through, std::vector<std::int64_t>& out) const {
        if (parent_ && after < fork_)
            from_parent([&](const workspace& from) { from.touched_after(path, after, std::min(through, fork_), out); });
        if (auto item = touches_.find(path); item != touches_.end())
            for (auto it = std::ranges::upper_bound(item->second, after); it != item->second.end() && *it <= through; ++it)
                out.push_back(*it);
    }
    auto parents_of(std::int64_t write) const -> std::shared_ptr<const std::vector<std::int64_t>> {
        if (write > fork_)
            return parents_.at(write).get();
        return from_parent([&](const workspace& from) { return from.parents_of(write); });
    }
    void consumers_of(std::int64_t write, std::int64_t through, std::vector<std::int64_t>& out) const {
        if (parent_ && write <= fork_)
            from_parent([&](const workspace& from) { from.consumers_of(write, std::min(through, fork_), out); });
        if (auto own = consumers_.find(write); own != consumers_.end())
            for (auto dependent : own->second)
                if (dependent <= through)
                    out.push_back(dependent);
    }
    std::mutex mutex_;
    using operation_key = std::pair<std::string, std::string>;
    std::set<operation_key> pending_;
    friend class catalog;

    static auto journal_store(storage::options store, const fs::path& state) -> storage::options {
        store.path = (state.parent_path() / "edits.sqlite").string();
        return store;
    }

    void enroll(std::optional<std::int64_t> fork) {
        db_->migrate<lineages, changes, base_blobs, receipts, operation_results, buffer_snapshots>();
        const auto project = state_.parent_path().generic_string(), name = state_.filename().generic_string();
        if (parent_ && parent_->root_ != root_)
            throw std::invalid_argument("expected a worldline to continue another worldline of the same project");
        if (auto known = db_->find<lineages>(project, name)) {
            if (known->parent != (parent_ ? parent_->journal_ : std::string{}) || (fork && *fork != known->fork))
                throw std::invalid_argument(std::format("expected worldline '{}' to keep the worldline and revision it continues", name));
            journal_ = std::move(known->journal);
            if (parent_)
                fork_ = parent_->branch(known->fork);
            return;
        }
        std::random_device entropy;
        journal_ = std::format("{:08x}{:08x}{:08x}{:08x}", entropy(), entropy(), entropy(), entropy());
        if (parent_)
            fork_ = parent_->branch(fork);
        db_->upsert<lineages>({project, name, journal_, parent_ ? parent_->journal_ : std::string{}, fork_});
    }

    void index(const change& c) {
        touched(c, [&](auto& revisions) { revisions.push_back(c.revision); });
        auto mark = std::format("{}@{}", journal_, c.revision);
        if (c.kind == change_kind::undo || c.kind == change_kind::redo) {
            activity_[c.target].try_emplace(c.revision, "edit.activity", std::move(mark));
            return;
        }
        if (c.kind != change_kind::write)
            return;
        activity_[c.revision].try_emplace(c.revision, "edit.activity", mark);
        auto parents = parents_.try_emplace(c.revision, "edit.parents", std::move(mark)).first->second.demand([&] {
            operation(c.revision);
            auto found = std::make_shared<std::vector<std::int64_t>>();
            (void)builds_on(c, [&](std::int64_t owner) {
                if (owner > 0 && owner != c.revision)
                    found->push_back(owner);
                return false;
            });
            std::ranges::sort(*found);
            found->erase(std::ranges::unique(*found).begin(), found->end());
            return found;
        });
        for (auto owner : *parents)
            consumers_[owner].push_back(c.revision);
    }

    void retract(const change& c) {
        files_.erase(c.revision);
        touched(c, [](auto& revisions) { revisions.pop_back(); });
        if (c.kind == change_kind::undo || c.kind == change_kind::redo)
            activity_.at(c.target).erase(c.revision);
        if (c.kind != change_kind::write)
            return;
        for (auto owner : *parents_.at(c.revision).get())
            consumers_.at(owner).pop_back();
        parents_.erase(c.revision);
        activity_.erase(c.revision);
    }

    static auto private_directory(fs::path path) -> fs::path {
        fs::create_directories(path);
        fs::permissions(path, fs::perms::owner_all);
        return fs::canonical(path);
    }

    static auto restored(const stored_text& from) -> std::optional<crdt::text_buffer<run_id>> {
        const auto bytes = from.objects.load(from.digest);
        if (!bytes)
            return std::nullopt;
        auto buffer = canonical::read<crdt::stored_buffer<run_id>>(*bytes);
        if (!buffer)
            return std::nullopt;
        return crdt::text_buffer<run_id>{std::move(*buffer)};
    }

    static auto replay(const node& from) -> crdt::text_buffer<run_id> {
        std::vector<std::reference_wrapper<const node>> chain;
        crdt::text_buffer<run_id> result;
        for (std::reference_wrapper<const node> at = from;;) {
            const node& current = at;
            if (!current.edits)
                throw std::logic_error("expected a pinned origin for CRDT replay");
            if (auto values = current.values ? current.values : current.retained.lock())
                if (auto retained = values->operations.get()) {
                    result = crdt::text_buffer<run_id>{*retained};
                    break;
                }
            if (current.stored)
                if (auto snapshot = restored(*current.stored)) {
                    result = std::move(*snapshot);
                    break;
                }
            if (current.pinned_base && (!current.previous || !current.previous->edits)) {
                chain.push_back(current);
                if (!current.pinned_base->empty())
                    result.insert({}, {}, *current.pinned_base);
                break;
            }
            chain.push_back(current);
            if (!current.previous)
                break;
            at = *current.previous;
        }
        for (const node& n : chain | std::views::reverse) {
            engine::calculation::depend({{engine::read_kind::immutable, n.operation, {}}, {}});
            replayed_ += n.edits->size();
            if (n.reverting)
                for (const auto& op : *n.edits | std::views::reverse)
                    result.revert(op);
            else
                for (const auto& op : *n.edits)
                    result.apply(op);
        }
        return result;
    }

    static auto builds_on(const change& c, auto&& test) -> bool {
        for (const auto& op : *c.edit.value().item) {
            if (op.left && test(static_cast<std::int64_t>(op.left->run.revision)))
                return true;
            for (const auto& r : op.removed)
                if (test(static_cast<std::int64_t>(r.run.revision)))
                    return true;
        }
        return false;
    }

    auto blocking(std::int64_t write, bool activate, auto&& is_active) const -> std::vector<std::int64_t> {
        std::vector<std::int64_t> involved;
        if (activate) {
            for (auto owner : *parents_of(write))
                if (!is_active(owner))
                    involved.push_back(owner);
        } else {
            consumers_of(write, revision(), involved);
            std::erase_if(involved, [&](std::int64_t dependent) { return !is_active(dependent); });
        }
        return involved;
    }

    static auto inside(const fs::path& path, const fs::path& root) -> bool {
        const auto relative = path.lexically_relative(root);
        return !relative.empty() && *relative.begin() != "..";
    }

    auto inherited(const fs::path& path) const -> entry {
        std::error_code ec;
        auto real = path;
        auto status = fs::symlink_status(real, ec);
        if (!ec && fs::is_symlink(status)) {
            real = fs::canonical(real, ec);
            if (ec || !inside(real, root_))
                return {};
            status = fs::status(real, ec);
        }
        if (ec || (!fs::is_directory(status) && !fs::is_regular_file(status)) || (inside(service_state_, root_) && inside(real, service_state_)))
            return {};
        return std::make_shared<node>(real, fs::is_directory(status));
    }

    auto child(const entry& parent, const std::string& name) const -> entry {
        if (!parent || !parent->directory)
            return {};
        if (auto it = parent->children.find(name); it != parent->children.end())
            return it->second;
        return parent->backing.empty() ? entry{} : inherited(parent->backing / name);
    }

    auto replace(entry dir, fs::path::iterator it, fs::path::iterator end, entry value, bool structural = false) const -> entry {
        if (it == end)
            return value;
        if (dir && !dir->directory)
            throw std::invalid_argument("expected the parent to be a directory");
        auto copy = dir ? std::make_shared<node>(*dir) : std::make_shared<node>(fs::path{}, true);
        if (structural)
            copy->facts = std::make_shared<engine::projections>();
        const auto name = (it++)->string();
        copy->children[name] = replace(child(dir, name), it, end, std::move(value));
        return copy;
    }

    auto put(const entry& base, const fs::path& p, entry value, bool structural = true) const -> entry {
        return replace(base, p.begin(), p.end(), std::move(value), structural);
    }

    static auto pinned_file_node(const fs::path& backing, std::shared_ptr<const std::string> bytes) -> entry {
        auto file = std::make_shared<node>(backing, false);
        file->pinned_base = std::move(bytes);
        file->facts = std::make_shared<engine::projections>();
        return file;
    }

    auto pin_key_for(const entry& previous, std::string_view path) const -> std::string {
        if (previous && !previous->backing.empty() && inside(previous->backing, root_))
            return previous->backing.lexically_relative(root_).generic_string();
        return std::string{path};
    }

    auto initial_tree() const -> entry {
        auto tree = std::make_shared<node>(root_, true);
        tree->facts = std::make_shared<engine::projections>();
        std::map<fs::path, std::shared_ptr<node>> directories;
        const auto place = [&](const fs::path& path, entry value) {
            auto parent = tree;
            fs::path prefix;
            for (const auto& part : path.parent_path()) {
                prefix /= part;
                auto& directory = directories[prefix];
                if (!directory) {
                    auto original = child(parent, part.string());
                    directory = std::make_shared<node>(original ? original->backing : fs::path{}, true);
                    parent->children.emplace(part.string(), directory);
                }
                parent = directory;
            }
            parent->children.insert_or_assign(path.filename().string(), std::move(value));
        };
        for (const auto& [path, bytes] : pinned_bases_)
            place(path, pinned_file_node(root_ / fs::path{path}, bytes));
        for (const auto& path : created_empty_)
            place(path, {});
        return tree;
    }

    auto inherited_tree(std::int64_t at) const -> revision_node {
        auto shared = at == fork_ ? stem_ : from_parent([&](const workspace& from) { return from.revision_at(at); });
        if (pinned_bases_.empty() && created_empty_.empty())
            return shared;
        auto next = version(at);
        next->demand([&] {
            auto tree = shared->get();
            for (const auto& [path, bytes] : pinned_bases_)
                if (auto file = find(tree, path); file && !file->directory && !file->edits && !file->pinned_base && file->backing == root_ / fs::path{path})
                    tree = put(tree, path, pinned_file_node(file->backing, bytes), false);
            for (const auto& path : created_empty_)
                if (!find(tree, path) && !has_tombstone(tree, path))
                    tree = put(tree, path, {}, false);
            return tree;
        });
        return next;
    }

    auto historical(std::int64_t at) const -> revision_node {
        auto& timeline = versions();
        auto& history = timeline.checkpoints;
        if (auto ready = history.find(at); ready != history.end())
            return ready->second;
        if (parent_ && at <= fork_)
            return history.emplace(at, inherited_tree(at)).first->second;
        auto next = version(at);
        next->demand([&] {
            entry base;
            auto start = fork_;
            if (auto after = history.upper_bound(at); after != history.begin() && std::prev(after)->first >= fork_) {
                const auto& known = *std::prev(after);
                start = known.first;
                base = known.second->get();
            } else
                base = parent_ ? historical(fork_)->get() : timeline.origin.demand([&] { return initial_tree(); });
            for (const auto revision : std::views::iota(start + 1, at + 1))
                base = apply(base, change_at(revision));
            return base;
        });
        history.emplace(at, next);
        return next;
    }
    auto transition(const change& c, std::shared_ptr<edit_values> values = {}, const std::shared_ptr<const std::string>& pinned = {}) const -> revision_node {
        auto next = version(c.revision);
        next->demand([&] {
            operation(c.revision);
            if (values)
                values->operations.get();
            return apply(head_->get(), c, std::move(values), pinned);
        });
        return next;
    }

public:
    static auto operations_of(const node& n) -> std::shared_ptr<const crdt::text_buffer<run_id>> {
        return n.values->operations.demand([&] { return std::make_shared<const crdt::text_buffer<run_id>>(replay(n)); });
    }

private:
    auto has_tombstone(entry base, std::string_view rel) const -> bool {
        if (rel.empty())
            return false;
        const fs::path p{rel};
        for (const auto& part : p) {
            if (!base || !base->directory)
                return false;
            const auto name = part.string();
            if (auto it = base->children.find(name); it != base->children.end()) {
                if (!it->second)
                    return true;
                base = it->second;
            } else {
                base = base->backing.empty() ? entry{} : inherited(base->backing / name);
                if (!base)
                    return false;
            }
        }
        return false;
    }

    auto apply(entry base, const change& c, std::shared_ptr<edit_values> values = {}, const std::shared_ptr<const std::string>& pinned = {}) const -> entry {
        if (c.kind == change_kind::write || c.kind == change_kind::undo || c.kind == change_kind::redo) {
            auto previous = find(base, c.path);
            const bool created = !previous;
            auto file = std::make_shared<node>(previous ? previous->backing : fs::path{}, false);
            file->revision = c.revision;
            file->operation = engine::mark{"edit.operation", {journal_}, c.revision};
            file->values = file_values(c.revision, std::move(values));
            if (!previous || !previous->edits) {
                if (previous && previous->pinned_base)
                    file->pinned_base = previous->pinned_base;
                else if (pinned)
                    file->pinned_base = pinned;
                else if (previous) {
                    if (auto it = pinned_bases_.find(pin_key_for(previous, c.path)); it != pinned_bases_.end())
                        file->pinned_base = it->second;
                }
            }
            if (previous && previous->values) {
                auto history = std::make_shared<node>(*previous);
                history->retained = previous->values;
                history->values.reset();
                file->previous = std::move(history);
            } else
                file->previous = std::move(previous);
            file->edits = c.edit.value().item;
            file->reverting = c.kind == change_kind::undo;
            if (auto kept = stored_buffers_.find(c.revision); kept != stored_buffers_.end())
                file->stored = stored_text{.objects = objects_, .digest = content::hash{kept->second}};
            return put(base, c.path, std::move(file), created);
        }
        if (c.kind == change_kind::move) {
            auto source = find(base, c.path);
            if (source && source->values && fs::path{c.path}.extension() != fs::path{c.destination}.extension()) {
                auto moved = std::make_shared<node>(*source);
                moved->values = file_values(c.revision);
                moved->values->operations.demand([&] { return operations_of(*source); });
                source = std::move(moved);
            }
            base = put(base, c.path, {});
            return put(base, c.destination, std::move(source));
        }
        if (c.kind == change_kind::remove)
            return put(base, c.path, {});
        throw std::logic_error("expected a known workspace change kind");
    }

    static void update_scopes(std::vector<holding>& held, const change& c);
    auto ownership(const entry& file) const -> std::shared_ptr<const std::vector<holding>>;

    void publish(change c, std::shared_ptr<edit_values> values = {}) {
        c.journal = journal_;
        auto next = transition(c, std::move(values));
        adopt(std::move(c), std::move(next));
    }

    void adopt(change c, revision_node next) {
        index(c);
        head_ = std::move(next);
        log_.push_back(std::move(c));
    }

    auto names(const entry& dir) const -> std::set<std::string> {
        std::set<std::string> out;
        if (!dir->backing.empty() && fs::is_directory(dir->backing)) {
            for (const auto& item : fs::directory_iterator(dir->backing, fs::directory_options::skip_permission_denied)) {
                if (item.is_symlink() && item.is_directory())
                    continue;
                out.insert(item.path().filename().string());
            }
        }
        for (const auto& [name, value] : dir->children)
            if (value)
                out.insert(name);
            else
                out.erase(name);
        return out;
    }

public:
    class access {
        workspace& owner_;
        std::unique_lock<std::mutex> lock_;
        std::optional<receipt> operation_;
        revision_node original_;
        void commit(std::int64_t before, std::span<const base_blob> pins = {}) {
            if (operation_) {
                operation_->before = before;
                operation_->after = owner_.revision();
            }
            const std::vector<change> batch{owner_.log_.begin() + (before - owner_.fork_), owner_.log_.end()};
            if (batch.empty() && !operation_)
                return;
            try {
                engine::evaluate("edit.commit", owner_.journal_, [&] {
                    owner_.head_->get();
                    owner_.db_->batch_upsert<base_blobs, changes, receipts>(
                        pins, batch, operation_ ? std::span<const receipt>{&*operation_, 1} : std::span<const receipt>{});
                });
            } catch (...) {
                rollback(before);
                throw;
            }
            original_ = owner_.head_;
            settle();
        }

        void settle() {
            if (!operation_)
                return;
            owner_.pending_.erase({operation_->handle, operation_->operation});
            operation_.reset();
        }

        void rollback(std::int64_t before) {
            while (owner_.revision() > before) {
                owner_.retract(owner_.log_.back());
                owner_.log_.pop_back();
            }
            owner_.head_ = original_;
        }

        template <class fn> auto transact(fn run) {
            const auto before = owner_.revision();
            auto result = [&] {
                try {
                    return run();
                } catch (...) {
                    if (owner_.revision() != before)
                        rollback(before);
                    throw;
                }
            }();
            commit(before);
            return result;
        }
        friend class workspace;

    public:
        explicit access(workspace& owner) : owner_(owner), lock_(owner.mutex_), original_(owner.head_) {}
        access(const access&) = delete;
        auto operator=(const access&) -> access& = delete;
        ~access() {
            if (operation_) {
                if (!lock_.owns_lock())
                    lock_.lock();
                owner_.pending_.erase({operation_->handle, operation_->operation});
            }
        }
        auto begin(const std::string& handle, const std::string& operation, const std::string& request) -> std::optional<receipt> {
            if (operation.empty())
                return {};
            engine::calculation::depend({{engine::read_kind::immutable, engine::mark{"edit.request", {owner_.journal_, handle, operation}}, {}}, {}});
            operation_key key{handle, operation};
            if (auto prior = engine::evaluate("edit.receipt", operation, [&] { return owner_.db_->find<receipts>(owner_.journal_, handle, operation); })) {
                if (prior->request != request)
                    throw std::invalid_argument("expected a fresh operation_id for another request");
                return prior;
            }
            if (!owner_.pending_.insert(key).second)
                throw std::runtime_error("expected no other call in progress with this operation_id");
            operation_.emplace(owner_.journal_, handle, operation, request);
            return {};
        }
        void lock() {
            lock_.lock();
            original_ = owner_.head_;
        }
        void unlock() { lock_.unlock(); }
        auto owns_lock() const -> bool { return lock_.owns_lock(); }

        auto write(std::string_view path, std::span<const syntax::replacement> edits, const author& by = {}) -> std::shared_ptr<const document> {
            return engine::evaluate("edit.splice", path, [&] { return owner_.write(*this, path, edits, by); });
        }
        auto write(std::string_view path, std::string_view bytes, std::size_t start, std::size_t old_end, std::size_t new_end)
            -> std::shared_ptr<const document> {
            const syntax::replacement edit{start, old_end, bytes.substr(start, new_end - start)};
            return write(path, std::span{&edit, 1});
        }
        auto toggle(std::int64_t write, bool activate, const author& by = {}) -> std::string {
            return transact([&] {
                return engine::evaluate(activate ? "edit.restore" : "edit.retract", std::to_string(write), [&] { return owner_.toggle(write, activate, by); });
            });
        }
        auto toggle_range(std::span<const std::int64_t> targets, bool activate, const author& by = {}) -> std::vector<std::string> {
            return transact([&] { return owner_.toggle_range(targets, activate, by); });
        }
        void remove(std::string_view path, const author& by = {}) {
            const auto before = owner_.revision();
            engine::evaluate("edit.unlink", path, [&] { owner_.remove(path, by); });
            commit(before);
        }
        void move(std::string_view from, std::string_view to, const author& by = {}) {
            const auto before = owner_.revision();
            engine::evaluate("edit.rename", from, [&] { owner_.move(from, to, by); });
            commit(before);
        }
    };

    auto response(const receipt& item) const -> std::optional<operation_result> {
        return db_->find<operation_results>(item.journal, item.handle, item.operation);
    }

    void respond(const std::string& handle, const std::string& operation, std::string response) {
        db_->upsert<operation_results>({journal_, handle, operation, std::move(response)});
    }

    auto hold() -> access { return access{*this}; }

    workspace(fs::path root, fs::path state, fs::path service_state, storage::options store = {}, std::shared_ptr<storage::database> shared_db = {},
              std::shared_ptr<workspace> parent = {}, std::optional<std::int64_t> fork = {})
        : root_(fs::weakly_canonical(root)), state_(private_directory(std::move(state))), service_state_(fs::weakly_canonical(service_state)),
          ownership_(state_, "workspace"), parent_(std::move(parent)),
          db_(shared_db ? std::move(shared_db)
              : parent_ ? parent_->db_
                        : std::make_shared<storage::database>(journal_store(std::move(store), state_))),
          objects_(service_state_ / "objects") {
        enroll(fork);
        for (auto& blob : db_->select<base_blobs>(sql::eq<&base_blob::journal>(journal_))) {
            if (blob.digest.empty()) {
                created_empty_.insert(std::move(blob.path));
                continue;
            }
            auto bytes = objects_.load(blob.digest);
            if (!bytes)
                throw std::runtime_error(std::format("expected the baseline of {} in the content store", blob.path));
            pinned_bases_.emplace(std::move(blob.path), std::move(bytes));
        }
        for (auto& kept : db_->select<buffer_snapshots>(sql::eq<&buffer_snapshot::journal>(journal_))) {
            checkpointed_.emplace(journal_, kept.revision);
            stored_buffers_.emplace(kept.revision, std::move(kept.digest));
        }
        if (parent_) {
            head_ = stem_ = from_parent([&](const workspace& from) { return from.revision_at(fork_); });
        } else {
            head_ = version(0);
            head_->demand([&] { return versions().origin.demand([&] { return initial_tree(); }); });
        }
        std::set<std::int64_t> branches;
        for (const auto& continued : db_->select<lineages>(sql::eq<&lineage::parent>(journal_)))
            branches.insert(continued.fork);
        const auto keep = [&] {
            if (branches.contains(revision()))
                branches_.try_emplace(revision(), head_);
        };
        keep();
        auto stored = db_->select<changes>(sql::eq<&change::journal>(journal_));
        std::ranges::sort(stored, {}, &change::revision);
        for (auto& c : stored) {
            head_ = transition(c);
            index(c);
            log_.push_back(std::move(c));
            keep();
        }
    }

    auto checkpoint() -> std::size_t {
        std::lock_guard held(mutex_);
        std::vector<buffer_snapshot> rows;
        const auto visit = [&](this const auto& self, const entry& at) -> void {
            if (!at)
                return;
            if (at->directory) {
                for (const auto& below : at->children | std::views::values)
                    self(below);
                return;
            }
            const auto buffer = at->values && at->edits ? at->values->operations.get() : nullptr;
            const auto mark = at->operation.as<engine::mark>();
            if (!buffer || !mark || at->stored)
                return;
            std::pair written{mark->scope.front(), mark->revision};
            if (checkpointed_.contains(written))
                return;
            rows.push_back({.journal = written.first, .revision = written.second, .digest = objects_.save(canonical::write(buffer->stored())).str()});
            checkpointed_.insert(std::move(written));
        };
        visit(head_->get());
        if (!rows.empty())
            db_->batch_upsert<buffer_snapshots>(std::span<const buffer_snapshot>{rows});
        return rows.size();
    }

    auto branch(std::optional<std::int64_t> at = {}) -> std::int64_t {
        std::lock_guard held(mutex_);
        const auto point = at.value_or(revision());
        if (point < 0 || point > revision())
            throw std::invalid_argument("expected a worldline to continue a revision its parent has");
        branches_.try_emplace(point, revision_at(point));
        return point;
    }
    auto continues() const -> std::pair<std::shared_ptr<workspace>, std::int64_t> { return {parent_, fork_}; }

    auto snapshot(std::optional<std::int64_t> at = {}) const -> entry {
        if (!at)
            return head_->get();
        if (*at < 0 || *at > revision())
            unknown_revision();
        return (*at == revision() ? head_ : historical(*at))->get();
    }
    auto root() const -> const fs::path& { return root_; }
    auto objects() const -> const cas::directory& { return objects_; }
    static auto replayed() -> std::uint64_t { return replayed_.load(); }
    auto journal() const -> const std::string& { return journal_; }
    auto revision() const -> std::int64_t { return fork_ + static_cast<std::int64_t>(log_.size()); }

    auto find(entry base, std::string_view rel) const -> entry {
        if (rel.empty())
            return base;
        content::checked_path(rel);
        const fs::path p{rel};
        if (p.has_root_name())
            throw std::invalid_argument("expected a relative project path");
        for (const auto& part : p)
            base = child(base, part.string());
        return base;
    }

    auto base_of(const entry& n, std::string_view path) const -> std::shared_ptr<const std::string> {
        if (n->pinned_base)
            return n->pinned_base;
        if (auto it = pinned_bases_.find(pin_key_for(n, path)); it != pinned_bases_.end())
            return it->second;
        return {};
    }

    auto parsed(const entry& tree, std::string_view path) const -> std::shared_ptr<const document> { return visible_document(find(tree, path), path); }

    static auto visible_document(const entry& n, std::string_view path) -> std::shared_ptr<const document>;

    auto project_file(const entry& n, std::string_view path, std::optional<std::reference_wrapper<const checked_document>> checked = {})
        -> std::shared_ptr<const projection>;

    auto incomplete(const projection& view, std::string_view handle) const -> std::vector<incomplete_write>;

    static auto footprints(const change& c) -> const std::vector<scope_edit>& {
        static const std::vector<scope_edit> none;
        return c.spans ? c.spans->item : none;
    }

    auto advance(scope_claim& claim) -> std::int64_t;

    static constexpr std::int64_t busy = -1;

    auto acquire_scope(std::shared_ptr<scope_claim> claim) -> std::int64_t;

    auto described(std::string_view path, const holding& h) const -> held_scope {
        const auto& c = change_at(h.revision);
        return {{std::string{path}, h.scope}, h.revision, c.handle, c.prompt, c.at};
    }

    auto change_at(std::int64_t revision) const -> const change& {
        operation(revision);
        return recorded(revision);
    }

    auto blank(std::string_view path, const holding& h) -> bool;

    auto held_in(std::string_view path, std::span<const std::string> scopes = {}) -> std::vector<held_scope>;

    auto held_under(std::string_view path) -> std::vector<held_scope>;

    auto held_by(std::string_view handle) -> std::vector<held_scope>;

private:
    auto write(access& held, std::string_view path, std::span<const syntax::replacement> edits, const author& by = {}) -> std::shared_ptr<const document>;

public:
    static auto now() -> std::int64_t { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

    auto written(std::int64_t at) const -> std::optional<std::string> {
        if (at < 1 || at > revision() || change_at(at).kind != change_kind::write)
            return {};
        return change_at(at).path;
    }

    auto active(std::int64_t write, std::optional<std::int64_t> through = {}) const -> bool {
        const auto limit = std::min(through.value_or(revision()), revision());
        if (write < 1 || write > limit)
            return false;
        if (auto own = activity_.find(write); own != activity_.end())
            if (auto after = own->second.upper_bound(limit); after != own->second.begin()) {
                const auto& [revision, value] = *std::prev(after);
                return *value.demand([&] { return std::make_shared<const bool>(change_at(revision).kind != change_kind::undo); });
            }
        if (write > fork_)
            return false;
        return from_parent([&](const workspace& from) { return from.active(write, std::min(limit, fork_)); });
    }

    auto attribute(std::string_view path, std::size_t begin, std::size_t end, std::optional<std::int64_t> at = {},
                   const std::set<std::int64_t>& filtered = {}) const -> std::vector<blame_entry> {
        const auto n = find(snapshot(at), path);
        if (!n || n->directory)
            not_a_file(path);
        if (!n->edits) {
            if (begin > end || end > visible_document(n, path)->text().size())
                crdt::outside_attribution();
            return {};
        }
        const auto hidden = [&](const run_id& id) { return filtered.contains(static_cast<std::int64_t>(id.revision)); };
        auto key = std::format("{}:{}", begin, end);
        for (auto revision : filtered)
            key += std::format("@{}", revision);
        using hits_type = std::vector<crdt::attribution_hit<run_id>>;
        const auto hits = n->values->graph.derive<hits_type>(
            "edit.attribution", std::move(key), [&] { return std::make_shared<const hits_type>(operations_of(*n)->attribute(begin, end, hidden)); });
        std::map<std::int64_t, blame_entry> found;
        for (const auto& hit : *hits) {
            const auto rev = static_cast<std::int64_t>(hit.id.revision);
            auto [it, fresh] = found.try_emplace(rev);
            auto& e = it->second;
            if (fresh) {
                const auto& c = change_at(rev);
                e = {rev, c.handle, c.prompt, c.at};
            }
            (hit.kind == crdt::attribution_kind::inserted ? e.inserted : e.deleted) = true;
        }
        for (auto& [owner, e] : found) {
            consumers_of(owner, revision(), e.blocked_by);
            std::erase_if(e.blocked_by, [&](std::int64_t dependent) { return !active(dependent); });
        }
        std::vector<blame_entry> out;
        out.reserve(found.size());
        for (auto& [_, e] : found)
            out.push_back(std::move(e));
        return out;
    }

private:
    auto toggle(std::int64_t write, bool activate, const author& by = {}) -> std::string;

    auto toggle_range(std::span<const std::int64_t> targets, bool activate, const author& by = {}) -> std::vector<std::string>;

    void remove(std::string_view path, const author& by = {});

    void move(std::string_view from, std::string_view to, const author& by = {});

    static auto excluded(const std::string& name, const entry& file) -> bool {
        return file && file->directory && (name == ".git" || name == ".hg" || name == ".svn");
    }

public:
    template <class callable_type> void walk(const entry& dir, const fs::path& prefix, callable_type&& fn) const {
        if (!dir || !dir->directory)
            return;
        for (const auto& name : names(dir)) {
            auto n = child(dir, name);
            if (!n || excluded(name, n))
                continue;
            auto path = prefix / name;
            fn(path, n);
            if (n->directory)
                walk(n, path, fn);
        }
    }

private:
    auto disk_listing() -> std::shared_ptr<engine::derived<directory_snapshot>>;

    auto overlay(const entry& tree, const std::shared_ptr<const directory_snapshot>& disk) const -> std::shared_ptr<const directory_snapshot>;

public:
    auto listing(const entry& tree) -> std::shared_ptr<const directory_snapshot>;

    auto list(const entry& tree, std::string_view prefix = {}) -> std::vector<std::string>;
};
}
