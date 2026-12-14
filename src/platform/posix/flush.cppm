module durability;
import std;
import sys;
import constants;
import utility;
import descriptor;
import posix;

namespace durability {
auto inspect(const std::filesystem::path& path) -> file_stamp {
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0)
        return {};
#ifdef __APPLE__
    const auto modified = info.st_mtimespec;
#else
    const auto modified = info.st_mtim;
#endif
    return {static_cast<std::uintmax_t>(info.st_size),
            modified.tv_sec,
            modified.tv_nsec,
            static_cast<std::uint64_t>(info.st_dev),
            static_cast<std::uint64_t>(info.st_ino),
            sys::s_isreg(info.st_mode),
            sys::s_isdir(info.st_mode)};
}
auto is_executable(const std::filesystem::path& path) -> bool {
    return (std::filesystem::status(path).permissions() & std::filesystem::perms::owner_exec) != std::filesystem::perms::none;
}
void set_executable(const std::filesystem::path& path, bool executable) {
    using std::filesystem::perms;
    auto mode = perms::owner_read | perms::owner_write | perms::group_read | perms::others_read;
    if (executable)
        mode |= perms::owner_exec | perms::group_exec | perms::others_exec;
    std::filesystem::permissions(path, mode);
}
using descriptor::fail;
using descriptor::fd;
using descriptor::open;
using descriptor::sync;
using descriptor::write_all;

namespace {
constexpr int directory_flags = sys::o_rdonly | sys::o_directory | sys::o_nofollow | sys::o_cloexec;

auto absent_entry(int error) noexcept -> bool { return error == sys::enoent || error == sys::enotdir || error == sys::eloop; }

auto measure_directory(fd directory, storage_area area, storage_sample& sample) -> bool {
    std::unique_ptr<DIR, decltype(&::closedir)> entries{::fdopendir(directory.get()), ::closedir};
    if (!entries)
        return false;
    const auto handle = directory.release();
    for (;;) {
        sys::error() = 0;
        const auto* entry = ::readdir(entries.get());
        if (!entry)
            return sys::error() == 0;
        const std::string_view name{entry->d_name};
        if (name == "." || name == "..")
            continue;
        struct stat info{};
        if (::fstatat(handle, name.data(), &info, sys::at_symlink_nofollow) != 0) {
            if (!absent_entry(sys::error()))
                return false;
            continue;
        }
        if (sys::s_isreg(info.st_mode)) {
            const auto allocated = info.st_blocks >= 0 ? std::optional{static_cast<std::uint64_t>(info.st_blocks) * 512} : std::nullopt;
            account_storage(storage_file(sample, area, name), static_cast<std::uint64_t>(info.st_size), allocated);
        } else if (sys::s_isdir(info.st_mode)) {
            fd child{::openat(handle, name.data(), directory_flags)};
            if (child.get() < 0) {
                if (!absent_entry(sys::error()))
                    return false;
            } else if (!measure_directory(std::move(child), storage_directory(area, name), sample))
                return false;
        }
    }
}
}

auto storage_usage(const std::filesystem::path& root) -> storage_sample {
    if (root.empty())
        return {};
    auto sample = empty_storage_sample();
    const auto base = root.is_absolute() ? root.root_path() : std::filesystem::path{"."};
    fd directory{::open(base.c_str(), directory_flags)};
    if (directory.get() < 0)
        return {};
    for (const auto& part : root.relative_path()) {
        if (part.empty() || part == ".")
            continue;
        fd next{::openat(directory.get(), part.c_str(), directory_flags)};
        if (next.get() < 0)
            return sys::error() == sys::enoent ? sample : storage_sample{};
        directory = std::move(next);
    }
    return measure_directory(std::move(directory), storage_area::root, sample) ? sample : storage_sample{};
}

auto try_clone_file(const std::filesystem::path& source, const std::filesystem::path& destination) -> bool {
    return posix::try_clone_file(source, destination);
}

void write_part(const std::filesystem::path& path, std::uint64_t offset, std::span<const std::byte> bytes, bool complete) {
    auto f = open(path, sys::o_wronly | sys::o_creat);
    if (::lseek(f.get(), static_cast<off_t>(offset), sys::seek_set) < 0)
        fail("seek in", path);
    write_all(f, bytes, path);
    if (complete)
        sync(f, path);
    f.close(path);
}

void sync_dir(const std::filesystem::path& dir) {
    auto d = open(dir.empty() ? std::filesystem::path{"."} : dir, sys::o_rdonly | sys::o_directory);
    sync(d, dir);
    d.close(dir);
}

void sync_filesystem(const std::filesystem::path& path) {
    auto f = open(path, sys::o_rdonly | sys::o_directory);
    if (!posix::sync_filesystem(f.get()))
        fail("sync the filesystem of", path);
    f.close(path);
}

void touch_file(const std::filesystem::path& path) {
    auto f = open(path, sys::o_rdonly | sys::o_nofollow | sys::o_nonblock);
    struct stat info{};
    if (::fstat(f.get(), &info) != 0)
        fail("inspect", path);
    if (!sys::s_isreg(info.st_mode))
        throw unreadable{path};
    const timespec times[2]{{0, sys::utime_omit}, {0, sys::utime_now}};
    if (::futimens(f.get(), times) != 0)
        fail("update the time of", path);
    f.close(path);
}

void durable_write(const std::filesystem::path& target, std::span<const std::string_view> chunks, bool executable, std::string_view temp_suffix) {
    struct stat info{};
    const bool existing = ::lstat(target.c_str(), &info) == 0;
    if (!existing && sys::error() != sys::enoent)
        fail("inspect", target);
    const bool preserve = existing && sys::s_isreg(info.st_mode);
    const auto mode = preserve ? (info.st_mode & 0777) : (executable ? 0777 : 0666);
    const auto temp = temporary_path(target, temp_suffix);
    auto f = open(temp, sys::o_wronly | sys::o_creat | sys::o_excl | sys::o_nofollow, mode);
    try {
        if (preserve && ::fchmod(f.get(), mode) != 0)
            fail("preserve the mode of", target);
        for (const auto chunk : chunks)
            write_all(f, std::as_bytes(std::span{chunk}), temp);
        sync(f, temp);
        f.close(temp);
        std::error_code renamed;
        if (std::filesystem::rename(temp, target, renamed); renamed)
            fail("rename into", target, renamed.value());
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        throw;
    }
    sync_dir(target.parent_path());
}

void durable_private_write(const std::filesystem::path& target, std::string_view text) {
    const auto temporary = temporary_path(target, ".private-write");
    auto file = open(temporary, sys::o_wronly | sys::o_creat | sys::o_excl | sys::o_nofollow, 0600);
    try {
        if (::fchmod(file.get(), 0600) != 0)
            fail("protect", temporary);
        write_all(file, std::as_bytes(std::span{text}), temporary);
        sync(file, temporary);
        file.close(temporary);
        std::error_code renamed;
        if (std::filesystem::rename(temporary, target, renamed); renamed)
            fail("publish", target, renamed.value());
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
    sync_dir(target.parent_path());
}

struct append_file::state {
    std::filesystem::path path;
    fd file;
    bool fresh;
    explicit state(const std::filesystem::path& path) : path(path), file(-1), fresh(!std::filesystem::exists(path)) {
        file = open(path, sys::o_wronly | sys::o_creat | sys::o_append);
    }
};
append_file::append_file(const std::filesystem::path& path) : state_(std::make_unique<state>(path)) {}
append_file::~append_file() = default;
void append_file::append(std::string_view records) {
    write_all(state_->file, std::as_bytes(std::span{records}), state_->path);
    sync(state_->file, state_->path);
    if (state_->fresh) {
        sync_dir(state_->path.parent_path());
        state_->fresh = false;
    }
}

void durable_append(const std::filesystem::path& log, std::string_view record) {
    bool fresh = !std::filesystem::exists(log);
    auto f = open(log, sys::o_wronly | sys::o_creat | sys::o_append);
    write_all(f, std::as_bytes(std::span{record}), log);
    sync(f, log);
    f.close(log);
    if (fresh)
        sync_dir(log.parent_path());
}

namespace {
auto read_checked(std::filesystem::path path, std::uint64_t limit, bool secret) -> util::generator<std::span<const std::byte>> {
    int raw = ::open(path.c_str(), sys::o_rdonly | sys::o_nofollow | sys::o_nonblock | sys::o_cloexec);
    if (raw < 0)
        throw unreadable{path};
    fd f{raw};
    struct ::stat st{};
    if (::fstat(f.get(), &st) != 0 || !sys::s_isreg(st.st_mode) || static_cast<std::uint64_t>(st.st_size) > limit)
        throw unreadable{path};
    if (secret && (st.st_uid != ::geteuid() || (st.st_mode & 0777) != 0600))
        throw unreadable{path};
    std::array<std::byte, 1 << 16> buffer;
    std::uint64_t total = 0;
    for (;;) {
        auto n = ::read(f.get(), buffer.data(), buffer.size());
        if (n < 0 && sys::error() == sys::eintr)
            continue;
        if (n < 0)
            throw unreadable{path};
        if (n == 0)
            break;
        total += static_cast<std::uint64_t>(n);
        if (total > static_cast<std::uint64_t>(st.st_size))
            throw unreadable{path};
        co_yield std::span<const std::byte>{buffer.data(), static_cast<std::size_t>(n)};
    }
    if (total != static_cast<std::uint64_t>(st.st_size))
        throw unreadable{path};
}
}
auto read_plain(const std::filesystem::path& path, std::uint64_t limit) -> util::generator<std::span<const std::byte>> {
    return read_checked(path, limit, false);
}
auto read_private(const std::filesystem::path& path, std::uint64_t limit) -> util::generator<std::span<const std::byte>> {
    return read_checked(path, limit, true);
}

auto remove_file(const std::filesystem::path& p) -> bool {
    std::error_code error;
    const auto removed = std::filesystem::remove(p, error);
    if (error)
        fail("remove", p, error.value());
    return removed;
}
void durable_remove(const std::filesystem::path& p) {
    remove_file(p);
    sync_dir(p.parent_path());
}

void durable_rename(const std::filesystem::path& from, const std::filesystem::path& to) {
    std::error_code error;
    if (std::filesystem::rename(from, to, error); error)
        fail("rename", from, error.value());
    sync_dir(to.parent_path());
    if (from.parent_path() != to.parent_path())
        sync_dir(from.parent_path());
}

void durable_directories(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> made;
    for (auto p = dir; !p.empty() && !std::filesystem::exists(p); p = p.parent_path()) {
        made.push_back(p);
        if (p == p.parent_path())
            break;
    }
    std::filesystem::create_directories(dir);
    for (auto& p : made)
        sync_dir(p.parent_path());
}

struct dir_lock::state {
public:
    explicit state(const std::filesystem::path& dir, std::string_view what) : path_(dir / constants::lock_file), f_(-1) {
        std::filesystem::create_directories(dir);
        f_ = open(path_, sys::o_rdwr | sys::o_creat);
        if (::flock(f_.get(), sys::lock_ex | sys::lock_nb) != 0) {
            if (sys::error() == sys::ewouldblock)
                throw lock_busy(std::format("expected {} {} free of other processes", what, dir.string()));
            fail("lock", path_);
        }
        auto pid = std::format("{}\n", ::getpid());
        if (::ftruncate(f_.get(), 0) == 0)
            (void)::write(f_.get(), pid.data(), pid.size());
    }

private:
    std::filesystem::path path_;
    fd f_;
};
dir_lock::dir_lock(const std::filesystem::path& dir, std::string_view what) : state_(std::make_unique<state>(dir, what)) {}
dir_lock::dir_lock(dir_lock&&) noexcept = default;
auto dir_lock::operator=(dir_lock&&) noexcept -> dir_lock& = default;
dir_lock::~dir_lock() = default;
}

namespace files {
mapping::mapping(const std::filesystem::path& p) {
    int fd = ::open(p.c_str(), sys::o_rdonly | sys::o_cloexec);
    if (fd < 0)
        throw std::system_error(sys::error(), std::system_category(), std::format("expected open {} to succeed", p.string()));
    struct stat st;
    if (::fstat(fd, &st) < 0) {
        ::close(fd);
        throw std::system_error(sys::error(), std::system_category(), std::format("expected fstat {} to succeed", p.string()));
    }
    const auto size = static_cast<std::size_t>(st.st_size);
    if (size) {
        void* m = ::mmap(nullptr, size, sys::prot_read, sys::map_private, fd, 0);
        if (m == sys::map_failed) {
            ::close(fd);
            throw std::system_error(sys::error(), std::system_category(), std::format("expected mmap {} to succeed", p.string()));
        }
        view_ = {static_cast<const std::byte*>(m), size};
    }
    ::close(fd);
}
mapping::~mapping() {
    if (!view_.empty())
        ::munmap(const_cast<std::byte*>(view_.data()), view_.size());
}

}
