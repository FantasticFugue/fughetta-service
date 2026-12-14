export module durability;
import std;
import constants;
import utility;

export namespace durability {
struct file_stamp {
    std::uintmax_t size{};
    std::int64_t modified{}, nanos{};
    std::uint64_t device{}, inode{};
    bool regular{}, directory{};
    friend auto operator==(const file_stamp&, const file_stamp&) -> bool = default;
};

auto inspect(const std::filesystem::path& path) -> file_stamp;

struct storage_group {
    std::optional<std::uint64_t> files{}, logical_bytes{}, allocated_bytes{};
};

struct storage_sample {
    storage_group objects{}, views{}, database{}, wal{}, other{};
};

auto storage_usage(const std::filesystem::path& root) -> storage_sample;

auto is_executable(const std::filesystem::path& path) -> bool;
void set_executable(const std::filesystem::path& path, bool executable);
auto try_clone_file(const std::filesystem::path& source, const std::filesystem::path& destination) -> bool;
void write_part(const std::filesystem::path& path, std::uint64_t offset, std::span<const std::byte> bytes, bool complete);
void sync_dir(const std::filesystem::path& dir);
void sync_filesystem(const std::filesystem::path& path);
void touch_file(const std::filesystem::path& path);
inline auto temporary_path(const std::filesystem::path& target, std::string_view suffix) -> std::filesystem::path {
    thread_local std::random_device random;
    return target.parent_path() / std::format(".fughetta{}-{:08x}{:08x}", suffix, random(), random());
}

void durable_write(const std::filesystem::path& target, std::span<const std::string_view> chunks, bool executable = false,
                   std::string_view temp_suffix = constants::temporary_suffix);
inline void durable_write(const std::filesystem::path& target, std::string_view text, bool executable = false,
                          std::string_view temp_suffix = constants::temporary_suffix) {
    durable_write(target, std::span{&text, 1}, executable, temp_suffix);
}
inline void durable_write(const std::filesystem::path& target, std::span<const std::byte> bytes, bool executable = false,
                          std::string_view temp_suffix = constants::temporary_suffix) {
    durable_write(target, util::text_of(bytes), executable, temp_suffix);
}
void durable_private_write(const std::filesystem::path& target, std::string_view text);
struct unreadable : std::runtime_error, util::retained_exception {
    explicit unreadable(const std::filesystem::path& path) : std::runtime_error(std::format("expected {} to be readable", path.string())) {}
    auto retain() const noexcept -> std::exception_ptr override;
};
auto unreadable::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }
auto read_plain(const std::filesystem::path& path, std::uint64_t limit) -> util::generator<std::span<const std::byte>>;
auto read_private(const std::filesystem::path& path, std::uint64_t limit) -> util::generator<std::span<const std::byte>>;
class append_file {
public:
    explicit append_file(const std::filesystem::path& path);
    ~append_file();
    void append(std::string_view records);

private:
    struct state;
    std::unique_ptr<state> state_;
};
void durable_append(const std::filesystem::path& log, std::string_view record);
auto remove_file(const std::filesystem::path& path) -> bool;
void remove_tree(const std::filesystem::path& path, std::error_code& error) noexcept try {
    error.clear();
    auto status = std::filesystem::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory) {
        error.clear();
        return;
    }
    if (error)
        return;
    if (!std::filesystem::is_directory(status)) {
        remove_file(path);
        return;
    }
    std::error_code next;
    auto entries = std::filesystem::directory_iterator(path, next);
    while (!next && entries != std::filesystem::directory_iterator{}) {
        std::error_code child;
        remove_tree(entries->path(), child);
        if (child && !error)
            error = child;
        entries.increment(next);
    }
    if (next && !error)
        error = next;
    std::filesystem::remove(path, next);
    if (next && !error)
        error = next;
} catch (const std::system_error& failure) {
    if (!error)
        error = failure.code();
} catch (const std::bad_alloc&) {
    if (!error)
        error = std::make_error_code(std::errc::not_enough_memory);
} catch (...) {
    if (!error)
        error = std::make_error_code(std::errc::io_error);
}
void remove_tree(const std::filesystem::path& path) {
    std::error_code error;
    remove_tree(path, error);
    if (error)
        throw std::filesystem::filesystem_error("expected remove tree to succeed", path, error);
}
void durable_remove(const std::filesystem::path& path);
void durable_rename(const std::filesystem::path& from, const std::filesystem::path& to);
void durable_directories(const std::filesystem::path& dir);

struct lock_busy : std::runtime_error, util::retained_exception {
    using std::runtime_error::runtime_error;
    auto retain() const noexcept -> std::exception_ptr override;
};
auto lock_busy::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

class dir_lock {
public:
    explicit dir_lock(const std::filesystem::path& dir, std::string_view what);
    dir_lock(dir_lock&&) noexcept;
    auto operator=(dir_lock&&) noexcept -> dir_lock&;
    dir_lock(const dir_lock&) = delete;
    ~dir_lock();

private:
    struct state;
    std::unique_ptr<state> state_;
};
}

namespace durability {
enum class storage_area : std::uint8_t { root, objects, views, other };

inline auto storage_directory(storage_area parent, std::string_view name) -> storage_area {
    if (parent != storage_area::root)
        return parent;
    if (name == "objects")
        return storage_area::objects;
    if (name == "views")
        return storage_area::views;
    return storage_area::other;
}

inline auto storage_file(storage_sample& sample, storage_area area, std::string_view name) -> storage_group& {
    if (area == storage_area::root || area == storage_area::views) {
        if (name.ends_with(".sqlite"))
            return sample.database;
        if (name.ends_with(".sqlite-wal") || name.ends_with(".sqlite-shm") || name.ends_with(".sqlite-journal"))
            return sample.wal;
    }
    if (area == storage_area::objects)
        return sample.objects;
    if (area == storage_area::views)
        return sample.views;
    return sample.other;
}

inline auto empty_storage_sample() -> storage_sample {
    constexpr storage_group empty{.files = 0, .logical_bytes = 0, .allocated_bytes = 0};
    return {.objects = empty, .views = empty, .database = empty, .wal = empty, .other = empty};
}

inline void account_storage(storage_group& group, std::uint64_t logical, std::optional<std::uint64_t> allocated) {
    ++*group.files;
    *group.logical_bytes += logical;
    if (!allocated)
        group.allocated_bytes.reset();
    else if (group.allocated_bytes)
        *group.allocated_bytes += *allocated;
}
}

export namespace files {
class mapping {
public:
    explicit mapping(const std::filesystem::path& path);
    mapping(const mapping&) = delete;
    ~mapping();
    auto bytes() const noexcept -> std::span<const std::byte> { return view_; }

private:
    std::span<const std::byte> view_{};
};
}
