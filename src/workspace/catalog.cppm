export module workspace:catalog;
import std;
import content;
import mnemonic;
import storage;
import :records;
import :state;

export namespace workspaces {
class catalog {
    using world_ptr = std::shared_ptr<workspace>;
    std::mutex mutex_;
    using key = std::tuple<fs::path, fs::path, std::string>;
    std::map<key, std::shared_future<world_ptr>> open_;
    storage::options store_;
    std::shared_ptr<storage::database> shared_db_;
    std::map<fs::path, std::weak_ptr<storage::database>> projects_;

    auto shared_database_locked() -> std::shared_ptr<storage::database> {
        if constexpr (storage::database::dialect() == sql::dialect::postgres) {
            if (!shared_db_ && !store_.dsn.empty())
                shared_db_ = std::make_shared<storage::database>(store_);
            return shared_db_;
        }
        return {};
    }

    auto database_of(const fs::path& project) -> std::shared_ptr<storage::database> {
        std::lock_guard held(mutex_);
        auto db = shared_database_locked();
        if (!db)
            db = projects_[project].lock();
        if (!db) {
            auto store = store_;
            store.path = (project / "edits.sqlite").string();
            projects_[project] = db = std::make_shared<storage::database>(store);
        }
        db->migrate<lineages>();
        return db;
    }

    auto open(const key& id, const fs::path& service_state, bool create, const std::string& from = {}) -> world_ptr {
        std::optional<std::promise<world_ptr>> opening;
        std::shared_future<world_ptr> existing;
        {
            std::lock_guard held(mutex_);
            if (auto it = open_.find(id); it != open_.end()) {
                if (create)
                    return {};
                existing = it->second;
            } else {
                open_.emplace(id, opening.emplace().get_future().share());
            }
        }
        if (existing.valid()) {
            if (auto world = existing.get())
                return world;
            return open(id, service_state, false);
        }
        fs::path created;
        std::shared_ptr<storage::database> enrolled;
        try {
            const auto& [root, project_state, name] = id;
            const auto source = fs::weakly_canonical(fs::absolute(root));
            const auto project = project_state / content::hash_of(source.generic_string()).str();
            const auto state = project / name;
            fs::create_directories(project);
            const auto db = database_of(fs::canonical(project));
            const auto known = db->find<lineages>(fs::canonical(project).generic_string(), name);
            if (create) {
                if (known || !fs::create_directory(state)) {
                    std::lock_guard held(mutex_);
                    open_.erase(id);
                    opening->set_value({});
                    return {};
                }
                created = state;
                enrolled = db;
            } else if (!known) {
                throw std::invalid_argument(std::format("expected a worldline named '{}'", name));
            }
            world_ptr parent;
            if (create && !from.empty()) {
                parent = open({root, project_state, from}, service_state, false);
            } else if (known && !known->parent.empty()) {
                const auto continued = db->select<lineages>(sql::eq<&lineage::journal>(known->parent));
                if (continued.empty())
                    throw std::runtime_error(std::format("expected the worldline that '{}' continues", name));
                parent = open({root, project_state, continued.front().name}, service_state, false);
            }
            auto world = std::make_shared<workspace>(source, state, service_state, storage::options{}, db, std::move(parent));
            opening->set_value(world);
            return world;
        } catch (...) {
            if (!created.empty()) {
                std::error_code ignored;
                enrolled->erase<lineages>(fs::canonical(created.parent_path(), ignored).generic_string(), created.filename().generic_string());
                fs::remove_all(created, ignored);
            }
            std::lock_guard held(mutex_);
            open_.erase(id);
            opening->set_exception(std::current_exception());
            throw;
        }
    }

public:
    catalog() = default;
    auto kept_in() -> storage::options {
        std::lock_guard held(mutex_);
        return store_;
    }
    void keep_in(storage::options store) {
        std::lock_guard held(mutex_);
        store_ = std::move(store);
        shared_db_.reset();
    }

    void erase_project(const fs::path& project_state) {
        std::vector<std::shared_future<world_ptr>> opening;
        std::shared_ptr<storage::database> shared_db;
        {
            std::lock_guard held(mutex_);
            shared_db = shared_database_locked();
            std::erase_if(projects_, [&](const auto& kept) { return kept.first.parent_path() == fs::weakly_canonical(project_state); });
            for (auto it = open_.begin(); it != open_.end();) {
                if (std::get<1>(it->first) == project_state) {
                    opening.push_back(it->second);
                    it = open_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& pending : opening)
            pending.wait();
        if (shared_db) {
            std::vector<std::string> projects, journals;
            std::error_code missing;
            for (const auto& source : fs::directory_iterator(project_state, missing))
                projects.push_back(fs::canonical(source.path()).generic_string());
            for (auto& known : shared_db->select<lineages>(sql::in<&lineage::project>(projects)))
                journals.push_back(std::move(known.journal));
            shared_db->erase_where<changes>(sql::in<&change::journal>(journals));
            shared_db->erase_where<base_blobs>(sql::in<&base_blob::journal>(journals));
            shared_db->erase_where<receipts>(sql::in<&receipt::journal>(journals));
            shared_db->erase_where<operation_results>(sql::in<&operation_result::journal>(journals));
            shared_db->erase_where<lineages>(sql::in<&lineage::project>(projects));
        }
        std::error_code ec;
        fs::remove_all(project_state, ec);
    }

    auto suspend(const fs::path& project_state) -> std::optional<std::vector<std::string>> {
        std::lock_guard held(mutex_);
        std::vector<world_ptr> worlds;
        for (const auto& [id, opening] : open_) {
            if (std::get<1>(id) != project_state)
                continue;
            if (opening.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
                return {};
            worlds.push_back(opening.get());
        }
        for (const auto& world : worlds) {
            const auto continued = std::ranges::count(worlds, world, [](const world_ptr& other) { return other->continues().first; });
            if (world.use_count() > 2 + continued)
                return {};
        }
        std::vector<std::string> journals;
        for (const auto& world : worlds) {
            world->checkpoint();
            journals.push_back(world->journal());
        }
        std::erase_if(open_, [&](const auto& item) { return std::get<1>(item.first) == project_state; });
        return journals;
    }

    auto get(const fs::path& root, const fs::path& project_state, std::string worldline, const fs::path& service_state) -> std::shared_ptr<workspace> {
        return open({root, project_state, std::move(worldline)}, service_state, false);
    }

    auto create(const fs::path& root, const fs::path& project_state, const fs::path& service_state, const std::string& from, std::size_t count)
        -> std::vector<std::string> {
        std::vector<std::string> names;
        std::random_device entropy;
        while (names.size() < count) {
            auto name = mnemonic::phrase((std::uint64_t{entropy()} << 32) | entropy());
            if (!open({root, project_state, name}, service_state, true, from))
                continue;
            names.push_back(std::move(name));
        }
        return names;
    }
};
}
