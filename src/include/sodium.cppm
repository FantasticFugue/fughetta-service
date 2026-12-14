module;
#include <sodium.h>
export module sodium;

export using ::crypto_auth_hmacsha256_final;
export using ::crypto_auth_hmacsha256_init;
export using ::crypto_auth_hmacsha256_state;
export using ::crypto_auth_hmacsha256_update;
export using ::crypto_hash_sha256;
export using ::crypto_hash_sha256_final;
export using ::crypto_hash_sha256_init;
export using ::crypto_hash_sha256_state;
export using ::crypto_hash_sha256_update;
export using ::crypto_sign_detached;
export using ::crypto_sign_seed_keypair;
export using ::crypto_sign_verify_detached;
export using ::randombytes_buf;
export using ::sodium_bin2hex;
export using ::sodium_hex2bin;
export using ::sodium_init;
export using ::sodium_memcmp;
export using ::sodium_memzero;

export namespace sodium {
inline constexpr ::size_t hash_sha256_bytes = crypto_hash_sha256_BYTES;
inline constexpr ::size_t sign_bytes = crypto_sign_BYTES;
inline constexpr ::size_t sign_publickeybytes = crypto_sign_PUBLICKEYBYTES;
}
