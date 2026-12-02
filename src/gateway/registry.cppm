export module registry;
import constants;
import std;
export import utility;
import coroutine;
import content;
import configuration;
import usage;
import knowledge;
import durability;
import protocol;
import client;
import async;
import native;
import delivery;
import projectmodel;
import publiccache;
import constants;

export namespace storage {
struct project_ctx {
    const config::document& config;
    config::effective settings;
    usage::ledger& ledger;
};

class registry {
public:
    registry(cores::context<native::scheduler>& rt, std::filesystem::path storage, const config::slots& config, execution::thread_pool& pool,
             net::ip::tcp::endpoint source, const std::optional<config::public_shard_settings>& public_shards = {})
        : rt_(rt), storage_(std::move(storage)), lock_(storage_, "storage"), config_(config), pool_(pool), source_(source) {
        if (public_shards)
            public_cache_.emplace(*public_shards, storage_);
    }

    auto shard_cache() -> public_shards::cache* { return public_cache_ ? &*public_cache_ : nullptr; }
    auto disk_pool() -> execution::thread_pool& { return pool_; }
    auto scheduler(std::size_t core) -> native::scheduler& { return rt_.get_scheduler(core); }

    std::function<void()> changed;

    auto pin_exports(std::size_t here, std::set<std::string, std::less<>> ids) -> coroutine::task<delivery::pins> {
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, ids = std::move(ids)] {
            std::lock_guard held{exports_mutex_};
            delivery::pins pins;
            for (const auto& id : ids)
                export_retention_.acquire(id, pins);
            return pins;
        });
    }

    auto has_export(std::size_t here, content::hash digest, std::uint64_t size) -> coroutine::task<bool> {
        if (!content::is_hash(digest))
            co_return false;
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, digest, size] {
            std::lock_guard held{exports_mutex_};
            const auto path = storage_ / ".exports/blobs" / digest.view();
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(path, ec);
            if (ec || !std::filesystem::is_regular_file(status))
                return false;
            const auto stored = std::filesystem::file_size(path, ec);
            if (ec || stored != size)
                return false;
            std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
            return !ec;
        });
    }

    auto receive_export(std::size_t here, jobs::source_part part) -> coroutine::task<> {
        co_await io::blocking(rt_.get_scheduler(here), pool_, [this, part = std::move(part)] {
            if (!content::is_hash(part.digest))
                throw std::invalid_argument("invalid export digest");
            std::shared_ptr<std::mutex> receiver;
            {
                std::lock_guard held{exports_mutex_};
                std::erase_if(export_receivers_, [](const auto& item) { return item.second.expired(); });
                auto& slot = export_receivers_[part.digest.str()];
                receiver = slot.lock();
                if (!receiver)
                    slot = receiver = std::make_shared<std::mutex>();
                collect_exports();
            }
            std::lock_guard receiving{*receiver};
            const auto storage = storage_ / ".exports/blobs";
            {
                std::lock_guard held{exports_mutex_};
                const auto target = storage / part.digest.view();
                if (std::filesystem::is_regular_file(std::filesystem::symlink_status(target)) && std::filesystem::file_size(target) == part.total) {
                    std::filesystem::last_write_time(target, std::filesystem::file_time_type::clock::now());
                    return;
                }
            }
            if (!delivery::stage(storage, part))
                return;
            delivery::verify(storage, part.digest, part.total);
            std::lock_guard held{exports_mutex_};
            delivery::publish(storage, part.digest);
        });
    }

    auto export_report(std::size_t here, std::string project, std::string name, std::string bytes) -> coroutine::task<builds::exported_file> {
        if (bytes.size() > constants::export_bytes)
            throw std::length_error("query report exceeds the artifact size limit");
        auto [file, pin] = co_await io::blocking(rt_.get_scheduler(here), pool_, [this, name = std::move(name), bytes = std::move(bytes)] {
            builds::exported_file file{.name = name, .path = name, .digest = content::hash_of(bytes), .size = bytes.size()};
            std::lock_guard held{exports_mutex_};
            delivery::pins pin;
            export_retention_.acquire(file.digest.str(), pin);
            const auto path = storage_ / ".exports/blobs" / file.digest.view();
            if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path))) {
                std::filesystem::create_directories(path.parent_path());
                durability::durable_write(path, bytes);
                delivery::readonly(path);
            }
            return std::pair{std::move(file), std::move(pin)};
        });
        std::vector<builds::exported_file> files;
        files.push_back(std::move(file));
        auto granted = co_await grant_exports(here, std::move(project), std::move(files));
        co_return std::move(granted.front());
    }

    auto grant_exports(std::size_t here, std::string project, std::vector<builds::exported_file> files) -> coroutine::task<std::vector<builds::exported_file>> {
        try {
            config::resolve(*config_.current(here), project);
            content::checked_name(project);
        } catch (const std::exception& error) {
            for (auto& file : files)
                if (file.delivery_error.empty())
                    file.delivery_error = std::string{error.what()}.substr(0, 512);
            co_return files;
        }
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, project, files = std::move(files)] mutable {
            std::lock_guard held{exports_mutex_};
            collect_exports();
            const auto directory = storage_ / ".exports/projects" / project;
            for (auto& file : files) {
                if (!file.delivery_error.empty())
                    continue;
                try {
                    std::filesystem::create_directories(directory);
                    if (!content::is_hash(file.digest))
                        throw std::invalid_argument("invalid export digest");
                    for (const auto& object : file.objects) {
                        if (!content::is_hash(object.digest) || std::filesystem::file_size(storage_ / ".exports/blobs" / object.digest.view()) != object.size)
                            throw std::runtime_error("model object is no longer available");
                    }
                    const auto blob = storage_ / ".exports/blobs" / file.digest.view();
                    if (std::filesystem::file_size(blob) != file.size)
                        throw std::runtime_error("export size mismatch");
                    std::filesystem::last_write_time(blob, std::filesystem::file_time_type::clock::now());
                    std::error_code ec;
                    const auto granted = directory / file.digest.view();
                    if (std::filesystem::exists(granted) && !std::filesystem::equivalent(blob, granted))
                        durability::remove_file(granted);
                    std::filesystem::create_hard_link(blob, granted, ec);
                    if (ec && ec != std::errc::file_exists)
                        throw std::filesystem::filesystem_error("grant export", blob, ec);
                } catch (const std::exception& error) {
                    file.delivery_error = std::string{error.what()}.substr(0, 512);
                }
            }
            return files;
        });
    }

    auto retain_models(std::size_t here, std::vector<builds::exported_file> models) -> coroutine::task<std::vector<builds::exported_file>> {
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, models = std::move(models)] mutable {
            std::lock_guard held{exports_mutex_};
            for (auto& file : models) {
                if (!file.delivery_error.empty())
                    continue;
                try {
                    const auto refs = delivery::retain_model(storage_ / ".exports/blobs", file.digest);
                    std::map<content::hash, std::uint64_t> expected, supplied;
                    for (const auto& ref : refs)
                        expected.emplace(ref.digest, ref.size);
                    for (const auto& ref : file.objects)
                        supplied.emplace(ref.digest, ref.size);
                    if (expected != supplied)
                        throw std::invalid_argument("model transfer references differ from its contents");
                } catch (const std::exception& error) {
                    file.delivery_error = std::string{error.what()}.substr(0, 512);
                }
            }
            return models;
        });
    }

    auto read_model(std::size_t here, std::string project, jobs::model_read request) -> coroutine::task<jobs::source_bytes> {
        config::resolve(*config_.current(here), project);
        content::checked_name(project);
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, project, request] {
            std::lock_guard held{exports_mutex_};
            collect_exports();
            if (!content::is_hash(request.model) || !std::filesystem::is_regular_file(storage_ / ".exports/projects" / project / request.model.view()))
                throw std::invalid_argument("model is not available to this project");
            const auto blobs = storage_ / ".exports/blobs";
            const auto refs = delivery::references(blobs, request.model);
            if (std::ranges::find(refs, request.object.digest, &builds::exported_object::digest) == refs.end())
                throw std::invalid_argument("object is not referenced by this model");
            std::filesystem::last_write_time(blobs / request.model.view(), std::filesystem::file_time_type::clock::now());
            return delivery::read(blobs, request.object);
        });
    }

    auto read_export(std::size_t here, std::string project, jobs::export_read request) -> coroutine::task<jobs::source_bytes> {
        config::resolve(*config_.current(here), project);
        content::checked_name(project);
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, project, request] {
            std::lock_guard held{exports_mutex_};
            collect_exports();
            return delivery::read(storage_ / ".exports/projects" / project, request);
        });
    }

    auto node(std::size_t here, std::string project, nodes::node_request request, worlds::actor actor, bool reading) -> coroutine::task<nodes::node_reply> {
        // The source opens a repository for any project it is asked about, so only configured projects reach it.
        auto doc = config_.current(here);
        if (!doc->find(project))
            throw config::not_found(std::format("unknown project '{}'", project));
        // Limits come from the configuration, whatever the caller sent.
        auto limits = config::resolve(*doc, project).limits;
        request.file_limit = limits.max_file_bytes;
        request.session_idle = limits.session_idle_seconds;
        request.project_limit = limits.max_project_bytes;
        request.workspace_limit = limits.max_workspace_bytes;
        auto out = co_await remote(here, jobs::node_call{std::move(project), jobs::source_identity(actor), std::move(request), reading});
        if (!reading && changed)
            changed();
        co_return out;
    }

    // What the source stores for each project.
    auto usage(std::size_t here, worlds::actor actor, bool coordination = false) -> coroutine::task<jobs::node_usage_reply> {
        co_return co_await remote(here, jobs::node_usage{jobs::source_identity(actor), coordination});
    }

    auto capture(std::size_t here, std::string project, std::string operation, std::vector<std::string> expected, std::string intent, worlds::actor actor)
        -> coroutine::task<nodes::node_reply> {
        auto settings = config::resolve(*config_.current(here), project);
        auto out = co_await remote(here, jobs::node_capture{std::move(project), settings.ignore, jobs::source_identity(actor), std::move(operation),
                                                            std::move(expected), std::move(intent), settings.limits.max_file_bytes,
                                                            settings.limits.max_project_bytes, settings.limits.max_workspace_bytes});
        if (changed)
            changed();
        co_return out;
    }

    // Imports a directory into the project and binds it, or syncs the bound directory both ways.
    auto exchange(std::size_t here, std::string project, jobs::exchange_action action, std::string directory, worlds::actor actor)
        -> coroutine::task<jobs::exchange_reply> {
        auto settings = config::resolve(*config_.current(here), project);
        auto out =
            co_await remote(here, jobs::node_exchange{std::move(project), settings.ignore, jobs::source_identity(actor), action, std::move(directory),
                                                      settings.limits.max_file_bytes, settings.limits.max_project_bytes, settings.limits.max_workspace_bytes});
        if (out.received && changed)
            changed();
        co_return out;
    }

    // Deletes the project's history; unless `discard` is set, the source refuses while the bound directory lacks mainline changes.
    auto remove(std::size_t here, std::string project, bool discard, worlds::actor actor) -> coroutine::task<jobs::remove_reply> {
        auto out = co_await remote(here, jobs::node_remove{std::move(project), jobs::source_identity(actor), discard});
        if (out.removed && changed)
            changed();
        co_return out;
    }

    template <class F>
        requires std::copy_constructible<F>
    auto with(std::size_t here, std::string project, F f) -> coroutine::task<std::invoke_result_t<F&, project_ctx&>> {
        co_return co_await with_ledger(here, [project = std::move(project), f](usage::ledger& ledger, const config::document& d) mutable {
            project_ctx ctx{d, config::resolve(d, project), ledger};
            return f(ctx);
        });
    }

    template <class F>
        requires std::copy_constructible<F>
    auto with_semantic(std::size_t here, F f) -> coroutine::task<std::invoke_result_t<F&, semantic::store&>> {
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this, f = std::move(f)]() mutable {
            std::lock_guard held{semantic_mutex_};
            if (!semantic_)
                semantic_ = std::make_unique<semantic::store>(storage_ / ".semantic");
            const auto now = std::chrono::steady_clock::now();
            if (now >= semantic_collect_) {
                semantic_->sweep();
                semantic_collect_ = now + constants::semantic_collect_interval;
            }
            return f(*semantic_);
        });
    }

    auto semantic_resources(std::size_t here) -> coroutine::task<std::pair<std::size_t, std::uint64_t>> {
        co_return co_await io::blocking(rt_.get_scheduler(here), pool_, [this] {
            std::lock_guard held{semantic_mutex_};
            if (semantic_)
                return semantic_->resource_counts();
            return std::pair<std::size_t, std::uint64_t>{0, semantic::store::persisted_shards(storage_ / ".semantic")};
        });
    }

    // The usage ledger lives on core zero; every use of it runs there, one at a time, on the disk pool.
    template <class F>
        requires std::copy_constructible<F>
    auto with_ledger(std::size_t here, F f) -> coroutine::task<std::invoke_result_t<F&, usage::ledger&, const config::document&>> {
        if (here == 0)
            co_return co_await serial(std::move(f));
        co_return co_await cores::call(rt_.get_scheduler(here), rt_.get_scheduler(0), [this, f] { return serial(f); });
    }

    // Runs `f` on the ledger later, without waiting for it.
    template <class F> void post(std::size_t here, F f) {
        auto start = [this, f = std::move(f)] mutable {
            pending_.emplace_back(std::move(f));
            if (!draining_) {
                draining_ = true;
                rt_.spawn(0, drain());
            }
        };
        if (here == 0)
            start();
        else
            rt_.post(0, std::move(start));
    }

private:
    void collect_exports() {
        const auto now = std::chrono::steady_clock::now();
        if (now < export_collect_)
            return;
        export_collect_ = now + constants::export_collect_interval;
        const auto blobs = storage_ / ".exports/blobs";
        std::set<std::string, std::less<>> receiving;
        for (const auto& [digest, lock] : export_receivers_)
            if (!lock.expired())
                receiving.insert(digest);
        auto retained = export_retention_.roots();
        // Export callers hold exports_mutex_; keep the storage lock order
        // exports -> semantic for both persistent and active shard roots.
        {
            std::lock_guard held{semantic_mutex_};
            if (!semantic_)
                semantic_ = std::make_unique<semantic::store>(storage_ / ".semantic");
            auto artifacts = semantic_->artifact_roots();
            retained.insert(artifacts.begin(), artifacts.end());
        }
        auto errors = delivery::collect(blobs, constants::export_retention, constants::export_cache_bytes, receiving, retained);
        std::error_code ec;
        for (const auto& project : std::filesystem::directory_iterator(storage_ / ".exports/projects", ec)) {
            if (!std::filesystem::is_directory(project.symlink_status(ec)) || ec)
                continue;
            for (const auto& file : std::filesystem::directory_iterator(project.path(), ec)) {
                if (!std::filesystem::is_regular_file(file.symlink_status(ec)) || ec || !content::is_hash(file.path().filename().string()))
                    continue;
                const auto blob = blobs / file.path().filename();
                try {
                    if (!std::filesystem::exists(blob))
                        durability::remove_file(file.path());
                    else if (!std::filesystem::equivalent(blob, file.path())) {
                        durability::remove_file(file.path());
                        std::filesystem::create_hard_link(blob, file.path());
                    }
                } catch (const std::exception& failure) {
                    errors.push_back(file.path().string() + ": " + failure.what());
                }
            }
            std::filesystem::remove(project.path(), ec);
        }
        for (const auto& error : errors)
            std::println(std::cerr, "export collection: {}", error);
    }

    template <class Request> auto remote(std::size_t here, Request request) -> coroutine::task<jobs::reply_t<Request>> {
        auto stop = co_await coroutine::current_token;
        try {
            co_return co_await io::blocking(rt_.get_scheduler(here), pool_,
                                            [this, request = std::move(request), stop]() mutable { return source::call(source_, std::move(request), stop); });
            // NOLINTNEXTLINE(bugprone-empty-catch): stop requested; fall through to the stop token
        } catch (const source::stopped&) {
        }
        co_await coroutine::stop;
        std::unreachable();
    }

    auto drain() -> coroutine::task<> {
        struct reset {
            bool& value;
            ~reset() { value = false; }
        } done{draining_};
        do {
            co_await serial([](usage::ledger&, const config::document&) {});
        } while (!pending_.empty());
    }

    template <class F> auto serial(F f) -> coroutine::task<std::invoke_result_t<F&, usage::ledger&, const config::document&>> {
        auto held = co_await ledger_lock_.lock();
        auto doc = config_.current(0);
        auto pending = std::exchange(pending_, {});
        co_return co_await io::blocking(rt_.get_scheduler(0), pool_, [this, f = std::move(f), doc, pending = std::move(pending)]() mutable {
            if (!ledger_) {
                ledger_ = std::make_unique<usage::ledger>(storage_ / constants::source_ledger_directory);
                ledger_->changed = [this] {
                    if (changed)
                        changed();
                };
                if (auto& r = ledger_->recovery())
                    logging::warn("usage ledger: " + *r);
            }
            // A refusal leaves the ledger as it was; any other failure reopens it from its log, so running builds stay counted.
            try {
                if (!pending.empty())
                    ledger_->batch([&] {
                        for (auto& record : pending)
                            record(*ledger_);
                    });
                return f(*ledger_, *doc);
            } catch (const usage::quota_exceeded&) {
                throw;
            } catch (const std::invalid_argument&) {
                throw;
            } catch (...) {
                ledger_.reset();
                throw;
            }
        });
    }

    cores::context<native::scheduler>& rt_;
    std::filesystem::path storage_;
    durability::dir_lock lock_;
    const config::slots& config_;
    execution::thread_pool& pool_;
    std::optional<public_shards::cache> public_cache_;
    net::ip::tcp::endpoint source_;
    coroutine::mutex ledger_lock_;
    std::vector<std::function<void(usage::ledger&)>> pending_;
    bool draining_ = false;
    std::unique_ptr<usage::ledger> ledger_;
    std::mutex semantic_mutex_;
    std::unique_ptr<semantic::store> semantic_;
    std::chrono::steady_clock::time_point semantic_collect_{};
    std::mutex exports_mutex_;
    delivery::retention export_retention_;
    std::map<std::string, std::weak_ptr<std::mutex>, std::less<>> export_receivers_;
    std::chrono::steady_clock::time_point export_collect_{};
};
} // namespace storage
