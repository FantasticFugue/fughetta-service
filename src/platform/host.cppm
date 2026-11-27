export module host;
import std;
import constants;

export namespace host {
extern const std::string_view default_data_root;
extern const std::string_view os;
extern const std::string_view arch;

auto environment() -> std::map<std::string, std::string, std::less<>>;
auto environment_value(std::string_view name) -> std::optional<std::string>;
// This process's environment without the variables that name the unit that started it: a managed child inherits the build
// environment, not the parent's journal, notifier or instance identity.
inline auto child_environment() -> std::map<std::string, std::string, std::less<>> {
    auto env = environment();
    for (auto name : constants::instance_environment)
        if (auto found = env.find(name); found != env.end())
            env.erase(found);
    return env;
}
void set_environment_if_absent(const std::string& name, const std::string& value);
// PATH discovery selects executables. Explicit mappings may also name
// readable tool resources launched through an interpreter.
auto resolve_tools(const std::map<std::string, std::string, std::less<>>& mapped = {}, const std::vector<std::string>& wanted = {})
    -> std::map<std::string, std::string, std::less<>>;
auto detect_tools(const std::map<std::string, std::string, std::less<>>& mapped = {}) -> std::vector<std::string>;
auto available_cpus() noexcept -> unsigned;
auto executable() -> std::filesystem::path;
auto name() -> std::string;
} // namespace host
