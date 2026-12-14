export module utility:retained;

import std;

export namespace util {
struct retained_exception {
    virtual ~retained_exception() = default;
    virtual auto retain() const noexcept -> std::exception_ptr = 0;
};
}
