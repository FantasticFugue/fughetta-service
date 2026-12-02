export module server;
import std;
import json;
import native;
import coroutine;
import protocol;
import configuration;
import content;
import storage;
import engine;
import codec;
import durability;
import usage;
import package;
import constants;
import process;
import directories;

export namespace source_server {
class service {
public:
    using socket = native::socket;

    service(cores::context<native::scheduler>& rt, std::filesystem::path storage, execution::thread_pool& pool)
        : rt_(rt), storage_(std::move(storage)), lock_(storage_, "source"), pool_(pool), cores_(rt.size()), token_(jobs::source_token()),
          package_bytes_(stored(storage_ / ".packages")) {}

    auto serve(native::scheduler& io, socket peer, std::size_t core) -> coroutine::task<> {
        transport::channel<socket> chan{peer};
        transport::dispatcher<socket> dispatch;
        dispatch.on<jobs::node_call>([this, core](jobs::node_call request, auto&) { return node(core, std::move(request)); });
        dispatch.on<jobs::node_capture>([this, core](jobs::node_capture request, auto&) { return capture(core, std::move(request)); });
        dispatch.on<jobs::node_exchange>([this, core](jobs::node_exchange request, auto&) { return exchange(core, std::move(request)); });
        dispatch.on<jobs::node_remove>([this, core](jobs::node_remove request, auto&) { return remove(core, std::move(request)); });
        dispatch.on<jobs::node_usage>([this, core](jobs::node_usage request, auto&) { return usage(core, std::move(request)); });
        try {
            auto first = co_await coroutine::deadline(io, std::chrono::seconds{10}, chan.recv());
            if (!first || first->kind != jobs::code<jobs::hello>)
                co_return;
            auto hello = transport::decode<jobs::hello>(*first);
            if (!content::secure_equal(hello.auth, token_))
                co_return;
            if (hello.protocol != jobs::protocol_version) {
                co_await chan.fail(0, "gateway/source protocol mismatch");
                co_return;
            }
            // Handlers can finish after the receive loop exits. Keep the count alive until their scope joins.
            std::atomic<std::size_t> inflight{0};
            auto run_handlers = [&](coroutine::scope& handlers) -> coroutine::task<> {
                for (;;) {
                    auto frame = co_await chan.recv();
                    // Cancellation is cheap and must always reach the running call, so it never waits for a slot.
                    if (frame.kind == jobs::code<jobs::cancel>) {
                        handlers.spawn(dispatch.handle(chan, std::move(frame)));
                        continue;
                    }
                    if (inflight.load(std::memory_order_relaxed) >= constants::source_handler_limit) {
                        co_await chan.fail(frame.corr, "source handler limit reached", "source_overloaded");
                        continue;
                    }
                    inflight.fetch_add(1, std::memory_order_relaxed);
                    handlers.spawn(tracked(dispatch, chan, std::move(frame), inflight));
                }
            };
            co_await coroutine::with_scope(std::move(run_handlers));
            // NOLINTNEXTLINE(bugprone-empty-catch): the scope ending is enough on failure
        } catch (const std::exception&) {
        }
    }

    auto maintain_sessions(std::size_t core) -> coroutine::task<> {
        auto& io = rt_.get_scheduler(core);
        co_await io::blocking(io, pool_, [this] {
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(storage_ / constants::repositories_directory, ec))
                if (entry.is_directory(ec) && !entry.is_symlink(ec)) {
                    std::lock_guard lock{deadlines_mutex_};
                    deadlines_.try_emplace(entry.path(), 0);
                }
        });
        for (;;) {
            co_await execution::schedule_after(io, std::chrono::seconds{1});
            co_await io::blocking(io, pool_, [this] {
                const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                std::vector<std::filesystem::path> due;
                {
                    std::lock_guard lock{deadlines_mutex_};
                    for (const auto& [root, deadline] : deadlines_)
                        if (std::cmp_less_equal(deadline, now))
                            due.push_back(root);
                }
                for (const auto& root : due) {
                    try {
                        if (!std::filesystem::is_regular_file(root / "repository.sqlite")) {
                            std::lock_guard lock{deadlines_mutex_};
                            if (auto it = deadlines_.find(root); it != deadlines_.end() && std::cmp_less_equal(it->second, now))
                                deadlines_.erase(it);
                            continue;
                        }
                        repositories_.with(root, [&](nodes::local_node& node) {
                            node.expire_idle_sessions();
                            schedule_sessions(root, node);
                        });
                    } catch (const std::exception& e) {
                        logging::error(std::format("source session maintenance for {}: {}", root.filename().string(), e.what()));
                        std::lock_guard lock{deadlines_mutex_};
                        if (auto it = deadlines_.find(root); it != deadlines_.end() && std::cmp_less_equal(it->second, now))
                            it->second = static_cast<std::uint64_t>(now) + 30;
                    }
                }
            });
        }
    }

private:
    void schedule_sessions(const std::filesystem::path& root, nodes::local_node& node) {
        const auto next = node.session_deadline();
        std::lock_guard lock{deadlines_mutex_};
        if (next)
            deadlines_[root] = *next;
        else
            deadlines_.erase(root);
    }

    template <class S>
    static auto tracked(transport::dispatcher<S>& dispatch, transport::channel<S>& chan, transport::frame frame, std::atomic<std::size_t>& inflight)
        -> coroutine::task<> {
        struct release {
            std::atomic<std::size_t>& inflight;
            ~release() { inflight.fetch_sub(1, std::memory_order_relaxed); }
        } counted{inflight};
        co_await dispatch.handle(chan, std::move(frame));
    }

    // The gateway authenticated the caller; a workspace role authorizes source access.
    static void authorize(const jobs::source_principal& principal) {
        if (principal.issuer == "source" && principal.role == "service")
            return;
        if (principal.user.empty() || !worlds::rank(principal.role))
            throw transport::coded_error(nodes::code::permission_denied, "the caller has no role in the workspace");
    }

    struct per_core {
        std::map<std::string, std::unique_ptr<storage::project_files>, std::less<>> projects;
        std::map<std::string, std::unique_ptr<coroutine::mutex>, std::less<>> locks;
    };

    template <class F>
    auto with(std::size_t here, std::string project, std::vector<std::string> ignore, F work)
        -> coroutine::task<std::invoke_result_t<F&, storage::project_files&>> {
        config::check_name("project", project);
        auto owner = std::hash<std::string_view>{}(project) % rt_.size();
        if (owner == here)
            co_return co_await serial(owner, std::move(project), std::move(ignore), std::move(work));
        co_return co_await cores::call(rt_.get_scheduler(here), rt_.get_scheduler(owner),
                                       [this, owner, project, ignore = std::move(ignore), work] { return serial(owner, project, ignore, work); });
    }

    template <class F>
    auto serial(std::size_t core, std::string project, std::vector<std::string> ignore, F work)
        -> coroutine::task<std::invoke_result_t<F&, storage::project_files&>> {
        auto& state = cores_[core];
        auto& lock = state.locks[project];
        if (!lock)
            lock = std::make_unique<coroutine::mutex>();
        auto held = co_await lock->lock();
        auto& slot = state.projects[project];
        co_return co_await io::blocking(rt_.get_scheduler(core), pool_, [this, &slot, project, ignore, work]() mutable {
            if (!slot) {
                auto root = storage_ / project;
                if (std::filesystem::is_symlink(std::filesystem::symlink_status(root)))
                    throw std::invalid_argument("source project root goes through a symlink");
                slot = std::make_unique<storage::project_files>(project, root, std::move(ignore));
            } else
                slot->set_ignore(std::move(ignore));
            try {
                return work(*slot);
            } catch (...) {
                slot.reset();
                throw;
            }
        });
    }

    // The bytes a project's node repository holds on disk, its whole history included.
    static auto stored(const std::filesystem::path& repository) -> std::uint64_t {
        std::uint64_t n = 0;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(repository, ec); !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec))
            if (it->is_regular_file(ec) && !it->is_symlink(ec))
                if (auto size = it->file_size(ec); !ec)
                    n += size;
        return n;
    }
    // Source history lives in SQLite. Count the live files directly, including the WAL and shared memory.
    auto stored_nodes() const -> std::uint64_t {
        std::uint64_t n = 0;
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(storage_ / constants::repositories_directory, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (!std::filesystem::is_directory(it->symlink_status(ec)) || ec)
                continue;
            for (auto suffix : {"", "-wal", "-shm", "-journal"}) {
                const auto path = it->path() / (std::string{constants::repository_database} + suffix);
                std::error_code error;
                if (std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error)))
                    if (auto size = std::filesystem::file_size(path, error); !error)
                        n += size;
            }
        }
        return n;
    }

    // While it lives, each write of `node` commits, with a storage limit, only while the workspace stores less than it. A replay commits
    // nothing and is never refused here.
    class confirmation final : public nodes::commit_check {
    public:
        confirmation(service& owner, nodes::local_node& node, const jobs::source_principal& principal, std::uint64_t storage_limit)
            : owner_(owner), node_(node), principal_(principal), storage_limit_(storage_limit), quota_(owner.quota_mutex_, std::defer_lock) {
            node_.confirm_with(std::ref(static_cast<nodes::commit_check&>(*this)));
        }
        confirmation(const confirmation&) = delete;
        ~confirmation() { node_.confirm_with(std::nullopt); }

        void check() override {
            owner_.authorize(principal_);
            if (storage_limit_) {
                if (!quota_.owns_lock())
                    quota_.lock();
                if (auto used = owner_.stored_nodes() + owner_.package_bytes_; used >= storage_limit_)
                    nodes::fail(nodes::code::resource_limit, std::format("the workspace stores {} bytes of history (limit {}); history is kept, so only a "
                                                                         "higher storage limit or removing a project makes room",
                                                                         used, storage_limit_));
            }
        }

    private:
        service& owner_;
        nodes::local_node& node_;
        const jobs::source_principal& principal_;
        std::uint64_t storage_limit_;
        std::unique_lock<std::mutex> quota_;
    };

    // Packages live beside the repositories: `target` names one; an export writes the selected version into it, and a
    // restore publishes the package into an empty project.
    auto packaged(nodes::local_node& node, const jobs::node_call& call) -> nodes::node_reply {
        auto& in = call.request;
        nodes::node_reply out;
        try {
            config::check_name("package", in.target);
            if (in.worldline != "main")
                nodes::fail(nodes::code::invalid_record, "select a project revision");
            auto root = storage_ / ".packages" / in.target;
            // Packages are written and read one call at a time, so the storage is checked against what is there.
            std::lock_guard busy{packages_mutex_};
            // Nothing is moved or removed through a link out of the storage.
            package::unlinked(storage_ / ".packages");
            auto sweep = [&] {
                package::sweep(root.parent_path());
                package::recover(root);
                package_bytes_ = stored(root.parent_path());
            };
            {
                std::lock_guard quota{quota_mutex_};
                sweep();
            }
            if (in.action == "export") {
                // The staged package is measured as written, manifest and configuration included; the one it replaces is freed.
                auto refuse = [&] {
                    nodes::fail(nodes::code::resource_limit,
                                std::format("the package would bring the workspace past its {} byte storage limit", in.workspace_limit));
                };
                // The package this export replaces is freed by it. A new package is refused once the workspace is at its limit; a
                // replacement only when it grows the workspace past it, so a smaller one is always possible.
                bool replacing = std::filesystem::exists(std::filesystem::symlink_status(root));
                {
                    std::lock_guard quota{quota_mutex_};
                    if (in.workspace_limit && !replacing && stored_nodes() + package_bytes_ >= in.workspace_limit)
                        refuse();
                }
                durability::durable_directories(root.parent_path());
                std::unique_lock quota{quota_mutex_, std::defer_lock};
                auto admit = [&](const std::filesystem::path& staged) {
                    quota.lock();
                    auto total = stored_nodes() + package_bytes_, old = stored(root), fresh = stored(staged);
                    auto after = total - std::min(total, old);
                    if (in.workspace_limit && after + fresh > in.workspace_limit && fresh > old)
                        refuse();
                };
                auto kept = [&] {
                    try {
                        auto manifest = package::write(node, root, call.project, in.revision, in.force, in.configuration, admit);
                        package_bytes_ = stored(root.parent_path());
                        return manifest;
                    } catch (...) {
                        if (!quota.owns_lock())
                            quota.lock();
                        package_bytes_ = stored(root.parent_path());
                        throw;
                    }
                }();
                out.version = kept.version;
                for (auto& f : kept.files)
                    out.files.push_back({.id = {}, .path = f.path, .kind = f.kind, .digest = f.digest, .text = {}, .size = f.size, .executable = f.executable});
                return out;
            }
            if (!content::is_hash(in.operation))
                nodes::fail(nodes::code::invalid_record, "a restore names its operation");
            return package::restore(node, root, in);
        } catch (const nodes::error& e) {
            out.code = e.code;
            out.reason = e.what();
            out.missing = e.missing;
        } catch (const std::invalid_argument& e) {
            out.code = nodes::code::invalid_record;
            out.reason = e.what();
        } catch (const std::exception& e) {
            // A filesystem failure is a definite refusal: the old package keeps its name until the new one takes it.
            out.code = nodes::code::storage_failure;
            out.reason = e.what();
        }
        return out;
    }

    auto usage(std::size_t core, jobs::node_usage request) -> coroutine::task<jobs::node_usage_reply> {
        co_return co_await io::blocking(rt_.get_scheduler(core), pool_, [this, request = std::move(request)] {
            authorize(request.principal);
            jobs::node_usage_reply out;
            if (request.coordination)
                out.process = native_process::observe();
            std::error_code ec;
            for (auto& entry : std::filesystem::directory_iterator(storage_ / constants::repositories_directory, ec)) {
                if (!entry.is_directory(ec) || entry.is_symlink(ec))
                    continue;
                jobs::project_usage u{.project = entry.path().filename().string()};
                auto tree = repositories_.with(
                    entry.path(),
                    [&](nodes::local_node& node) {
                        if (request.coordination)
                            u.coordination = node.coordination_counts();
                        return node.call({.action = "tree", .worldline = "main"});
                    },
                    true);
                for (auto& file : tree.files)
                    u.source_bytes += file.size;
                // Opening the node can create SQLite's shared-memory file.
                u.storage_bytes = stored(entry.path());
                out.projects.push_back(std::move(u));
            }
            std::ranges::sort(out.projects, {}, &jobs::project_usage::project);
            out.packages_bytes = stored(storage_ / ".packages");
            return out;
        });
    }

    auto node(std::size_t core, jobs::node_call request) -> coroutine::task<nodes::node_reply> {
        config::check_name("project", request.project);
        auto root = storage_ / constants::repositories_directory / request.project;
        co_return co_await io::blocking(rt_.get_scheduler(core), pool_, [this, root, request = std::move(request)]() mutable {
            authorize(request.principal);
            // A workspace at its storage limit accepts reversals but no additional source history.
            static const std::set<std::string, std::less<>> growing{"mail_send", "apply", "resolve", "redo", "restore"};
            auto stores = growing.contains(request.request.action) ? request.request.workspace_limit : 0;
            const auto& in = request.request;
            // The live lock list shares the writer's expiration transaction.
            const bool coordination_read = in.action == "scope_list" || in.action == "scope_observe" || in.action.starts_with("session_");
            return repositories_.with(
                root,
                [&](nodes::local_node& node) {
                    confirmation confirmed{*this, node, request.principal, stores};
                    if (request.request.owner.empty())
                        request.request.owner = node.node_id();
                    if (request.request.action == "mail_send" && request.request.mail)
                        request.request.mail->sender = request.principal.issuer + ":" + request.principal.user;
                    request.request.capture = false;
                    // The project repository receives the gateway's operation key and keeps the caller's ID for display.
                    if (content::is_hash(request.request.operation)) {
                        if (request.request.caller_operation.empty())
                            request.request.caller_operation = request.request.operation;
                    } else
                        request.request.caller_operation.clear();
                    if (request.request.action == "export" || request.request.action == "restore")
                        return packaged(node, request);
                    auto reply = node.call(request.request);
                    if (coordination_read || !request.reading)
                        schedule_sessions(root, node);
                    return reply;
                },
                request.reading && !coordination_read);
        });
    }

    auto capture(std::size_t core, jobs::node_capture request) -> coroutine::task<nodes::node_reply> {
        auto project = request.project;
        auto ignore = request.ignore;
        co_return co_await with(core, std::move(project), std::move(ignore), [this, request = std::move(request)](storage::project_files& files) {
            authorize(request.principal);
            config::check_name("project", request.project);
            return repositories_.with(storage_ / constants::repositories_directory / request.project, [&](nodes::local_node& node) {
                confirmation confirmed{*this, node, request.principal, request.workspace_limit};
                auto reply = files.capture_node(node, request.operation, request.expected, request.intent, request.file_limit, request.project_limit);
                reply.operation = request.operation;
                return reply;
            });
        });
    }

    auto exchange(std::size_t core, jobs::node_exchange request) -> coroutine::task<jobs::exchange_reply> {
        config::check_name("project", request.project);
        auto root = storage_ / constants::repositories_directory / request.project;
        co_return co_await io::blocking(rt_.get_scheduler(core), pool_, [this, root, request = std::move(request)] {
            authorize(request.principal);
            return repositories_.with(root, [&](nodes::local_node& node) {
                confirmation confirmed{*this, node, request.principal, request.workspace_limit};
                return directories::exchange(node, request);
            });
        });
    }

    // Deletes a project's history and working files on the core that owns the project, under its lock.
    auto remove(std::size_t here, jobs::node_remove request) -> coroutine::task<jobs::remove_reply> {
        config::check_name("project", request.project);
        auto owner = std::hash<std::string_view>{}(request.project) % rt_.size();
        if (owner == here)
            co_return co_await erase(owner, std::move(request));
        co_return co_await cores::call(rt_.get_scheduler(here), rt_.get_scheduler(owner), [this, owner, request] { return erase(owner, request); });
    }

    auto erase(std::size_t core, jobs::node_remove request) -> coroutine::task<jobs::remove_reply> {
        auto& state = cores_[core];
        auto& lock = state.locks[request.project];
        if (!lock)
            lock = std::make_unique<coroutine::mutex>();
        auto held = co_await lock->lock();
        co_return co_await io::blocking(rt_.get_scheduler(core), pool_, [this, &state, request = std::move(request)] {
            authorize(request.principal);
            state.projects.erase(request.project);
            const auto root = storage_ / constants::repositories_directory / request.project;
            jobs::remove_reply out{.removed = std::filesystem::exists(std::filesystem::symlink_status(root))};
            auto refusal = repositories_.remove(root, [&](nodes::local_node& node) {
                out.directory = node.bound_directory().value_or("");
                return directories::kept(node, request.discard);
            });
            if (refusal)
                return *refusal;
            std::filesystem::remove_all(storage_ / request.project);
            return out;
        });
    }

    storage::native_nodes repositories_;
    std::mutex deadlines_mutex_;
    std::map<std::filesystem::path, std::uint64_t> deadlines_;
    std::mutex packages_mutex_;
    cores::context<native::scheduler>& rt_;
    std::filesystem::path storage_;
    durability::dir_lock lock_;
    execution::thread_pool& pool_;
    std::vector<per_core> cores_;
    std::string token_;
    std::mutex quota_mutex_;
    std::uint64_t package_bytes_;
};
} // namespace source_server
