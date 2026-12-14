export module gateway;
import std;
import utility;
import json;
import sodium;

export namespace gateway {
inline constexpr std::string_view key_set_path = "/.well-known/jwks.json";
inline constexpr std::int64_t clock_skew = 30;
inline constexpr std::int64_t longest_lifetime = 300;

struct key {
    std::string kid;
    std::array<unsigned char, 32> public_key{};
};

struct claims {
    std::string iss;
    std::string aud;
    std::string sub;
    std::string role;
    std::string caller;
    std::optional<std::string> email;
    std::optional<std::string> client;
    std::int64_t iat = 0;
    std::int64_t exp = 0;
    std::string jti;
};

enum class refusal : std::uint8_t { malformed, unknown_key, bad_signature, wrong_issuer, wrong_audience, expired, replayed };

constexpr auto describe(refusal r) noexcept -> std::string_view {
    switch (r) {
    case refusal::malformed:
        return "the gateway token is malformed";
    case refusal::unknown_key:
        return "the gateway token is signed with an unknown key";
    case refusal::bad_signature:
        return "the gateway token signature does not verify";
    case refusal::wrong_issuer:
        return "the gateway token is from another gateway";
    case refusal::wrong_audience:
        return "the gateway token is for another workspace";
    case refusal::expired:
        return "the gateway token is expired or not yet valid";
    case refusal::replayed:
        return "the gateway token was already used";
    }
    return "the gateway token is refused";
}
}

namespace gateway::detail {
auto base64url(std::string_view text) -> std::optional<std::string> {
    std::string out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t buffer = 0;
    std::uint32_t bits = 0;
    for (char c : text) {
        std::int32_t value = -1;
        if (c >= 'A' && c <= 'Z')
            value = c - 'A';
        else if (c >= 'a' && c <= 'z')
            value = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            value = c - '0' + 52;
        else if (c == '-')
            value = 62;
        else if (c == '_')
            value = 63;
        if (value < 0)
            return std::nullopt;
        buffer = (buffer << 6) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xff));
        }
    }
    if (bits >= 6 || (buffer & ((1u << bits) - 1)) != 0)
        return std::nullopt;
    return out;
}

struct header {
    std::string alg;
    std::string kid;
};

struct published_key {
    std::string kid;
    std::string kty;
    std::string crv;
    std::string x;
};

struct published_set {
    std::vector<published_key> keys;
};
}

export namespace gateway {
inline auto parse_keys(std::string_view text) -> std::vector<key> {
    auto set = json::read<detail::published_set, json::defaults>(text);
    if (!set)
        throw std::runtime_error(std::format("expected a valid gateway key set: {}", set.error().what()));
    std::vector<key> out;
    for (const auto& entry : set->keys) {
        if (entry.kty != "OKP" || entry.crv != "Ed25519" || entry.kid.empty())
            continue;
        const auto bytes = detail::base64url(entry.x);
        if (!bytes || bytes->size() != sodium::sign_publickeybytes)
            continue;
        key k{.kid = entry.kid};
        std::memcpy(k.public_key.data(), bytes->data(), k.public_key.size());
        out.push_back(std::move(k));
    }
    if (out.empty())
        throw std::runtime_error("expected the gateway key set to hold an Ed25519 key");
    return out;
}

class verifier {
public:
    void replace(std::vector<key> keys) {
        std::unique_lock lock(keys_mutex_);
        keys_ = std::move(keys);
    }

    auto loaded() const -> bool {
        std::shared_lock lock(keys_mutex_);
        return !keys_.empty();
    }

    void request_refresh() noexcept { stale_.store(true, std::memory_order_relaxed); }
    auto take_refresh() noexcept -> bool { return stale_.exchange(false, std::memory_order_relaxed); }

    auto verify(std::string_view token, std::string_view issuer, std::string_view audience, bool repeatable, std::int64_t now)
        -> std::expected<claims, refusal> {
        const auto first = token.find('.');
        const auto second = first == std::string_view::npos ? first : token.find('.', first + 1);
        if (second == std::string_view::npos || token.find('.', second + 1) != std::string_view::npos)
            return std::unexpected(refusal::malformed);
        const auto header_text = detail::base64url(token.substr(0, first));
        const auto body_text = detail::base64url(token.substr(first + 1, second - first - 1));
        const auto signature = detail::base64url(token.substr(second + 1));
        if (!header_text || !body_text || !signature || signature->size() != sodium::sign_bytes)
            return std::unexpected(refusal::malformed);
        const auto head = json::read<detail::header, json::defaults>(*header_text);
        if (!head || head->alg != "EdDSA")
            return std::unexpected(refusal::malformed);

        const auto signing_input = token.substr(0, second);
        {
            std::shared_lock lock(keys_mutex_);
            const auto found = std::ranges::find(keys_, head->kid, &key::kid);
            if (found == keys_.end())
                return std::unexpected(refusal::unknown_key);
            if (crypto_sign_verify_detached(util::bytes_as<unsigned char>(*signature).data(), util::bytes_as<unsigned char>(signing_input).data(),
                                            signing_input.size(), found->public_key.data()) != 0)
                return std::unexpected(refusal::bad_signature);
        }

        auto stated = json::read<claims, json::defaults>(*body_text);
        if (!stated || stated->jti.empty() || stated->sub.empty() || stated->caller.empty())
            return std::unexpected(refusal::malformed);
        if (stated->iss != issuer)
            return std::unexpected(refusal::wrong_issuer);
        if (stated->aud != audience)
            return std::unexpected(refusal::wrong_audience);
        if (stated->exp <= stated->iat || stated->exp - stated->iat > longest_lifetime || stated->iat > now + clock_skew || stated->exp + clock_skew <= now)
            return std::unexpected(refusal::expired);
        if (!repeatable && !remember(stated->jti, stated->exp + clock_skew, now))
            return std::unexpected(refusal::replayed);
        return std::move(*stated);
    }

private:
    auto remember(const std::string& id, std::int64_t until, std::int64_t now) -> bool {
        std::lock_guard lock(seen_mutex_);
        while (!expiry_.empty() && expiry_.begin()->first <= now) {
            seen_.erase(expiry_.begin()->second);
            expiry_.erase(expiry_.begin());
        }
        if (!seen_.insert(id).second)
            return false;
        expiry_.emplace(until, id);
        return true;
    }

    std::atomic<bool> stale_{false};
    mutable std::shared_mutex keys_mutex_;
    std::vector<key> keys_;
    std::mutex seen_mutex_;
    std::unordered_set<std::string> seen_;
    std::multimap<std::int64_t, std::string> expiry_;
};
}
