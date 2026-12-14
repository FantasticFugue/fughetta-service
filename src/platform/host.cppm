export module host;
import std;
import constants;

export namespace host {
extern const std::string_view default_data_root;
extern const std::string_view os;
extern const std::string_view arch;

auto environment() -> std::map<std::string, std::string, std::less<>>;
auto environment_value(std::string_view name) -> std::optional<std::string>;
inline auto child_environment() -> std::map<std::string, std::string, std::less<>> {
    auto env = environment();
    for (auto name : constants::instance_environment)
        if (auto found = env.find(name); found != env.end())
            env.erase(found);
    return env;
}
void set_environment_if_absent(const std::string& name, const std::string& value);
auto resolve_tools(const std::map<std::string, std::string, std::less<>>& mapped = {}, const std::vector<std::string>& wanted = {})
    -> std::map<std::string, std::string, std::less<>>;
auto detect_tools(const std::map<std::string, std::string, std::less<>>& mapped = {}) -> std::vector<std::string>;
auto executable() -> std::filesystem::path;
auto name() -> std::string;
auto lookup(const std::string& host) -> std::vector<std::string>;
}
