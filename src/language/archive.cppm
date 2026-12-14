export module archive;
import zstd;
import std;
import codec;
import coroutine;
import native;
import durability;

export namespace nodes::archive {
inline constexpr std::size_t limit = 256 * 1024 * 1024;
[[noreturn]] inline void oversized(std::uint64_t most) {
    fail(nodes::code::resource_limit, std::format("expected at most {} plaintext bytes in a compressed object", most));
}
auto pack(std::string_view plain) -> std::string {
    if (plain.size() > limit)
        oversized(limit);
    std::string out{"DCZ1"};
    codec::integer(out, plain.size());
    auto start = out.size();
    out.resize(start + ZSTD_compressBound(plain.size()));
    struct releaser {
        void operator()(ZSTD_CCtx* context) const noexcept { ZSTD_freeCCtx(context); }
    };
    struct compressor_pool {
        std::array<std::unique_ptr<ZSTD_CCtx, releaser>, 19> contexts{};
    };
    static thread_local compressor_pool pool;
    auto bucket = std::bit_width(std::max<std::size_t>(plain.size(), 1024) - 1) - 10;
    auto& compressor = pool.contexts[bucket];
    if (!compressor)
        compressor.reset(ZSTD_createCCtx());
    if (!compressor)
        fail(nodes::code::storage_failure, "expected a zstd compression context");
    auto size = ZSTD_compressCCtx(compressor.get(), out.data() + start, out.size() - start, plain.data(), plain.size(), 3);
    if (ZSTD_isError(size))
        fail(nodes::code::storage_failure, std::string{"expected zstd compression to succeed: "} + ZSTD_getErrorName(size));
    out.resize(start + size);
    return out;
}
auto unpack(std::string_view stored, std::uint64_t most = limit) -> std::string {
    if (stored.size() < 12 || !stored.starts_with("DCZ1"))
        fail(nodes::code::invalid_record, "expected a DCZ1 compressed object frame");
    const auto size = std::ranges::fold_left(stored.substr(4, 8) | std::views::reverse, std::uint64_t{0},
                                             [](std::uint64_t sum, char byte) { return (sum << 8) | static_cast<unsigned char>(byte); });
    if (size > std::min<std::uint64_t>(most, limit))
        oversized(std::min<std::uint64_t>(most, limit));
    std::string out(size, '\0');
    static thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> decompressor{ZSTD_createDCtx(), ZSTD_freeDCtx};
    if (!decompressor)
        fail(nodes::code::storage_failure, "expected a zstd decompression context");
    auto read = ZSTD_decompressDCtx(decompressor.get(), out.data(), out.size(), stored.data() + 12, stored.size() - 12);
    if (ZSTD_isError(read) || read != size)
        fail(nodes::code::invalid_record, "expected an intact compressed object");
    return out;
}
class file_buffer {
    native::scheduler io_;
    execution::thread_pool& pool_;
    std::filesystem::path path_;
    native::file file_;
    std::uint64_t offset_ = 0;
    bool output_;
    friend class files;
    file_buffer(native::scheduler io, execution::thread_pool& pool, const std::filesystem::path& path, bool output)
        : io_(io), pool_(pool), path_(path), file_(io::open_file(io, path, output)), output_(output) {}

public:
    static auto open(native::scheduler io, execution::thread_pool& pool, std::filesystem::path path, bool output) -> coroutine::task<file_buffer> {
        co_return co_await io::blocking(io, pool, [&] {
            file_buffer file{io, pool, path, output};
            if (output)
                std::filesystem::resize_file(path, 0);
            return file;
        });
    }

    auto finish() -> coroutine::task<> {
        if (output_) {
            file_.close();
            co_await io::blocking(io_, pool_, [&] {
                durability::write_part(path_, 0, {}, true);
                durability::sync_dir(path_.parent_path());
            });
            output_ = false;
        }
    }

    auto read(std::span<std::byte> bytes) -> coroutine::task<std::size_t> {
        auto count = co_await io::async_read_at(file_, bytes, offset_);
        offset_ += count;
        co_return count;
    }
    auto write(std::span<const std::byte> bytes) -> coroutine::task<> {
        while (!bytes.empty()) {
            auto count = co_await io::async_write_at(file_, bytes.first(std::min(chunk_size, bytes.size())), offset_);
            if (!count)
                fail(nodes::code::storage_failure, "expected the asynchronous file write to make progress");
            offset_ += count;
            bytes = bytes.subspan(count);
        }
    }
    static constexpr std::size_t chunk_size = 1024 * 1024;
};

class files {
    native::scheduler io_;
    execution::thread_pool& pool_;

public:
    files(native::scheduler io, execution::thread_pool& pool) : io_(io), pool_(pool) {}

    auto read(std::filesystem::path path) -> coroutine::task<std::string> {
        auto size = co_await io::blocking(io_, pool_, [&] { return std::filesystem::file_size(path); });
        if (size > limit)
            fail(nodes::code::resource_limit, std::format("expected {} to have at most {} bytes", path.string(), limit));
        auto file = co_await file_buffer::open(io_, pool_, path, false);
        std::string out(size, '\0');
        auto bytes = std::as_writable_bytes(std::span{out});
        while (!bytes.empty()) {
            auto count = co_await file.read(bytes.first(std::min(bytes.size(), file_buffer::chunk_size)));
            if (!count)
                fail(nodes::code::storage_failure, "expected the asynchronous file read to reach the file size");
            bytes = bytes.subspan(count);
        }
        co_return out;
    }

    auto write(std::filesystem::path target, std::string_view data, bool executable = false) -> coroutine::task<> {
        const auto temp = durability::temporary_path(target, ".node-pending");
        bool pending = false;
        auto publish = [&]() -> coroutine::task<> {
            {
                auto file = co_await io::blocking(io_, pool_, [&] {
                    if (std::filesystem::symlink_status(temp).type() != std::filesystem::file_type::not_found)
                        fail(nodes::code::storage_failure, std::format("expected no temporary file at {}", temp.string()));
                    file_buffer opened{io_, pool_, temp, true};
                    pending = true;
                    return opened;
                });
                co_await file.write(std::as_bytes(std::span{data}));
            }
            co_await io::blocking(io_, pool_, [&] {
                durability::set_executable(temp, executable);
                durability::write_part(temp, 0, {}, true);
                durability::durable_rename(temp, target);
                pending = false;
            });
        };
        auto cleanup = [&]() -> coroutine::task<> {
            if (pending)
                co_await io::blocking(io_, pool_, [&] { durability::durable_remove(temp); });
        };
        co_await coroutine::finally(publish(), cleanup());
    }
};
}
