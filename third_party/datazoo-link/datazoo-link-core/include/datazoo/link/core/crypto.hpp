#pragma once

#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "datazoo/link/core/errors.hpp"

typedef struct evp_pkey_st EVP_PKEY;

namespace datazoo::link::core {

// ---- Encoding & CSPRNG & constant-time helpers --------------------------------

std::string b64url_encode(std::string_view in);
std::string b64url_decode(std::string_view in);  // throws Error on invalid input
std::string b64std_encode(std::string_view in);
std::string b64std_decode(std::string_view in);  // throws Error on invalid input
std::string hex_encode(std::string_view in);
std::string hex_decode(std::string_view hex);    // throws Error on invalid input

std::string rand_bytes(size_t n);
std::string rand_hex(size_t n);  // n random bytes -> 2n lower-case hex chars

// Constant-time byte string equality (uses OpenSSL CRYPTO_memcmp).
bool ct_equals(std::string_view a, std::string_view b) noexcept;
// Overwrites sensitive string buffer in place using OPENSSL_cleanse.
void cleanse(std::string& s) noexcept;

// ---- Digests & MAC ------------------------------------------------------------

std::string sha256(std::string_view in);      // 32 raw bytes
std::string sha256_hex(std::string_view in);  // 64 lower-case hex chars
std::string hmac_sha256(std::string_view key, std::string_view msg);  // 32 raw bytes

// ---- String & strict URL utilities --------------------------------------------

std::string lower(std::string s);
bool iequals(std::string_view a, std::string_view b) noexcept;
std::string trim(std::string_view s);
std::vector<std::string> split_csv(std::string_view s);
std::string url_encode(std::string_view s);
std::string url_decode(std::string_view s);
std::string query_get(std::string_view query, std::string_view name);
std::string env_or(const char* name, const std::string& def = {});

struct Url {
    std::string scheme;
    std::string host;
    std::string port;
    std::string target;  // path + optional ?query
    bool tls() const noexcept { return scheme == "https" || scheme == "wss"; }
};

// Strict authority parser: rejects userinfo, backslash, control chars, invalid ports.
// Never echoes raw secret-bearing URLs in error strings.
Url parse_url(std::string_view url);

// ---- OpenSSL 3 P-256 keys & ES256 ---------------------------------------------

class PKey {
public:
    PKey() = default;
    explicit PKey(EVP_PKEY* raw);  // takes ownership
    EVP_PKEY* get() const noexcept { return p_.get(); }
    explicit operator bool() const noexcept { return static_cast<bool>(p_); }

private:
    std::shared_ptr<EVP_PKEY> p_;
};

PKey ec_generate();  // prime256v1 (P-256)
std::string ec_private_pem(const PKey& k);
PKey ec_private_from_pem(std::string_view pem);  // rejects non-P-256 keys
PKey public_from_pem(std::string_view pem);      // SubjectPublicKeyInfo; rejects non-P-256 keys
PKey ec_public_from_xy(std::string_view x32, std::string_view y32);
void ec_xy(const PKey& k, std::string& x32, std::string& y32);

// Raw r||s (64 bytes) per JWS ES256 (RFC 7518 §3.4).
std::string der_to_raw(std::string_view der);
std::string es256_sign(const PKey& priv, std::string_view msg);
bool es256_verify(const PKey& pub, std::string_view msg, std::string_view sig64) noexcept;

struct Jwk {
    std::string kty;
    std::string kid;
    std::string alg;
    std::string use;
    std::string crv;
    std::string x;
    std::string y;

    nlohmann::json to_json() const;
    static Jwk from_json(const nlohmann::json& j);
    bool is_p256() const noexcept { return kty == "EC" && crv == "P-256"; }
    PKey ec() const;  // throws Error unless valid EC P-256 point
};

// RFC 7638 JWK thumbprint (base64url(SHA-256(canonical EC JWK))).
std::string thumbprint(const PKey& ec_pub);
std::string jwk_thumbprint(const Jwk& jwk);
Jwk jwk_from_ec(const PKey& pub);  // sets kid = recomputed RFC 7638 thumbprint

}  // namespace datazoo::link::core
