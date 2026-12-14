module workspace;
import std;
import dependencies;

namespace workspaces {
auto workspace::disk_listing() -> std::shared_ptr<engine::derived<directory_snapshot>> {
    std::call_once(attach_disk_, [&] {
        static std::mutex registry;
        static std::map<std::pair<fs::path, fs::path>, std::weak_ptr<disk_tree>> roots;
        std::lock_guard lock(registry);
        std::erase_if(roots, [](const auto& item) { return item.second.expired(); });
        auto& slot = roots[{root_, service_state_}];
        disk_ = slot.lock();
        if (!disk_)
            slot = disk_ = std::make_shared<disk_tree>();
    });
    std::lock_guard held(disk_->mutex);
    if (disk_->listing && disk_->listing->get()->current())
        return disk_->listing;
    auto directory = std::make_shared<engine::derived<directory_snapshot>>("edit.disk", root_.generic_string());
    directory->demand([&] {
        auto result = std::make_shared<directory_snapshot>();
        const auto remember = [&](const fs::path& path, const entry& file) {
            if (file->directory) {
                std::error_code error;
                const auto stamp = fs::last_write_time(file->backing, error);
                if (!error)
                    result->directories.emplace_back(file->backing, stamp);
            }
            result->entries.emplace(path.generic_string(), file);
        };
        auto base = std::make_shared<node>(root_, true);
        remember({}, base);
        walk(base, {}, remember);
        return result;
    });
    return disk_->listing = std::move(directory);
}

auto workspace::overlay(const entry& tree, const std::shared_ptr<const directory_snapshot>& disk) const -> std::shared_ptr<const directory_snapshot> {
    std::shared_ptr<directory_snapshot> result;
    const auto update = [&]() -> auto& {
        if (!result) {
            result = std::make_shared<directory_snapshot>();
            result->entries = disk->entries;
        }
        return result->entries;
    };
    const auto apply = [&](this const auto& self, const entry& dir, const fs::path& prefix) -> void {
        for (const auto& [name, child] : dir->children) {
            if (excluded(name, child))
                continue;
            const auto path = prefix / name;
            auto key = path.generic_string();
            if (!child || (child->directory && !child->backing.empty() && child->backing != root_ / path)) {
                auto& files = update();
                files.erase(key);
                const auto subtree = key + "/";
                for (auto it = files.lower_bound(subtree); it != files.end() && it->first.starts_with(subtree);)
                    it = files.erase(it);
                if (child) {
                    files.emplace(key, child);
                    walk(child, path, [&](const fs::path& at, const entry& file) { files.emplace(at.generic_string(), file); });
                }
            } else {
                auto at = disk->entries.find(key);
                if (at == disk->entries.end() || at->second->directory != child->directory)
                    update().insert_or_assign(key, child);
                if (child->directory)
                    self(child, path);
            }
        }
    };
    apply(tree, {});
    return result ? result : disk;
}

auto workspace::listing(const entry& tree) -> std::shared_ptr<const directory_snapshot> {
    const auto disk = disk_listing();
    return tree->facts->derive<directory_snapshot>("edit.layout", std::to_string(disk->get()->facts.generation), [&] { return overlay(tree, disk->get()); });
}
auto workspace::list(const entry& tree, std::string_view prefix) -> std::vector<std::string> {
    const auto pattern = prefix.empty() ? std::string{"*"} : std::format("*:{}/", prefix);
    return listing(tree)->select(pattern)->paths;
}
}
