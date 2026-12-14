export module utility:exceptions;

import std;
export import :retained;

export namespace util {
template <class error_type> auto copy_current_exception(const error_type& error) noexcept -> std::exception_ptr {
    if (typeid(error) != typeid(error_type))
        return std::current_exception();
    struct captured final : error_type {
        explicit captured(const error_type& original) : error_type(original) {}
    };
    try {
        throw captured{error};
    } catch (...) {
        return std::current_exception();
    }
}

auto capture_current_exception() noexcept -> std::exception_ptr;

template <class error_type> auto make_exception_ptr(error_type&& error) noexcept -> std::exception_ptr {
    try {
        throw std::forward<error_type>(error);
    } catch (...) {
        return capture_current_exception();
    }
}
}

namespace util {
auto capture_current_exception() noexcept -> std::exception_ptr {
    try {
        throw;
    } catch (const retained_exception& error) {
        return error.retain();
    } catch (const std::filesystem::filesystem_error& error) {
        return copy_current_exception(error);
    } catch (const std::ios_base::failure& error) {
        return copy_current_exception(error);
    } catch (const std::system_error& error) {
        return copy_current_exception(error);
    } catch (const std::format_error& error) {
        return copy_current_exception(error);
    } catch (const std::invalid_argument& error) {
        return copy_current_exception(error);
    } catch (const std::domain_error& error) {
        return copy_current_exception(error);
    } catch (const std::length_error& error) {
        return copy_current_exception(error);
    } catch (const std::out_of_range& error) {
        return copy_current_exception(error);
    } catch (const std::logic_error& error) {
        return copy_current_exception(error);
    } catch (const std::range_error& error) {
        return copy_current_exception(error);
    } catch (const std::overflow_error& error) {
        return copy_current_exception(error);
    } catch (const std::underflow_error& error) {
        return copy_current_exception(error);
    } catch (const std::runtime_error& error) {
        return copy_current_exception(error);
    } catch (...) {
        return std::current_exception();
    }
}
}
