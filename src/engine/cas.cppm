export module cas;
import std;
import content;
import durability;
import coroutine;
import singleflight;
import storage;
import repetitions;

export namespace cas {
enum class layout : std::uint8_t { file, packed };

struct cache_statistics {
    std::uint64_t entries{}, bytes{}, hits{}, misses{}, evictions{}, evicted_bytes{};
};

struct operation_statistics {
    std::uint64_t count{}, bytes{}, time_ns{};
};

struct local_statistics {
    operation_statistics reads{}, writes{}, avoided_writes{};
    operation_statistics pack_commits{};
    std::uint64_t packed_blocks{};
};

struct store_statistics {
    cache_statistics memory{};
    local_statistics local{};
};

template <class element_type> class hot_cache {
    struct entry {
        std::shared_ptr<const element_type> value;
        std::uint64_t bytes;
        std::list<std::string>::iterator position;
    };
    using entries = std::unordered_map<std::string, entry>;

public:
    auto find(const std::string& id) -> std::shared_ptr<const element_type> {
        const auto found = entries_.find(id);
        if (found == entries_.end()) [[unlikely]] {
            ++misses_;
            return {};
        }
        ++hits_;
        recent_.splice(recent_.begin(), recent_, found->second.position);
        return found->second.value;
    }
    void put(const std::string& id, std::shared_ptr<const element_type> value, std::uint64_t bytes, std::uint64_t budget) {
        erase(id);
        if (bytes > budget) [[unlikely]]
            return;
        recent_.push_front(id);
        entries_.emplace(id, entry{std::move(value), bytes, recent_.begin()});
        bytes_ += bytes;
        while (bytes_ > budget) {
            const auto expired = entries_.find(recent_.back());
            ++evictions_;
            evicted_bytes_ += expired->second.bytes;
            erase(expired);
        }
    }
    void erase(const std::string& id) {
        const auto found = entries_.find(id);
        if (found != entries_.end())
            erase(found);
    }
    auto statistics() const noexcept -> cache_statistics {
        return {.entries = entries_.size(), .bytes = bytes_, .hits = hits_, .misses = misses_, .evictions = evictions_, .evicted_bytes = evicted_bytes_};
    }

private:
    void erase(typename entries::iterator found) {
        bytes_ -= found->second.bytes;
        recent_.erase(found->second.position);
        entries_.erase(found);
    }

    entries entries_;
    std::list<std::string> recent_;
    std::uint64_t bytes_{}, hits_{}, misses_{}, evictions_{}, evicted_bytes_{};
};

using blob = std::shared_ptr<const std::string>;

inline auto read_blob(const std::filesystem::path& path) -> blob {
    std::ifstream input{path, std::ios::binary | std::ios::ate};
    const auto size = input.tellg();
    if (size < 0) [[unlikely]]
        return {};
    auto bytes = std::make_shared<std::string>();
    bytes->resize_and_overwrite(static_cast<std::size_t>(size), [&](char* data, std::size_t) {
        input.seekg(0);
        input.read(data, static_cast<std::streamsize>(size));
        return static_cast<std::size_t>(input.gcount());
    });
    return input ? std::move(bytes) : blob{};
}

class memory {
public:
    explicit memory(std::uint64_t budget) : budget_(budget) {}

    auto statistics() const -> cache_statistics {
        std::lock_guard held(mutex_);
        return hot_.statistics();
    }

    auto find(const content::hash& digest) -> blob {
        std::lock_guard held(mutex_);
        return hot_.find(digest.str());
    }
    void keep(const content::hash& digest, blob bytes) {
        const auto size = bytes->size();
        std::lock_guard held(mutex_);
        hot_.put(digest.str(), std::move(bytes), size, budget_);
    }
    template <execution::scheduler scheduler_type> auto get(scheduler_type, content::hash digest) -> coroutine::task<blob> { co_return find(digest); }
    template <execution::scheduler scheduler_type> auto put(scheduler_type, content::hash digest, blob bytes) -> coroutine::task<> {
        keep(digest, std::move(bytes));
        co_return;
    }

private:
    mutable std::mutex mutex_;
    hot_cache<std::string> hot_;
    std::uint64_t budget_;
};
}

namespace cas {
class operations {
public:
    using clock = std::chrono::steady_clock;

    void record(std::uint64_t bytes, clock::time_point started) noexcept {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - started).count();
        bytes_.fetch_add(bytes, std::memory_order_relaxed);
        time_ns_.fetch_add(static_cast<std::uint64_t>(elapsed), std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
    }

    auto statistics() const noexcept -> operation_statistics {
        return {.count = count_.load(std::memory_order_relaxed),
                .bytes = bytes_.load(std::memory_order_relaxed),
                .time_ns = time_ns_.load(std::memory_order_relaxed)};
    }

private:
    std::atomic<std::uint64_t> count_{}, bytes_{}, time_ns_{};
};

class pack {
    struct batch {
        std::vector<storage::sqlite_blocks::block> blocks;
        std::exception_ptr failure;
    };

    std::atomic<bool> opened_{};
    std::once_flag opening_;
    std::mutex known_mutex_;
    std::unordered_set<std::string> known_;
    void remember(const std::string& key) {
        std::lock_guard lock(known_mutex_);
        if (known_.size() >= 65536) [[unlikely]]
            known_.erase(known_.begin());
        known_.insert(key);
    }
    std::optional<storage::sqlite_blocks> database_;
    std::mutex queue_, writer_;
    std::shared_ptr<batch> pending_;
    coroutine::singleflight<std::shared_ptr<batch>, void> commits_in_flight_;

    auto open(const std::filesystem::path& path) -> storage::sqlite_blocks& {
        std::call_once(opening_, [&] {
            database_.emplace(path);
            opened_.store(true);
        });
        return *database_;
    }

public:
    operations commits;
    std::atomic<std::uint64_t> inserted{};

    auto contains(const content::hash& digest) -> bool {
        std::lock_guard lock(known_mutex_);
        return known_.contains(digest.str());
    }
    auto find(const std::filesystem::path& path, const content::hash& digest) -> blob {
        if (!opened_.load() && !std::filesystem::exists(path)) [[unlikely]]
            return {};
        auto result = open(path).find(digest.view());
        if (result) [[likely]]
            remember(digest.str());
        return result;
    }

    void forget(const std::filesystem::path& path, const content::hash& digest) {
        open(path).erase(digest.view());
        std::lock_guard lock(known_mutex_);
        known_.erase(digest.str());
    }

    template <execution::scheduler scheduler_type>
    auto insert(scheduler_type scheduler, execution::thread_pool& pool, const std::filesystem::path& root, content::hash digest, blob bytes)
        -> coroutine::task<bool> {
        if (contains(digest)) [[likely]]
            co_return false;
        std::shared_ptr<batch> group;
        std::size_t position;
        {
            std::lock_guard lock(queue_);
            if (!pending_)
                pending_ = std::make_shared<batch>();
            group = pending_;
            position = group->blocks.size();
            group->blocks.push_back({digest.str(), std::move(bytes)});
        }
        co_await coroutine::under(coroutine::stop_token{}, commits_in_flight_.run(group, scheduler, [this, scheduler, &pool, &root, group] {
            return commit(scheduler, pool, root, group);
        }));
        co_return group->blocks[position].inserted;
    }

private:
    template <execution::scheduler scheduler_type>
    auto commit(scheduler_type scheduler, execution::thread_pool& pool, const std::filesystem::path& root, std::shared_ptr<batch> group) -> coroutine::task<> {
        co_await io::blocking(scheduler, pool, [&] {
            std::lock_guard writing(writer_);
            {
                std::lock_guard lock(queue_);
                if (group != pending_) [[unlikely]] {
                    if (group->failure) [[unlikely]]
                        std::rethrow_exception(group->failure);
                    return;
                }
                pending_.reset();
            }
            const auto started = operations::clock::now();
            try {
                auto& db = open(root / "blocks.sqlite");
                if (group->blocks.size() != 1 || !db.contains(group->blocks.front().digest))
                    db.insert(group->blocks);
                for (const auto& block : group->blocks)
                    remember(block.digest);
                std::uint64_t count = 0, size = 0;
                for (const auto& block : group->blocks)
                    if (block.inserted) {
                        ++count;
                        size += block.bytes->size();
                    }
                inserted.fetch_add(count, std::memory_order_relaxed);
                commits.record(size, started);
            } catch (...) {
                group->failure = std::current_exception();
                throw;
            }
        });
    }
};

struct directory_state {
    operations reads, writes, avoided_writes;
    pack blocks;
    std::mutex mutex;
    struct write {
        std::once_flag once;
        std::size_t users{};
    };
    std::map<content::hash, write> pending;
    struct request {
        directory_state& owner;
        const content::hash& key;
        write& active;
        ~request() {
            std::lock_guard held(owner.mutex);
            if (!--active.users)
                owner.pending.erase(key);
        }
    };
    auto acquire(const content::hash& key) -> request {
        std::lock_guard held(mutex);
        auto& active = pending[key];
        ++active.users;
        return {*this, key, active};
    }
};

auto shared_state_of(const std::filesystem::path& path) -> std::shared_ptr<directory_state> {
    const auto identity = std::filesystem::canonical(path);
    static std::mutex mutex;
    static std::map<std::filesystem::path, std::weak_ptr<directory_state>> active;
    std::lock_guard held(mutex);
    auto& at = active[identity];
    if (auto existing = at.lock())
        return existing;
    auto created = std::make_shared<directory_state>();
    at = created;
    return created;
}
}

export namespace cas {
class directory {
public:
    explicit directory(std::filesystem::path root, std::shared_ptr<engine::repetitions> recorder = {})
        : root_(std::move(root)), recorder_(std::move(recorder)) {
        std::filesystem::create_directories(root_);
        shared_ = shared_state_of(root_);
    }
    auto root() const -> const std::filesystem::path& { return root_; }

    auto statistics() const noexcept -> local_statistics {
        return {.reads = shared_->reads.statistics(),
                .writes = shared_->writes.statistics(),
                .avoided_writes = shared_->avoided_writes.statistics(),
                .pack_commits = shared_->blocks.commits.statistics(),
                .packed_blocks = shared_->blocks.inserted.load(std::memory_order_relaxed)};
    }

    auto path(const content::hash& digest) const -> std::filesystem::path {
        if (!content::is_hash(digest)) [[unlikely]]
            throw std::invalid_argument("expected a SHA-256 digest as content store key");
        return root_ / digest.str();
    }
    auto load(const content::hash& digest, bool packed_first = false) const -> blob {
        const auto started = operations::clock::now();
        const auto target = path(digest);
        const auto packed = root_ / "blocks.sqlite";
        const bool prefer_pack = packed_first || shared_->blocks.contains(digest);
        if (prefer_pack) {
            if (auto block = shared_->blocks.find(packed, digest)) [[likely]] {
                if (content::hash_of(*block) == digest) [[likely]] {
                    shared_->reads.record(block->size(), started);
                    return block;
                }
                shared_->blocks.forget(packed, digest);
            }
        }
        auto bytes = read_blob(target);
        if (bytes && content::hash_of(*bytes) != digest) [[unlikely]] {
            std::error_code ignored;
            std::filesystem::remove(target, ignored);
            bytes = {};
        }
        if (!prefer_pack && !bytes && (bytes = shared_->blocks.find(root_ / "blocks.sqlite", digest)) && content::hash_of(*bytes) != digest) [[unlikely]] {
            shared_->blocks.forget(root_ / "blocks.sqlite", digest);
            bytes = {};
        }
        if (!bytes) [[unlikely]]
            return {};
        shared_->reads.record(bytes->size(), started);
        return bytes;
    }
    template <execution::scheduler scheduler_type>
    auto pack(scheduler_type scheduler, execution::thread_pool& pool, content::hash digest, blob bytes) const -> coroutine::task<> {
        const auto started = operations::clock::now();
        const auto size = bytes->size();
        const auto stored = co_await shared_->blocks.insert(scheduler, pool, root_, digest, std::move(bytes));
        if (stored && recorder_)
            recorder_->stored(digest);
        (stored ? shared_->writes : shared_->avoided_writes).record(size, started);
    }

private:
    template <class writer> auto ensure(const content::hash& digest, std::optional<std::uint64_t> expected, writer write) const -> std::filesystem::path {
        const auto target = path(digest);
        const auto started = operations::clock::now();
        const auto present = [&] {
            std::error_code missing;
            const auto size = std::filesystem::file_size(target, missing);
            if (missing || (expected && size != *expected))
                return false;
            shared_->avoided_writes.record(size, started);
            return true;
        };
        if (present()) [[likely]]
            return target;
        const auto request = shared_->acquire(digest);
        std::call_once(request.active.once, [&] {
            if (!present()) [[likely]] {
                shared_->writes.record(write(target), started);
                if (recorder_) [[unlikely]]
                    recorder_->stored(digest);
            }
        });
        return target;
    }

public:
    template <class producer> auto materialize(const content::hash& digest, producer supply) const -> std::filesystem::path {
        return ensure(digest, {}, [&](const auto& target) {
            const auto bytes = supply();
            durability::durable_write(target, *bytes);
            return bytes->size();
        });
    }

    void save(const content::hash& digest, std::span<const std::string_view> chunks) const {
        std::uint64_t size = 0;
        for (const auto chunk : chunks)
            size += chunk.size();
        ensure(digest, size, [&](const auto& target) {
            durability::durable_write(target, chunks);
            return size;
        });
    }
    void save(const content::hash& digest, std::string_view bytes) const { save(digest, std::span{&bytes, 1}); }
    auto save(std::string_view bytes) const -> content::hash {
        auto digest = content::hash_of(bytes);
        save(digest, bytes);
        return digest;
    }

private:
    std::filesystem::path root_;
    std::shared_ptr<engine::repetitions> recorder_;
    std::shared_ptr<directory_state> shared_;
};

class local {
public:
    local(directory files, execution::thread_pool& pool) : files_(std::move(files)), pool_(pool) {}
    auto pool() const -> execution::thread_pool& { return pool_.get(); }
    auto files() const -> const directory& { return files_; }
    auto statistics() const noexcept -> local_statistics { return files_.statistics(); }

    template <execution::scheduler scheduler_type> auto get(scheduler_type scheduler, content::hash digest, bool packed = false) -> coroutine::task<blob> {
        co_return co_await io::blocking(std::move(scheduler), pool_.get(),
                                        [files = files_, digest = std::move(digest), packed] { return files.load(digest, packed); });
    }
    template <execution::scheduler scheduler_type>
    auto put(scheduler_type scheduler, content::hash digest, blob bytes, layout placement = layout::file) -> coroutine::task<> {
        if (placement == layout::packed && bytes->size() <= (64u << 10))
            co_await files_.pack(scheduler, pool_.get(), std::move(digest), std::move(bytes));
        else
            co_await io::blocking(std::move(scheduler), pool_.get(),
                                  [files = files_, digest = std::move(digest), bytes = std::move(bytes)] { files.save(digest, *bytes); });
    }

private:
    directory files_;
    std::reference_wrapper<execution::thread_pool> pool_;
};

class store {
public:
    store(memory& hot, local& cold) : hot_(hot), cold_(cold) {}
    auto local_files() const -> const directory& { return cold_.files(); }
    auto statistics() const -> store_statistics { return {hot_.statistics(), cold_.statistics()}; }

    template <execution::scheduler scheduler_type> auto get(scheduler_type scheduler, content::hash digest) -> coroutine::task<blob> {
        if (auto hit = co_await hot_.get(scheduler, digest)) [[likely]]
            co_return hit;
        co_return co_await flights_.run(digest, scheduler, [this, scheduler, digest]() -> coroutine::task<blob> {
            auto bytes = co_await cold_.get(scheduler, digest);
            if (bytes) [[likely]]
                co_await hot_.put(scheduler, digest, bytes);
            co_return bytes;
        });
    }

    template <execution::scheduler scheduler_type>
    auto put(scheduler_type scheduler, content::hash digest, blob bytes, layout placement = layout::file) -> coroutine::task<> {
        co_await cold_.put(scheduler, digest, bytes, placement);
        co_await hot_.put(scheduler, digest, std::move(bytes));
    }

    template <execution::scheduler scheduler_type>
    auto put(scheduler_type scheduler, blob bytes, layout placement = layout::file) -> coroutine::task<content::hash> {
        auto digest = co_await io::blocking(scheduler, cold_.pool(), [&] { return content::hash_of(*bytes); });
        co_await put(scheduler, digest, std::move(bytes), placement);
        co_return digest;
    }

    template <execution::scheduler scheduler_type> auto load_result(scheduler_type scheduler, content::hash digest) -> coroutine::task<blob> {
        return flights_.run(digest, scheduler, [this, scheduler, digest] { return cold_.get(scheduler, digest, true); });
    }

    template <execution::scheduler scheduler_type> auto save_result(scheduler_type scheduler, content::hash digest, blob bytes) -> coroutine::task<> {
        return cold_.put(scheduler, std::move(digest), std::move(bytes), layout::packed);
    }

    template <execution::scheduler scheduler_type> auto shutdown(scheduler_type scheduler) -> coroutine::task<> {
        return flights_.shutdown(std::move(scheduler));
    }

private:
    memory& hot_;
    local& cold_;
    coroutine::singleflight<content::hash, blob> flights_;
};
}
