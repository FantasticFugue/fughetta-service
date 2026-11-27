module;
#include <stdlib.h>
#include <windows.h>
module host;
import std;
import winapi;

namespace host {
auto available_cpus() noexcept -> unsigned {
    DWORD_PTR process, system;
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &process, &system) && process)
        return static_cast<unsigned>(std::popcount(process));
    return ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
}
auto executable() -> std::filesystem::path {
    std::wstring buffer(32768, L'\0');
    auto size = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (!size || size == buffer.size())
        winapi::fail("GetModuleFileName");
    buffer.resize(size);
    return std::filesystem::path{buffer};
}
const std::string_view default_data_root = "C:/ProgramData/service";
const std::string_view os = "windows";
namespace {
const std::string architecture = [] {
    SYSTEM_INFO info{};
    ::GetNativeSystemInfo(&info);
    switch (info.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64:
        return std::string{"x86_64"};
    case PROCESSOR_ARCHITECTURE_ARM64:
        return std::string{"arm64"};
    case PROCESSOR_ARCHITECTURE_INTEL:
        return std::string{"x86"};
    default:
        return std::to_string(info.wProcessorArchitecture);
    }
}();
} // namespace
const std::string_view arch = architecture;
auto environment() -> std::map<std::string, std::string, std::less<>> {
    auto block = ::GetEnvironmentStringsW();
    if (!block)
        winapi::fail("GetEnvironmentStrings");
    std::map<std::string, std::string, std::less<>> result;
    try {
        for (auto p = block; *p; p += std::wcslen(p) + 1) {
            std::wstring_view entry{p};
            auto eq = entry.find(L'=', entry.front() == L'=' ? 1 : 0);
            if (eq != entry.npos)
                result.emplace(winapi::utf8(entry.substr(0, eq)), winapi::utf8(entry.substr(eq + 1)));
        }
    } catch (...) {
        ::FreeEnvironmentStringsW(block);
        throw;
    }
    ::FreeEnvironmentStringsW(block);
    return result;
}
auto environment_value(std::string_view name) -> std::optional<std::string> {
    if (name.empty() || name.contains('\0'))
        return std::nullopt;
    const auto key = winapi::wide(name);
    std::wstring value;
    for (;;) {
        ::SetLastError(ERROR_SUCCESS);
        const auto size = ::GetEnvironmentVariableW(key.c_str(), value.empty() ? nullptr : value.data(), static_cast<DWORD>(value.size()));
        if (!size) {
            const auto error = ::GetLastError();
            if (error == ERROR_ENVVAR_NOT_FOUND)
                return std::nullopt;
            if (error == ERROR_SUCCESS)
                return std::string{};
            winapi::fail("GetEnvironmentVariable");
        }
        if (size < value.size())
            return winapi::utf8(std::wstring_view{value.data(), size});
        value.resize(size);
    }
}
void set_environment_if_absent(const std::string& name, const std::string& value) {
    if (environment_value(name))
        return;
    const auto key = winapi::wide(name), contents = winapi::wide(value);
    if (auto error = ::_wputenv_s(key.c_str(), contents.c_str()))
        throw std::system_error(error, std::generic_category(), "update CRT environment");
    if (!::SetEnvironmentVariableW(key.c_str(), contents.c_str()))
        winapi::fail("SetEnvironmentVariable");
}
auto resolve_tools(const std::map<std::string, std::string, std::less<>>& mapped, const std::vector<std::string>& wanted)
    -> std::map<std::string, std::string, std::less<>> {
    std::map<std::string, std::string, std::less<>> found;
    const auto path = environment_value("PATH").value_or("");
    for (auto dir : std::views::split(path, ';')) {
        std::error_code ec;
        auto folder = std::filesystem::path{winapi::wide(std::string_view{dir.begin(), dir.end()})};
        if (folder.empty())
            continue;
        if (!wanted.empty()) {
            for (const auto& name : wanted)
                for (const auto extension : {".exe", ".com"}) {
                    auto file = folder / winapi::wide(name + extension);
                    if (std::filesystem::is_regular_file(file, ec) && !ec)
                        found.try_emplace(name, winapi::utf8(std::filesystem::absolute(file).native()));
                }
            continue;
        }
        for (const auto& file : std::filesystem::directory_iterator(folder, ec)) {
            if (!file.is_regular_file(ec) || ec)
                continue;
            auto extension = winapi::utf8(file.path().extension().native());
            std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return std::tolower(c); });
            if (extension != ".exe" && extension != ".com")
                continue;
            auto name = winapi::utf8(file.path().stem().native());
            std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
            if (!wanted.empty() && !std::ranges::contains(wanted, name))
                continue;
            found.try_emplace(name, winapi::utf8(std::filesystem::absolute(file.path()).native()));
        }
    }
    for (const auto& [name, path] : mapped) {
        found.erase(name);
        // A mapped tool can be a helper assembly or an interpreted script.
        std::error_code ec;
        const auto native_path = std::filesystem::path{winapi::wide(path)};
        if (std::filesystem::is_regular_file(native_path, ec) && !ec) {
            found[name] = winapi::utf8(std::filesystem::absolute(native_path).native());
            continue;
        }
        auto wanted = winapi::wide(path);
        auto count = ::SearchPathW(nullptr, wanted.c_str(), L".exe", 0, nullptr, nullptr);
        if (!count)
            continue;
        std::wstring resolved(count + 1, L'\0');
        auto used = ::SearchPathW(nullptr, wanted.c_str(), L".exe", static_cast<DWORD>(resolved.size()), resolved.data(), nullptr);
        if (used && used < resolved.size())
            found[name] = winapi::utf8(std::wstring_view{resolved.data(), used});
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
    DWORD count = 0;
    ::GetComputerNameExW(ComputerNameDnsHostname, nullptr, &count);
    std::wstring text(count, L'\0');
    if (!::GetComputerNameExW(ComputerNameDnsHostname, text.data(), &count))
        winapi::fail("GetComputerNameEx");
    return winapi::utf8(std::wstring_view{text.data(), count});
}
} // namespace host
