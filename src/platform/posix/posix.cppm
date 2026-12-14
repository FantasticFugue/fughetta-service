export module posix;
import std;
import async;
import descriptor;

export namespace posix {
auto open_descriptors() -> std::optional<std::uint64_t>;
auto allocated_heap() -> std::optional<std::uint64_t>;
auto process_usage(int pid, bool group) noexcept -> std::optional<io::process_usage>;
auto environment() noexcept -> char**&;
auto executable() -> std::filesystem::path;
extern const std::uint64_t resident_bytes_per_unit;

auto follow_parent(int parent) noexcept -> bool;
auto descriptor_bound() noexcept -> int;
auto close_inherited(int bound) noexcept -> bool;
auto exit_handle(int pid) -> descriptor::fd;
auto channel(bool duplex) -> std::array<descriptor::fd, 2>;

auto sync_filesystem(int descriptor) noexcept -> bool;
auto try_clone_file(const std::filesystem::path& source, const std::filesystem::path& destination) -> bool;
void notify(std::string_view message);

extern const int send_flags;
void suppress_sigpipe(int socket) noexcept;
}
