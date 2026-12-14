module;
#include <openssl/evp.h>
export module openssl;
import std;

export namespace openssl {
class sha256 {
    struct release {
        void operator()(EVP_MD_CTX* state) const noexcept { EVP_MD_CTX_free(state); }
    };
    std::unique_ptr<EVP_MD_CTX, release> state_{EVP_MD_CTX_new()};

public:
    sha256() {
        if (!state_ || EVP_DigestInit_ex(state_.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("expected an OpenSSL SHA-256 context to initialize");
    }
    void update(std::string_view bytes) {
        if (EVP_DigestUpdate(state_.get(), bytes.data(), bytes.size()) != 1)
            throw std::runtime_error("expected an OpenSSL SHA-256 update to succeed");
    }
    auto finish() -> std::array<std::uint8_t, 32> {
        std::array<std::uint8_t, 32> digest;
        if (EVP_DigestFinal_ex(state_.get(), digest.data(), nullptr) != 1)
            throw std::runtime_error("expected an OpenSSL SHA-256 digest to finalize");
        return digest;
    }
};
}
