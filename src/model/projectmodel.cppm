export module projectmodel;
import std;
import canonical;
import content;

export namespace projectmodel {
struct inputs {
    std::map<std::string, content::hash> files{};
    content::hash digest{};
};

struct source_layout {
    std::vector<std::string> paths;
    content::hash digest;

    auto materialize(std::span<const content::hash> digests) const -> std::shared_ptr<const inputs> {
        std::lock_guard held(mutex_);
        if (latest_ && std::ranges::equal(latest_->files | std::views::values, digests))
            return latest_;
        auto result = std::make_shared<inputs>();
        for (const auto& [path, digest] : std::views::zip(paths, digests))
            result->files.emplace_hint(result->files.end(), path, digest);
        result->digest = content::hash_of(canonical::write(result->files));
        latest_ = result;
        return result;
    }

private:
    mutable std::mutex mutex_;
    mutable std::shared_ptr<const inputs> latest_;
};

class source_filter {
public:
    static constexpr std::string_view everything = "*";
    explicit source_filter(std::string_view spelled) {
        if (const auto split = spelled.find(':'); split != spelled.npos) {
            prefix_ = spelled.substr(split + 1);
            spelled = spelled.substr(0, split);
        }
        for (const auto part : std::views::split(spelled, ','))
            if (const std::string_view item{part.begin(), part.end()}; item == everything)
                all_ = true;
            else if (!item.empty())
                (item.starts_with('.') ? extensions_ : names_).emplace(item);
    }
    auto matches(std::string_view path) const -> bool {
        if (!path.starts_with(prefix_))
            return false;
        const auto name = path.substr(path.rfind('/') + 1);
        if (all_ || names_.contains(name) || extensions_.contains(name))
            return true;
        const auto dot = name.rfind('.');
        return dot != std::string_view::npos && dot != 0 && extensions_.contains(name.substr(dot));
    }

private:
    std::set<std::string, std::less<>> extensions_, names_;
    std::string prefix_;
    bool all_ = false;
};

struct source_set {
    std::string_view pattern = "*";
};

}
