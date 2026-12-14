export module utility:exceptions;

import std;
export import :retained;

export namespace util {
template <class error_type> auto copy_current_exception(const error_type&) noexcept -> std::exception_ptr { return std::current_exception(); }

inline auto capture_current_exception() noexcept -> std::exception_ptr { return std::current_exception(); }

template <class error_type> auto make_exception_ptr(error_type&& error) noexcept -> std::exception_ptr {
    return std::make_exception_ptr(std::forward<error_type>(error));
}
}
