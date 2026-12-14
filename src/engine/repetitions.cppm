export module repetitions;
import std;
import content;
import spdlog;

export namespace engine {
class repetitions {
public:
    struct counts {
        std::size_t extractions{}, repeated_extractions{}, runs{}, repeated_runs{}, repeated_results{}, products{}, repeated_products{}, writes{},
            repeated_writes{};
    };

    void realized(std::string_view action, std::string_view subject, std::uint64_t generation) {
        std::lock_guard guard(mutex_);
        auto& row = actions_[std::string{action}];
        ++row.runs;
        row.repeated_runs += !resident_inputs_.emplace(action, subject, generation).second;
        nodes_.emplace_back(action, subject);
    }

    void completed(std::string_view action, std::string_view subject, const content::hash& input, std::string_view reads, const content::hash& output) {
        std::lock_guard guard(mutex_);
        auto& row = actions_[std::string{action}];
        ++row.runs;
        row.repeated_runs += !inputs_.emplace(action, subject, input, reads).second;
        auto [prior, first] = results_.try_emplace(output, action, subject);
        if (!first) {
            ++row.repeated_results;
            spdlog::info("  equal result {} {} and {} {}", prior->second.first, prior->second.second, action, subject);
        }
    }

    void extracted(std::string_view action, std::string_view subject, const content::hash& output) {
        std::lock_guard guard(mutex_);
        auto& row = actions_[std::format("{}.extract", action)];
        ++row.extractions;
        row.repeated_extractions += !extractions_.emplace(action, subject, output).second;
    }

    void published(std::string_view action, const content::hash& product) {
        std::lock_guard guard(mutex_);
        auto& row = actions_[std::string{action}];
        ++row.products;
        row.repeated_products += !products_.insert(product).second;
    }

    void stored(const content::hash& product) {
        std::lock_guard guard(mutex_);
        ++disk_.writes;
        disk_.repeated_writes += !written_.insert(product).second;
    }

    auto realized_nodes() -> std::vector<std::pair<std::string, std::string>> {
        std::lock_guard guard(mutex_);
        return nodes_;
    }

    auto observed() -> std::size_t {
        std::lock_guard guard(mutex_);
        return duplicates_;
    }

    auto report(std::string_view phase) -> counts {
        std::lock_guard guard(mutex_);
        auto total = std::exchange(disk_, counts{});
        spdlog::info("{}", phase);
        for (const auto& [action, row] : actions_) {
            if (row.extractions) {
                spdlog::info("  {} calls {} same subject and result {}", action, row.extractions, row.repeated_extractions);
                total.extractions += row.extractions;
                total.repeated_extractions += row.repeated_extractions;
            }
            if (row.runs || row.products)
                spdlog::info("  {} runs {} repeated {} repeated results {} products {} repeated {}", action, row.runs, row.repeated_runs, row.repeated_results,
                             row.products, row.repeated_products);
            total.runs += row.runs;
            total.repeated_runs += row.repeated_runs;
            total.repeated_results += row.repeated_results;
            total.products += row.products;
            total.repeated_products += row.repeated_products;
        }
        duplicates_ += total.repeated_extractions + total.repeated_runs + total.repeated_results + total.repeated_products + total.repeated_writes;
        actions_.clear();
        spdlog::info("  total runs {} repeated {} repeated results {} products {} repeated {} writes {} repeated {}", total.runs, total.repeated_runs,
                     total.repeated_results, total.products, total.repeated_products, total.writes, total.repeated_writes);
        return total;
    }

private:
    std::mutex mutex_;
    std::set<std::tuple<std::string, std::string, std::uint64_t>, std::less<>> resident_inputs_;
    std::vector<std::pair<std::string, std::string>> nodes_;
    std::map<std::string, counts, std::less<>> actions_;
    counts disk_;
    std::size_t duplicates_{};
    std::set<std::tuple<std::string, std::string, content::hash, std::string>> inputs_;
    std::set<std::tuple<std::string, std::string, content::hash>> extractions_;
    std::map<content::hash, std::pair<std::string, std::string>> results_;
    std::set<content::hash> products_, written_;
};
}
