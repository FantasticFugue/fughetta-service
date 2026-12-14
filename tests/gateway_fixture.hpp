#pragma once

namespace fixture {
inline auto base64url(std::string_view bytes) -> std::string {
    static constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    std::uint32_t buffer = 0;
    std::int32_t bits = 0;
    for (unsigned char c : bytes) {
        buffer = (buffer << 8) | c;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(alphabet[(buffer >> bits) & 63]);
        }
    }
    if (bits > 0)
        out.push_back(alphabet[(buffer << (6 - bits)) & 63]);
    return out;
}

struct signer {
    std::string kid = "k1";
    std::array<unsigned char, 32> public_key{};
    std::array<unsigned char, 64> secret_key{};

    explicit signer(std::string id = "k1", unsigned char seed_byte = 7) : kid(std::move(id)) {
        std::array<unsigned char, 32> seed{};
        seed.fill(seed_byte);
        crypto_sign_seed_keypair(public_key.data(), secret_key.data(), seed.data());
    }

    auto published() const -> std::string {
        return std::format(R"({{"keys":[{{"kty":"OKP","crv":"Ed25519","alg":"EdDSA","use":"sig","kid":"{}","x":"{}"}}]}})", kid,
                           base64url({reinterpret_cast<const char*>(public_key.data()), public_key.size()}));
    }

    auto sign(const gateway::claims& stated) const -> std::string {
        auto body = json::write(stated);
        auto input = base64url(std::format(R"({{"alg":"EdDSA","typ":"JWT","kid":"{}"}})", kid)) + "." + base64url(body);
        std::array<unsigned char, 64> signature{};
        crypto_sign_detached(signature.data(), nullptr, reinterpret_cast<const unsigned char*>(input.data()), input.size(), secret_key.data());
        return input + "." + base64url({reinterpret_cast<const char*>(signature.data()), signature.size()});
    }
};

inline auto now_seconds() -> std::int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

inline auto claims_for(std::string workspace, std::string issuer, std::int64_t now, std::string jti = "j1") -> gateway::claims {
    return {.iss = std::move(issuer),
            .aud = std::move(workspace),
            .sub = "user-1",
            .role = "member",
            .caller = "Claude Code",
            .email = "a@example.com",
            .client = std::nullopt,
            .iat = now,
            .exp = now + 60,
            .jti = std::move(jti)};
}
}
