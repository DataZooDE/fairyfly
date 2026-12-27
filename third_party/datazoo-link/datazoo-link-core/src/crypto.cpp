#include "datazoo/link/core/crypto.hpp"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace datazoo::link::core {

namespace {

// Ensures failed crypto calls never leave stale entries on the thread-local OpenSSL ERR stack.
struct ErrClearGuard {
    ~ErrClearGuard() noexcept { ERR_clear_error(); }
};

int refuse_pem_password(char*, int, int, void*) noexcept {
    return 0;  // Never prompt on stdin for encrypted PEM keys.
}

template <class T, void (*F)(T*)>
struct Del {
    void operator()(T* p) const noexcept {
        if (p) F(p);
    }
};
struct BioDel {
    void operator()(BIO* b) const noexcept { BIO_free(b); }
};
using BioP = std::unique_ptr<BIO, BioDel>;
using BnP = std::unique_ptr<BIGNUM, Del<BIGNUM, BN_free>>;
using CtxP = std::unique_ptr<EVP_PKEY_CTX, Del<EVP_PKEY_CTX, EVP_PKEY_CTX_free>>;
using MdCtxP = std::unique_ptr<EVP_MD_CTX, Del<EVP_MD_CTX, EVP_MD_CTX_free>>;
using BldP = std::unique_ptr<OSSL_PARAM_BLD, Del<OSSL_PARAM_BLD, OSSL_PARAM_BLD_free>>;
using ParamsP = std::unique_ptr<OSSL_PARAM, Del<OSSL_PARAM, OSSL_PARAM_free>>;
using SigP = std::unique_ptr<ECDSA_SIG, Del<ECDSA_SIG, ECDSA_SIG_free>>;

const char* kB64Url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
const char* kB64Std = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64_encode(std::string_view in, const char* tbl, bool pad) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t v = (static_cast<uint8_t>(in[i]) << 16) |
                     (static_cast<uint8_t>(in[i + 1]) << 8) |
                     static_cast<uint8_t>(in[i + 2]);
        out += tbl[v >> 18];
        out += tbl[(v >> 12) & 63];
        out += tbl[(v >> 6) & 63];
        out += tbl[v & 63];
    }
    if (i + 1 == in.size()) {
        uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        out += tbl[v >> 18];
        out += tbl[(v >> 12) & 63];
        if (pad) out += "==";
    } else if (i + 2 == in.size()) {
        uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8);
        out += tbl[v >> 18];
        out += tbl[(v >> 12) & 63];
        out += tbl[(v >> 6) & 63];
        if (pad) out += '=';
    }
    return out;
}

std::string b64_decode(std::string_view in, bool url) {
    if (in.empty()) return {};
    int8_t rev[256];
    std::fill(rev, rev + 256, static_cast<int8_t>(-1));
    const char* tbl = url ? kB64Url : kB64Std;
    for (int i = 0; i < 64; ++i) rev[static_cast<uint8_t>(tbl[i])] = static_cast<int8_t>(i);

    if (!url) {
        if (in.size() % 4 != 0) {
            throw Error(ErrorCode::MalformedInput, "base64: length must be a multiple of 4");
        }
        size_t pads = 0;
        while (!in.empty() && in.back() == '=') {
            in.remove_suffix(1);
            ++pads;
        }
        if (pads > 2 || in.empty() || in.find('=') != std::string_view::npos) {
            throw Error(ErrorCode::MalformedInput, "base64: invalid padding");
        }
    } else {
        if (in.find('=') != std::string_view::npos) {
            throw Error(ErrorCode::MalformedInput, "base64url: padding not allowed");
        }
        if (in.size() % 4 == 1) {
            throw Error(ErrorCode::MalformedInput, "base64url: truncated input");
        }
    }

    std::string out;
    out.reserve(in.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        int8_t v = rev[static_cast<uint8_t>(c)];
        if (v < 0) throw Error(ErrorCode::MalformedInput, "base64: bad character");
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((acc >> bits) & 0xff);
        }
    }
    // Reject non-zero trailing unused bits to prevent signature/token malleability.
    if (bits > 0 && (acc & ((1u << bits) - 1u)) != 0) {
        throw Error(ErrorCode::MalformedInput, "base64: non-canonical trailing bits");
    }
    return out;
}

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string pad32(std::string s) {
    if (s.size() > 32) throw Error(ErrorCode::CryptoFailure, "integer too large for P-256");
    return std::string(32 - s.size(), '\0') + s;
}

std::string bn_bytes(const BIGNUM* b) {
    std::string s(static_cast<size_t>(BN_num_bytes(b)), '\0');
    BN_bn2bin(b, reinterpret_cast<unsigned char*>(s.data()));
    return s;
}

bool is_p256_key(const EVP_PKEY* k) noexcept {
    if (!k || EVP_PKEY_get_base_id(k) != EVP_PKEY_EC) return false;
    char group[64] = {};
    size_t len = 0;
    if (EVP_PKEY_get_utf8_string_param(k, OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof(group), &len) != 1) {
        ERR_clear_error();
        return false;
    }
    std::string_view g(group, len);
    return g == "prime256v1" || g == "P-256" || g == "secp256r1";
}

void require_p256(const EVP_PKEY* k) {
    if (!is_p256_key(k)) {
        ERR_clear_error();
        throw Error(ErrorCode::CryptoFailure, "key is not an EC P-256 key");
    }
}

}  // namespace

std::string b64url_encode(std::string_view in) { return b64_encode(in, kB64Url, false); }
std::string b64url_decode(std::string_view in) { return b64_decode(in, true); }
std::string b64std_encode(std::string_view in) { return b64_encode(in, kB64Std, true); }
std::string b64std_decode(std::string_view in) { return b64_decode(in, false); }

std::string hex_encode(std::string_view in) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        out.push_back(d[c >> 4]);
        out.push_back(d[c & 0x0f]);
    }
    return out;
}

std::string hex_decode(std::string_view hex) {
    if (hex.size() % 2 != 0) throw Error(ErrorCode::MalformedInput, "hex: odd length");
    std::string out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = hex_nibble(hex[i]);
        int lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) throw Error(ErrorCode::MalformedInput, "hex: invalid character");
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

std::string rand_bytes(size_t n) {
    ErrClearGuard guard;
    std::string b(n, '\0');
    if (n > 0 && RAND_bytes(reinterpret_cast<unsigned char*>(b.data()), static_cast<int>(n)) != 1) {
        throw Error(ErrorCode::CryptoFailure, "CSPRNG RAND_bytes failed");
    }
    return b;
}

std::string rand_hex(size_t n) { return hex_encode(rand_bytes(n)); }

bool ct_equals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

void cleanse(std::string& s) noexcept {
    if (!s.empty()) {
        OPENSSL_cleanse(s.data(), s.size());
    }
}

std::string sha256(std::string_view in) {
    ErrClearGuard guard;
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(in.data(), in.size(), md, &len, EVP_sha256(), nullptr) != 1) {
        throw Error(ErrorCode::CryptoFailure, "SHA-256 digest failed");
    }
    return std::string(reinterpret_cast<char*>(md), len);
}

std::string sha256_hex(std::string_view in) { return hex_encode(sha256(in)); }

std::string hmac_sha256(std::string_view key, std::string_view msg) {
    ErrClearGuard guard;
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!HMAC(EVP_sha256(),
              key.data(), static_cast<int>(key.size()),
              reinterpret_cast<const unsigned char*>(msg.data()), msg.size(),
              md, &len)) {
        throw Error(ErrorCode::CryptoFailure, "HMAC-SHA256 failed");
    }
    return std::string(reinterpret_cast<char*>(md), len);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
               return std::tolower(x) == std::tolower(y);
           });
}

std::string trim(std::string_view s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::vector<std::string> split_csv(std::string_view s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string_view::npos) j = s.size();
        std::string t = trim(s.substr(i, j - i));
        if (!t.empty()) out.push_back(std::move(t));
        if (j == s.size()) break;
        i = j + 1;
    }
    return out;
}

std::string url_encode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out.append(buf);
        }
    }
    return out;
}

std::string url_decode(std::string_view v) {
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '%' && i + 2 < v.size()) {
            int hi = hex_nibble(v[i + 1]);
            int lo = hex_nibble(v[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(v[i] == '+' ? ' ' : v[i]);
    }
    return out;
}

std::string query_get(std::string_view query, std::string_view name) {
    size_t i = 0;
    while (i < query.size()) {
        size_t j = query.find('&', i);
        if (j == std::string_view::npos) j = query.size();
        std::string_view kv = query.substr(i, j - i);
        auto eq = kv.find('=');
        if (kv.substr(0, eq) == name) {
            return eq == std::string_view::npos ? std::string() : url_decode(kv.substr(eq + 1));
        }
        i = j + 1;
    }
    return {};
}

std::string env_or(const char* name, const std::string& def) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : def;
}

Url parse_url(std::string_view url) {
    Url u;
    if (url.find('#') != std::string_view::npos) {
        throw Error(ErrorCode::MalformedInput, "bad url: fragments are not allowed");
    }
    auto p = url.find("://");
    if (p == std::string_view::npos) throw Error(ErrorCode::MalformedInput, "bad url: missing scheme");
    u.scheme = lower(std::string(url.substr(0, p)));
    std::string_view rest = url.substr(p + 3);
    auto slash = rest.find_first_of("/?");
    std::string_view hostport = rest.substr(0, slash);
    for (unsigned char c : hostport) {
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']' || c == '_')) {
            throw Error(ErrorCode::MalformedInput, "bad url: invalid authority");
        }
    }
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || c == '\\') {
            throw Error(ErrorCode::MalformedInput, "bad url: invalid character");
        }
    }
    u.target = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (!u.target.empty() && u.target[0] == '?') u.target = "/" + u.target;
    std::string port;
    if (!hostport.empty() && hostport[0] == '[') {
        auto close = hostport.find(']');
        if (close == std::string_view::npos) throw Error(ErrorCode::MalformedInput, "bad url: malformed IPv6 host");
        u.host = std::string(hostport.substr(0, close + 1));
        std::string_view after = hostport.substr(close + 1);
        if (!after.empty()) {
            if (after[0] != ':') throw Error(ErrorCode::MalformedInput, "bad url: malformed host");
            port = std::string(after.substr(1));
            if (port.empty()) throw Error(ErrorCode::MalformedInput, "bad url: empty port");
        }
    } else {
        if (hostport.find_first_of("[]") != std::string_view::npos) {
            throw Error(ErrorCode::MalformedInput, "bad url: invalid brackets in host");
        }
        auto colon = hostport.find(':');
        u.host = std::string(hostport.substr(0, colon));
        if (colon != std::string_view::npos) {
            port = std::string(hostport.substr(colon + 1));
            if (port.empty()) throw Error(ErrorCode::MalformedInput, "bad url: empty port");
        }
    }
    if (!port.empty()) {
        bool digits = port.size() <= 5 &&
                      std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); });
        if (!digits) throw Error(ErrorCode::MalformedInput, "bad url: invalid port");
        int pv = std::stoi(port);
        if (pv < 1 || pv > 65535) throw Error(ErrorCode::MalformedInput, "bad url: port out of range");
        u.port = port;
    } else {
        u.port = u.tls() ? "443" : "80";
    }
    if (u.host.empty() || u.host == "[]") throw Error(ErrorCode::MalformedInput, "bad url: missing host");
    return u;
}

PKey::PKey(EVP_PKEY* raw) : p_(raw, EVP_PKEY_free) {}

PKey ec_generate() {
    ErrClearGuard guard;
    CtxP ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr));
    EVP_PKEY* k = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), NID_X9_62_prime256v1) <= 0 ||
        EVP_PKEY_keygen(ctx.get(), &k) <= 0) {
        throw Error(ErrorCode::CryptoFailure, "EC P-256 key generation failed");
    }
    return PKey(k);
}

std::string ec_private_pem(const PKey& k) {
    ErrClearGuard guard;
    require_p256(k.get());
    BioP b(BIO_new(BIO_s_mem()));
    if (!b || PEM_write_bio_PrivateKey(b.get(), k.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        throw Error(ErrorCode::CryptoFailure, "PEM write failed");
    }
    char* d = nullptr;
    long n = BIO_get_mem_data(b.get(), &d);
    return std::string(d, static_cast<size_t>(n));
}

PKey ec_private_from_pem(std::string_view pem) {
    ErrClearGuard guard;
    BioP b(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    EVP_PKEY* k = b ? PEM_read_bio_PrivateKey(b.get(), nullptr, refuse_pem_password, nullptr) : nullptr;
    if (!k) throw Error(ErrorCode::CryptoFailure, "cannot parse private key PEM");
    PKey out(k);
    require_p256(out.get());
    return out;
}

PKey public_from_pem(std::string_view pem) {
    ErrClearGuard guard;
    BioP b(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    EVP_PKEY* k = b ? PEM_read_bio_PUBKEY(b.get(), nullptr, refuse_pem_password, nullptr) : nullptr;
    if (!k) throw Error(ErrorCode::CryptoFailure, "cannot parse public key PEM");
    PKey out(k);
    require_p256(out.get());
    return out;
}

PKey ec_public_from_xy(std::string_view x, std::string_view y) {
    ErrClearGuard guard;
    if (x.size() != 32 || y.size() != 32) {
        throw Error(ErrorCode::CryptoFailure, "P-256 coordinates must be exactly 32 bytes each");
    }
    std::string pt;
    pt.reserve(65);
    pt.push_back('\x04');
    pt.append(x);
    pt.append(y);
    BldP bld(OSSL_PARAM_BLD_new());
    if (!bld ||
        !OSSL_PARAM_BLD_push_utf8_string(bld.get(), OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) ||
        !OSSL_PARAM_BLD_push_octet_string(bld.get(), OSSL_PKEY_PARAM_PUB_KEY, pt.data(), pt.size())) {
        throw Error(ErrorCode::CryptoFailure, "failed to build P-256 public key params");
    }
    ParamsP params(OSSL_PARAM_BLD_to_param(bld.get()));
    CtxP ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    EVP_PKEY* k = nullptr;
    if (!params || !ctx || EVP_PKEY_fromdata_init(ctx.get()) <= 0 ||
        EVP_PKEY_fromdata(ctx.get(), &k, EVP_PKEY_PUBLIC_KEY, params.get()) <= 0) {
        throw Error(ErrorCode::CryptoFailure, "point is not a valid P-256 public key");
    }
    PKey out(k);
    CtxP check(EVP_PKEY_CTX_new_from_pkey(nullptr, out.get(), nullptr));
    if (!check || EVP_PKEY_public_check(check.get()) != 1) {
        throw Error(ErrorCode::CryptoFailure, "P-256 public key validation failed");
    }
    return out;
}

void ec_xy(const PKey& k, std::string& x, std::string& y) {
    ErrClearGuard guard;
    require_p256(k.get());
    unsigned char buf[80];
    size_t len = 0;
    if (EVP_PKEY_get_octet_string_param(k.get(), OSSL_PKEY_PARAM_PUB_KEY, buf, sizeof(buf), &len) != 1 ||
        len != 65 || buf[0] != 0x04) {
        throw Error(ErrorCode::CryptoFailure, "not an uncompressed P-256 key");
    }
    x.assign(reinterpret_cast<char*>(buf + 1), 32);
    y.assign(reinterpret_cast<char*>(buf + 33), 32);
}

std::string der_to_raw(std::string_view der) {
    ErrClearGuard guard;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(der.data());
    SigP sig(d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der.size())));
    if (!sig || p != reinterpret_cast<const unsigned char*>(der.data()) + der.size()) {
        throw Error(ErrorCode::CryptoFailure, "malformed DER signature");
    }
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig.get(), &r, &s);
    if (!r || !s || BN_is_zero(r) || BN_is_zero(s) || BN_is_negative(r) || BN_is_negative(s)) {
        throw Error(ErrorCode::CryptoFailure, "malformed DER signature");
    }
    return pad32(bn_bytes(r)) + pad32(bn_bytes(s));
}

std::string es256_sign(const PKey& priv, std::string_view msg) {
    ErrClearGuard guard;
    require_p256(priv.get());
    MdCtxP c(EVP_MD_CTX_new());
    size_t len = 0;
    if (!c || EVP_DigestSignInit(c.get(), nullptr, EVP_sha256(), nullptr, priv.get()) != 1 ||
        EVP_DigestSign(c.get(), nullptr, &len, reinterpret_cast<const unsigned char*>(msg.data()), msg.size()) != 1) {
        throw Error(ErrorCode::CryptoFailure, "ES256 sign failed");
    }
    std::string der(len, '\0');
    if (EVP_DigestSign(c.get(), reinterpret_cast<unsigned char*>(der.data()), &len,
                       reinterpret_cast<const unsigned char*>(msg.data()), msg.size()) != 1) {
        throw Error(ErrorCode::CryptoFailure, "ES256 sign failed");
    }
    der.resize(len);
    return der_to_raw(der);
}

bool es256_verify(const PKey& pub, std::string_view msg, std::string_view sig64) noexcept {
    ErrClearGuard guard;
    if (!pub || sig64.size() != 64 || !is_p256_key(pub.get())) return false;
    try {
        BnP r(BN_bin2bn(reinterpret_cast<const unsigned char*>(sig64.data()), 32, nullptr));
        BnP s(BN_bin2bn(reinterpret_cast<const unsigned char*>(sig64.data()) + 32, 32, nullptr));
        if (!r || !s || BN_is_zero(r.get()) || BN_is_zero(s.get())) return false;
        SigP sig(ECDSA_SIG_new());
        if (!sig || ECDSA_SIG_set0(sig.get(), r.get(), s.get()) != 1) return false;
        r.release();
        s.release();
        unsigned char* der = nullptr;
        int dl = i2d_ECDSA_SIG(sig.get(), &der);
        if (dl <= 0) return false;
        MdCtxP c(EVP_MD_CTX_new());
        bool ok = c &&
                  EVP_DigestVerifyInit(c.get(), nullptr, EVP_sha256(), nullptr, pub.get()) == 1 &&
                  EVP_DigestVerify(c.get(), der, static_cast<size_t>(dl),
                                   reinterpret_cast<const unsigned char*>(msg.data()), msg.size()) == 1;
        OPENSSL_free(der);
        return ok;
    } catch (...) {
        return false;
    }
}

nlohmann::json Jwk::to_json() const {
    nlohmann::json j = nlohmann::json::object();
    auto put = [&](const char* k, const std::string& v) {
        if (!v.empty()) j[k] = v;
    };
    put("kty", kty);
    put("kid", kid);
    put("alg", alg);
    put("use", use);
    put("crv", crv);
    put("x", x);
    put("y", y);
    return j;
}

Jwk Jwk::from_json(const nlohmann::json& j) {
    if (!j.is_object()) throw Error(ErrorCode::MalformedInput, "jwk: expected JSON object");
    Jwk k;
    auto get = [&](const char* name) {
        auto it = j.find(name);
        if (it == j.end()) return std::string();
        if (!it->is_string()) throw Error(ErrorCode::MalformedInput, "jwk: field must be a string");
        return it->get<std::string>();
    };
    k.kty = get("kty");
    k.kid = get("kid");
    k.alg = get("alg");
    k.use = get("use");
    k.crv = get("crv");
    k.x = get("x");
    k.y = get("y");
    return k;
}

PKey Jwk::ec() const {
    if (!is_p256()) throw Error(ErrorCode::CryptoFailure, "jwk: not an EC P-256 key");
    if (!alg.empty() && alg != "ES256") {
        throw Error(ErrorCode::CryptoFailure, "jwk: conflicting alg (expected ES256)");
    }
    if (!use.empty() && use != "sig") {
        throw Error(ErrorCode::CryptoFailure, "jwk: conflicting use (expected sig)");
    }
    return ec_public_from_xy(b64url_decode(x), b64url_decode(y));
}

std::string thumbprint(const PKey& ec_pub) {
    std::string x, y;
    ec_xy(ec_pub, x, y);
    std::string canonical = std::string(R"({"crv":"P-256","kty":"EC","x":")") +
                            b64url_encode(x) + R"(","y":")" + b64url_encode(y) + R"("})";
    return b64url_encode(sha256(canonical));
}

std::string jwk_thumbprint(const Jwk& jwk) {
    return thumbprint(jwk.ec());
}

Jwk jwk_from_ec(const PKey& pub) {
    std::string x, y;
    ec_xy(pub, x, y);
    Jwk j;
    j.kty = "EC";
    j.crv = "P-256";
    j.alg = "ES256";
    j.use = "sig";
    j.x = b64url_encode(x);
    j.y = b64url_encode(y);
    j.kid = thumbprint(pub);
    return j;
}

}  // namespace datazoo::link::core
