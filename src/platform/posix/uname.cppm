module host;
import std;
import sys;
import posix;

namespace host {
auto executable() -> std::filesystem::path { return posix::executable(); }
const std::string_view default_data_root = "/srv/data";
namespace {
const struct utsname machine = [] {
    struct utsname result{};
    if (::uname(&result) != 0)
        throw std::system_error(sys::error(), std::generic_category(), "expected uname to succeed");
    return result;
}();
const std::string system_name = [] {
    std::string result{machine.sysname};
    std::ranges::transform(result, result.begin(), [](unsigned char c) { return std::tolower(c); });
    return result;
}();
const std::string machine_name = [] {
    std::string_view name{machine.machine};
    if (name == "amd64")
        return std::string{"x86_64"};
    if (name == "aarch64")
        return std::string{"arm64"};
    return std::string{name};
}();
}
const std::string_view os = system_name;
const std::string_view arch = machine_name;
void set_environment_if_absent(const std::string& name, const std::string& value) {
    if (::setenv(name.c_str(), value.c_str(), 0) != 0)
        throw std::system_error(sys::error(), std::generic_category(), std::format("expected .env variable {} to be set", name));
}
auto environment() -> std::map<std::string, std::string, std::less<>> {
    std::map<std::string, std::string, std::less<>> env;
    for (char** e = posix::environment(); *e; ++e) {
        std::string_view kv{*e};
        if (auto eq = kv.find('='); eq != std::string_view::npos)
            env.emplace(kv.substr(0, eq), kv.substr(eq + 1));
    }
    return env;
}

auto environment_value(std::string_view name) -> std::optional<std::string> {
    if (name.empty() || name.contains('\0'))
        return std::nullopt;
    if (const auto* value = std::getenv(std::string{name}.c_str()))
        return std::string{value};
    return std::nullopt;
}

auto resolve_tools(const std::map<std::string, std::string, std::less<>>& mapped, const std::vector<std::string>& wanted)
    -> std::map<std::string, std::string, std::less<>> {
    std::map<std::string, std::string, std::less<>> found;
    const auto path = environment_value("PATH").value_or("");
    for (auto dir : std::views::split(path, ':')) {
        std::error_code ec;
        auto folder = std::string{dir.begin(), dir.end()};
        if (folder.empty())
            folder = ".";
        if (!wanted.empty()) {
            for (const auto& name : wanted) {
                auto file = std::filesystem::path{folder} / name;
                if (std::filesystem::is_regular_file(file, ec) && !ec && ::access(file.c_str(), sys::x_ok) == 0)
                    found.try_emplace(name, std::filesystem::absolute(file).string());
            }
            continue;
        }
        for (const auto& file : std::filesystem::directory_iterator(folder, ec)) {
            if (!wanted.empty() && !std::ranges::contains(wanted, file.path().filename().string()))
                continue;
            if (!file.is_regular_file(ec) || ec || ::access(file.path().c_str(), sys::x_ok) != 0)
                continue;
            found.try_emplace(file.path().filename().string(), std::filesystem::absolute(file.path()).string());
        }
    }
    for (const auto& [name, path] : mapped) {
        found.erase(name);
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec) && !ec && ::access(path.c_str(), sys::r_ok) == 0)
            found[name] = std::filesystem::absolute(path).string();
    }
    return found;
}
auto detect_tools(const std::map<std::string, std::string, std::less<>>& mapped) -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& [name, path] : resolve_tools(mapped))
        names.push_back(name);
    return names;
}

auto name() -> std::string {
    std::array<char, 256> buf{};
    ::gethostname(buf.data(), buf.size() - 1);
    return buf.data();
}
auto lookup(const std::string& host) -> std::vector<std::string> {
    addrinfo hints{};
    hints.ai_family = sys::af_unspec;
    hints.ai_socktype = sys::sock_stream;
    addrinfo* found = nullptr;
    if (const auto failed = ::getaddrinfo(host.c_str(), nullptr, &hints, &found); failed != 0)
        throw std::runtime_error(std::format("expected {} to resolve: {}", host, ::gai_strerror(failed)));
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> held{found, &::freeaddrinfo};
    std::vector<std::string> addresses;
    for (auto* entry = found; entry; entry = entry->ai_next) {
        std::array<char, sys::ni_maxhost> text{};
        if (::getnameinfo(entry->ai_addr, entry->ai_addrlen, text.data(), text.size(), nullptr, 0, sys::ni_numerichost) == 0 &&
            !std::ranges::contains(addresses, std::string_view{text.data()}))
            addresses.emplace_back(text.data());
    }
    if (addresses.empty())
        throw std::runtime_error(std::format("expected {} to resolve to an address", host));
    return addresses;
}
}
