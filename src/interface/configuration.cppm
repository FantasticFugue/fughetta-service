export module configuration;
import utility;
import constants;
import std;
import number;
import json;
import durability;
import async;
import native;
import host;

export namespace allocation {
struct budget {
    std::uint32_t threads = 1;
    std::uint32_t jobs = 1;
    std::uint32_t workers = 1;
    std::optional<std::uint64_t> worker_memory_bytes{};
    friend auto operator==(const budget&, const budget&) -> bool = default;
};
}

export namespace config {
struct not_found : std::invalid_argument, util::retained_exception {
    using std::invalid_argument::invalid_argument;
    auto retain() const noexcept -> std::exception_ptr override;
};
auto not_found::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

struct revision_conflict : std::runtime_error, util::retained_exception {
    std::uint64_t revision;
    std::string value;
    revision_conflict(std::uint64_t r, std::string v)
        : std::runtime_error("expected the current configuration revision: rebase onto it"), revision(r), value(std::move(v)) {}
    auto retain() const noexcept -> std::exception_ptr override;
};
auto revision_conflict::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

inline auto valid_name(std::string_view n) -> bool {
    if (n.empty() || n.size() > 64 || !std::isalnum(static_cast<unsigned char>(n.front())))
        return false;
    return std::ranges::all_of(n, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'; });
}

inline void check_name(std::string_view what, std::string_view n) {
    if (!valid_name(n))
        throw std::invalid_argument(std::format("expected {} name '{}' to be 1-64 of [A-Za-z0-9._-], starting with a letter or digit", what, n));
}

struct limits {
#ifdef FUGHETTA_LIMITS
    std::optional<std::uint64_t> max_tool_calls_per_minute{}, max_compiler_runs_per_minute{};
    std::optional<std::uint64_t> max_project_bytes{};
    std::optional<std::uint64_t> max_workspace_bytes{};
    std::optional<std::uint32_t> max_projects{};
#endif
    std::optional<std::uint64_t> max_file_bytes{};
    std::optional<std::uint32_t> read_max_lines{};
    std::optional<std::uint64_t> read_max_bytes{};
    std::optional<std::uint32_t> list_max_entries{};
    std::optional<std::uint32_t> search_max_matches{};

    friend auto operator==(const limits&, const limits&) -> bool = default;
};

struct settings {
    std::optional<std::string> root{};
    std::vector<std::string> ignore{};
    std::vector<std::string> disabled_tools{};
};

enum class token_role : std::uint8_t { owner, member };

struct token {
    std::string name;
    std::string hash;
    token_role role = token_role::owner;
    friend auto operator==(const token&, const token&) -> bool = default;
};

struct auth {
    std::string workspace;
    std::optional<std::string> gateway{};
    std::vector<config::token> tokens{};
    auto hosted() const noexcept -> bool { return gateway.has_value(); }
    friend auto operator==(const auth&, const auth&) -> bool = default;
};

struct server {
    std::string http_bind = "127.0.0.1";
    std::uint16_t http_port = 8080;
    std::string storage = "state";
    std::string database{};
    bool write_through = false;
    std::vector<std::string> allowed_origins;
    std::uint64_t max_request_bytes = 8u << 20;
    config::auth auth{};
};

struct revisions {
    std::uint64_t counter = 0;
    std::uint64_t server = 0;
    std::uint64_t limits = 0;
    std::uint64_t runtime = 0;
    std::map<std::string, std::uint64_t, std::less<>> projects;
};

struct document {
    allocation::budget runtime{};
    std::map<std::string, std::string, std::less<>> tools{};
    config::server server{};
    config::limits limits{};
    std::map<std::string, config::settings, std::less<>> projects{};
    config::revisions revisions{};

    auto find(std::string_view project) const -> std::optional<std::reference_wrapper<const config::settings>> {
        auto p = projects.find(project);
        if (p == projects.end())
            return std::nullopt;
        return p->second;
    }
};

inline auto revision_of(const document& d, std::string_view project) -> std::uint64_t {
    if (auto it = d.revisions.projects.find(project); it != d.revisions.projects.end())
        return it->second;
    return 0;
}

struct effective_limits {
    std::uint64_t max_file_bytes = 4u << 20;
#ifdef FUGHETTA_LIMITS
    std::uint64_t max_project_bytes = 1ull << 30;
    std::uint64_t max_workspace_bytes = 10ull << 30;
    std::uint32_t max_projects = 100;
#endif

    std::uint32_t read_max_lines = 2000;
    std::uint64_t read_max_bytes = 256u << 10;
    std::uint32_t list_max_entries = 2000;
    std::uint32_t search_max_matches = 200;
};

namespace detail {
template <class element_type> void over(element_type& into, const std::optional<element_type>& from) {
    if (from)
        into = *from;
}

inline void apply(effective_limits& e, const limits& l) {
    over(e.max_file_bytes, l.max_file_bytes);
#ifdef FUGHETTA_LIMITS
    over(e.max_project_bytes, l.max_project_bytes);
    over(e.max_workspace_bytes, l.max_workspace_bytes);
    over(e.max_projects, l.max_projects);
#endif

    over(e.read_max_lines, l.read_max_lines);
    over(e.read_max_bytes, l.read_max_bytes);
    over(e.list_max_entries, l.list_max_entries);
    over(e.search_max_matches, l.search_max_matches);
}

inline void cap(effective_limits& e, const limits& ceiling) {
    auto low = [](auto& value, const auto& most) {
        if (most)
            value = std::min(value, *most);
    };
    low(e.max_file_bytes, ceiling.max_file_bytes);
#ifdef FUGHETTA_LIMITS
    low(e.max_project_bytes, ceiling.max_project_bytes);
    low(e.max_workspace_bytes, ceiling.max_workspace_bytes);
    low(e.max_projects, ceiling.max_projects);
#endif

    low(e.read_max_lines, ceiling.read_max_lines);
    low(e.read_max_bytes, ceiling.read_max_bytes);
    low(e.list_max_entries, ceiling.list_max_entries);
    low(e.search_max_matches, ceiling.search_max_matches);
}

}

inline auto resolve_limits(const document& d) -> effective_limits {
    effective_limits l;
    detail::apply(l, d.limits);
    return l;
}

inline void validate(const settings& s, std::string_view where) {
    for (auto& p : s.ignore)
        if (p.empty())
            throw std::invalid_argument(std::format("expected nonempty ignore patterns in {}", where));
}

inline void validate(const auth& a) {
    if (a.hosted()) {
        if (!a.gateway->starts_with("https://") && !a.gateway->starts_with("http://127.0.0.1:"))
            throw std::invalid_argument("server.auth.gateway must be an https origin");
        if (a.gateway->find('/', a.gateway->find("//") + 2) != std::string::npos)
            throw std::invalid_argument("server.auth.gateway must be an origin, without a path");
        if (a.workspace.empty())
            throw std::invalid_argument("server.auth.workspace must be set behind the gateway");
        if (!a.tokens.empty())
            throw std::invalid_argument("server.auth.tokens must be empty behind the gateway: its callers sign in through OAuth");
    }
    std::set<std::string_view> names;
    for (auto& t : a.tokens) {
        check_name("token", t.name);
        if (!names.insert(t.name).second)
            throw std::invalid_argument(std::format("expected server.auth.tokens to name '{}' once", t.name));
        if (t.hash.size() != 64 || !std::ranges::all_of(t.hash, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || (c >= 'a' && c <= 'f'); }))
            throw std::invalid_argument(std::format("expected a lowercase hex SHA-256 hash for server.auth.tokens '{}'", t.name));
    }
}

inline void validate(const limits& l, std::string_view where) {
    if (l.read_max_bytes && *l.read_max_bytes < constants::read_minimum_bytes)
        throw std::invalid_argument(std::format("{}.read_max_bytes must be at least {}", where, constants::read_minimum_bytes));
}

inline void validate(const document& d) {
    validate(d.limits, "limits");
    if (d.server.storage.empty())
        throw std::invalid_argument("server.storage must not be empty");
    validate(d.server.auth);
    io::parse_endpoint(d.server.http_bind, d.server.http_port);
    for (auto& [name, p] : d.projects) {
        check_name("project", name);
        validate(p, name);
    }
}

template <class element_type> auto parse_as(std::string_view json, std::string_view what) -> element_type {
    auto out = json::read<element_type, json::defaults, json::strict>(json);
    if (!out)
        throw std::invalid_argument(std::format("expected a valid {}: {}", what, out.error().what()));
    return std::move(*out);
}

inline auto parse(std::string_view json, std::optional<allocation::budget> self_hosted_runtime = {}) -> document {
    auto d = parse_as<document>(json, "config");
    if (self_hosted_runtime && !d.server.auth.hosted()) {
        auto fields = parse_as<json::value>(json, "config").to_object();
        if (fields && !fields->get("runtime"))
            d.runtime = *self_hosted_runtime;
    }
    validate(d);
    return d;
}

template <class element_type> auto write(const element_type& value) -> std::string { return json::write(value); }

inline auto load(const std::filesystem::path& file, std::optional<allocation::budget> self_hosted_runtime = {}) -> document {
    std::ifstream in{file, std::ios::binary};
    if (!in)
        throw std::filesystem::filesystem_error("expected a readable config file", file, std::make_error_code(std::errc::io_error));
    std::string text{std::istreambuf_iterator<char>{in}, {}};
    return parse(text, self_hosted_runtime);
}

namespace detail {
template <class json_type> void check_revision(std::uint64_t current, std::uint64_t expected, json_type current_json) {
    if (current != expected)
        throw revision_conflict(current, current_json());
}

inline void bump(document& d, std::uint64_t& section) { section = ++d.revisions.counter; }
}

class store {
public:
    using snapshot = std::shared_ptr<const document>;

    store(document d, std::optional<std::filesystem::path> file) : current_(std::make_shared<const document>(std::move(d))), file_(std::move(file)) {}

    auto current() const -> snapshot {
        std::shared_lock held(snapshot_mutex_);
        return current_;
    }

    void put_limits(limits l, std::uint64_t expected) {
        change([&](document& d) {
            detail::check_revision(d.revisions.limits, expected, [&] { return write(d.limits); });
            d.limits = l;
            detail::bump(d, d.revisions.limits);
        });
    }

    void put_runtime(allocation::budget value, std::uint64_t expected) {
        change([&](document& d) {
            detail::check_revision(d.revisions.runtime, expected, [&] { return write(d.runtime); });
            if (d.runtime != value) {
                d.runtime = value;
                detail::bump(d, d.revisions.runtime);
            }
        });
    }

    void put_server(server s, std::uint64_t expected) {
        change([&](document& d) {
            detail::check_revision(d.revisions.server, expected, [&] { return write(d.server); });
            d.server = std::move(s);
            detail::bump(d, d.revisions.server);
        });
    }

    void put_project(const std::string& name, settings s, std::uint64_t expected) {
        change([&](document& d) {
            check_name("project", name);
            const bool exists = d.projects.contains(name);
            detail::check_revision(revision_of(d, name), expected, [&] { return exists ? write(d.projects.at(name)) : std::string{"{}"}; });
#ifdef FUGHETTA_LIMITS
            const auto limit = resolve_limits(d).max_projects;
            if (!exists && d.projects.size() >= limit)
                throw std::invalid_argument(std::format("expected at most {} projects in the workspace", limit));
#endif
            d.projects[name] = std::move(s);
            detail::bump(d, d.revisions.projects[name]);
        });
    }

    void remove_project(const std::string& name) {
        change([&](document& d) {
            if (!d.projects.erase(name))
                throw not_found(std::format("expected a project named '{}'", name));
            d.revisions.projects.erase(name);
        });
    }

private:
    template <class edit_type> void change(edit_type edit) {
        std::lock_guard write_lock(write_mutex_);
        auto next = *current();
        edit(next);
        validate(next);
        if (file_)
            save(next);
        auto published = std::make_shared<const document>(std::move(next));
        std::unique_lock held(snapshot_mutex_);
        current_ = std::move(published);
    }

    void save(const document& d) const {
        auto text = write(d);
        if (!d.server.database.empty())
            durability::durable_private_write(*file_, text);
        else
            durability::durable_write(*file_, text, false, ".tmp");
    }

    mutable std::mutex write_mutex_;
    mutable std::shared_mutex snapshot_mutex_;
    snapshot current_;
    std::optional<std::filesystem::path> file_;
};

class slots {
public:
    slots(std::size_t cores, store::snapshot first) : slots_(cores, first) {}

    auto slot(std::size_t core) const -> const store::snapshot& { return slots_[core]; }
    auto current(std::size_t core) const -> store::snapshot { return slots_[core]; }
    void set(std::size_t core, store::snapshot snapshot) { slots_[core] = std::move(snapshot); }

private:
    std::vector<store::snapshot> slots_;
};
inline auto field_descriptions() -> const std::map<std::string, std::string, std::less<>>& {
    static const std::map<std::string, std::string, std::less<>> descriptions{
        {"max_file_bytes", "Maximum bytes per source file; unsigned integer, 0 allowed. Example: 4194304."},
#ifdef FUGHETTA_LIMITS
        {"max_project_bytes", "Maximum stored bytes per project; unsigned integer. Example: 1073741824."},
        {"max_tool_calls_per_minute", "Workspace MCP tool admissions per UTC minute. Omit for unlimited. Zero blocks all tool calls."},
        {"max_compiler_runs_per_minute", "Workspace frontend starts per UTC minute. Cached results and joined requests use no starts. Omit for unlimited."},
        {"max_workspace_bytes", "Maximum stored bytes of all projects, history included; unsigned integer. Example: 10737418240."},
        {"max_projects", "Maximum projects; unsigned integer. Example: 100."},

#endif
        {"read_max_lines", "Maximum lines per file read; unsigned integer. Example: 2000."},
        {"read_max_bytes", "Maximum bytes per file read; unsigned integer. Example: 262144."},
        {"list_max_entries", "Maximum directory entries returned; unsigned integer. Example: 2000."},
        {"search_max_matches", "Maximum search matches returned; unsigned integer. Example: 200."},
        {"http_bind", "HTTP listen address. Example: 127.0.0.1."},
        {"http_port", "HTTP listen port, integer 0-65535. Example: 8080."},
        {"storage", "Nonempty gateway storage directory. Example: state."},
        {"database", "PostgreSQL builds only: connection string of the database that holds the edit journals. SQLite builds keep them under storage."},
        {"allowed_origins", "Allowed browser origins, exact strings. Example: [https://console.example.com]."},
        {"max_request_bytes", "Maximum HTTP request body bytes; unsigned integer. Example: 8388608."},
        {"auth", "What callers are checked against; the next request uses the saved value."},
        {"gateway", "Hosted builds only: origin of the gateway that signs callers in; set by fughetta-service login. Example: https://gateway.example.com."},
        {"tokens", "Self-hosted builds only: access tokens by name, lowercase hex SHA-256 hash of the token, role owner or member."},
        {"hash", "Lowercase hex SHA-256 hash of a bearer token."},
        {"role", "owner or member."},
        {"ignore", "Nonempty source ignore patterns. Example: [build, *.o]."},
        {"disabled_tools", "Tools withheld from the project's agents, by name. Example: [remove, move]."},
        {"limits", "Resource limits; omitted fields retain the configured default or parent value."},
        {"tools", "Executable paths by tool name; tools left out are looked up on PATH. Example: {cloudflared: /usr/local/bin/cloudflared}."},
        {"server", "Gateway server settings."},
        {"value", "Complete replacement section value; read the section and preserve fields that should remain."},
        {"body", "REST request body; section saves require revision and value."},
    };
    return descriptions;
}

inline auto annotate(json::value value) -> json::value {
    if (auto object = value.to_object()) {
        auto out = *object;
        for (auto& [key, child] : out) {
            child = annotate(std::move(child));
            if (key == "properties") {
                auto properties = child.to_object().value();
                for (auto& [name, property] : properties) {
                    if (auto found = field_descriptions().find(name); found != field_descriptions().end()) {
                        auto fields = property.to_object().value();
                        fields["description"] = found->second;
                        property = fields;
                    }
                }
                child = properties;
            }
        }
        return out;
    }
    if (auto array = value.to_array()) {
        auto out = *array;
        for (auto& child : out)
            child = annotate(std::move(child));
        return out;
    }
    return value;
}

template <class element_type> auto schema() -> json::value { return annotate(json::schema<element_type, json::strict>()); }

inline auto project_schema() -> const json::value& {
    static const auto schema = annotate(json::schema<settings, json::strict>());
    return schema;
}

}
