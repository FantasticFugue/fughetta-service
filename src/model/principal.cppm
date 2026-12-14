export module principal;
import std;
import meta;
export import content;

export namespace principals {
enum class role : std::uint8_t { anonymous, member, owner, host, service };

struct actor {
    std::string issuer;
    std::string user;
    std::string caller;
    principals::role role = principals::role::anonymous;
    std::string email{};
    std::optional<std::string> client{};
};

inline auto identity_key(const actor& who) -> std::string {
    return std::to_string(who.issuer.size()) + ":" + who.issuer + std::to_string(who.user.size()) + ":" + who.user + std::to_string(who.caller.size()) + ":" +
           who.caller;
}

constexpr auto rank(role r) noexcept -> std::int32_t {
    switch (r) {
    case role::member:
        return 1;
    case role::owner:
        return 2;
    case role::host:
        return 3;
    case role::anonymous:
    case role::service:
        return 0;
    }
    return 0;
}

constexpr auto parse_role(std::string_view text) -> std::optional<role> { return meta::parse<role>(text); }

inline auto service_actor(std::string_view service) -> actor {
    return {.issuer = "source", .user = std::string{service}, .caller = std::string{service}, .role = role::service};
}
}
