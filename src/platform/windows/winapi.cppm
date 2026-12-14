export module winapi;
import std;
import win32;

export namespace winapi {
inline constexpr wchar_t child_stop_handle[] = L"FUG_CHILD_STOP_HANDLE";

inline auto path(const std::filesystem::path& value) -> std::wstring {
    auto full = std::filesystem::absolute(value).lexically_normal().make_preferred().native();
    if (full.starts_with(L"\\\\?\\"))
        return full;
    if (full.starts_with(L"\\\\"))
        return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
}
[[noreturn]] inline void fail(const char* what, DWORD error = ::GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), std::format("expected {} to succeed", what));
}
struct handle {
    HANDLE value = nullptr;
    explicit handle(HANDLE h = nullptr) noexcept : value(h) {}
    handle(const handle&) = delete;
    handle(handle&& h) noexcept : value(std::exchange(h.value, nullptr)) {}
    auto operator=(handle&& h) noexcept -> handle& {
        if (this != &h) {
            reset();
            value = std::exchange(h.value, nullptr);
        }
        return *this;
    }
    ~handle() { reset(); }
    void reset() noexcept {
        if (value && value != win32::invalid_handle_value)
            ::CloseHandle(value);
        value = nullptr;
    }
};
inline auto wide(std::string_view text) -> std::wstring {
    if (text.empty())
        return {};
    auto n = ::MultiByteToWideChar(win32::cp_utf8, win32::mb_err_invalid_chars, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!n)
        fail("UTF-8 conversion");
    std::wstring result(n, L'\0');
    if (!::MultiByteToWideChar(win32::cp_utf8, win32::mb_err_invalid_chars, text.data(), static_cast<int>(text.size()), result.data(), n))
        fail("UTF-8 conversion");
    return result;
}
inline auto utf8(std::wstring_view text) -> std::string {
    if (text.empty())
        return {};
    auto n = ::WideCharToMultiByte(win32::cp_utf8, win32::wc_err_invalid_chars, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (!n)
        fail("UTF-16 conversion");
    std::string result(n, '\0');
    if (!::WideCharToMultiByte(win32::cp_utf8, win32::wc_err_invalid_chars, text.data(), static_cast<int>(text.size()), result.data(), n, nullptr, nullptr))
        fail("UTF-16 conversion");
    return result;
}
inline void limits(HANDLE job, std::optional<std::uint64_t> memory, std::optional<std::uint32_t> cpu) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = win32::job_object_limit_kill_on_job_close;
    if (memory) {
        info.BasicLimitInformation.LimitFlags |= win32::job_object_limit_job_memory;
        info.JobMemoryLimit = *memory;
    }
    if (cpu) {
        info.BasicLimitInformation.LimitFlags |= win32::job_object_limit_job_time;
        info.BasicLimitInformation.PerJobUserTimeLimit.QuadPart = std::uint64_t{*cpu} * 10000000;
    }
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info))
        fail("SetInformationJobObject");
}
}
