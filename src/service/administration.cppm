// The instance's local administration endpoint: a Unix socket in a private directory, or a named pipe with an
// administrators-only ACL. One request and one reply per connection; requests are served one at a time.
export module administration;
import std;

export namespace administration {
using handler = std::function<std::string(std::string_view)>;

struct limits {
    std::size_t request = 16;
    std::size_t response = 8192;
    std::chrono::milliseconds receive{1000};
    std::chrono::milliseconds wait{15'000};
};

// Makes `root` private to the service account and blocks the service signals in the calling thread.
void prepare(const std::filesystem::path& root);
// `name` distinguishes endpoints of one instance where the platform has a single namespace (named pipes).
void serve(const std::filesystem::path& root, std::string_view name, const limits& bounds, std::stop_token stop, std::promise<void>& ready,
           const handler& handle);
auto request(const std::filesystem::path& root, std::string_view name, std::string_view message, const limits& bounds) -> std::string;
} // namespace administration
