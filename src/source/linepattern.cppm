module;
#include <re2/re2.h>
export module linepattern;
import std;

export namespace linepattern {
class regex {
public:
    explicit regex(std::string_view pattern) : compiled_(pattern, RE2::Quiet) {}

    auto valid() const -> bool { return compiled_.ok(); }
    auto error() const -> std::string_view { return compiled_.error(); }
    auto matches(std::string_view line) const -> bool { return RE2::PartialMatch(line, compiled_); }

private:
    RE2 compiled_;
};
} // namespace linepattern
