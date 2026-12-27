#include "datazoo/link/core/jws.hpp"

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::core::jws {

namespace {

constexpr size_t kMaxJwsCompactBytes = 128u << 10;  // 128 KiB hard cap on compact JWS

}  // namespace

std::string Token::str(const char* header_key) const {
    auto it = header.find(header_key);
    return (it != header.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

Token parse(std::string_view compact) {
    if (compact.empty() || compact.size() > kMaxJwsCompactBytes) {
        throw Error(ErrorCode::JwsMalformed, "JWS: compact token empty or exceeds size limit");
    }
    auto d1 = compact.find('.');
    auto d2 = (d1 == std::string_view::npos) ? d1 : compact.find('.', d1 + 1);
    if (d2 == std::string_view::npos || compact.find('.', d2 + 1) != std::string_view::npos) {
        throw Error(ErrorCode::JwsMalformed, "JWS: expected 3 dot-separated segments");
    }
    Token t;
    std::string header_raw;
    try {
        header_raw = b64url_decode(compact.substr(0, d1));
        t.payload = b64url_decode(compact.substr(d1 + 1, d2 - d1 - 1));
        t.sig = b64url_decode(compact.substr(d2 + 1));
    } catch (const Error&) {
        throw Error(ErrorCode::JwsMalformed, "JWS: malformed base64url segment");
    }
    auto hdr = parse_strict_json(header_raw, kMaxJsonNestingDepth);
    if (!hdr.has_value() || !hdr->is_object()) {
        throw Error(ErrorCode::JwsMalformed, "JWS: header must be a valid duplicate-free JSON object");
    }
    t.header = std::move(*hdr);
    // Validate protected header security invariants inside parse() so EVERY caller
    // (including OIDC RS256 ID token verification in oidc_sso.cpp) fails closed!
    constexpr std::string_view kAllowedHeaders[] = {"alg", "typ", "kid", "b64", "cty", "x5t", "x5t#S256"};
    for (auto it = t.header.begin(); it != t.header.end(); ++it) {
        const std::string& hk = it.key();
        bool allowed = false;
        for (std::string_view ok : kAllowedHeaders) {
            if (hk == ok) {
                allowed = true;
                break;
            }
        }
        if (!allowed && is_security_relevant_unknown_field(hk)) {
            throw Error(ErrorCode::JwsMalformed, "JWS: unsupported security-relevant header " + hk);
        }
    }
    if (auto it = t.header.find("b64"); it != t.header.end()) {
        if (!it->is_boolean() || !it->get<bool>()) {
            throw Error(ErrorCode::JwsMalformed, "JWS: b64=false unencoded payloads are forbidden");
        }
    }
    t.input = std::string(compact.substr(0, d2));
    return t;
}

std::string encode(const nlohmann::json& header,
                   const nlohmann::json& claims,
                   const std::function<std::string(std::string_view)>& sign) {
    std::string input = b64url_encode(header.dump()) + "." + b64url_encode(claims.dump());
    std::string sig = sign(input);
    return input + "." + b64url_encode(sig);
}

std::string encode_es256(std::string_view typ,
                         std::string_view kid,
                         const nlohmann::json& claims,
                         const std::function<std::string(std::string_view)>& sign) {
    nlohmann::json hdr = {
        {"alg", "ES256"},
        {"typ", std::string(typ)},
        {"kid", std::string(kid)},
    };
    return encode(hdr, claims, sign);
}

VerifiedToken verify_es256(
    std::string_view compact,
    std::string_view expected_typ,
    const std::function<std::optional<PKey>(std::string_view kid)>& key_lookup) {
    Token t = parse(compact);
    if (t.str("alg") != "ES256") {
        throw Error(ErrorCode::JwsBadAlg, "JWS: only alg=ES256 is accepted");
    }
    if (t.str("typ") != expected_typ) {
        throw Error(ErrorCode::JwsBadTyp, "JWS: unexpected typ header");
    }
    std::string kid = t.str("kid");
    if (kid.empty()) {
        throw Error(ErrorCode::JwsUnknownKid, "JWS: missing kid header");
    }
    if (t.sig.size() != 64) {
        throw Error(ErrorCode::JwsBadSignature, "JWS: ES256 signature must be exactly 64 bytes");
    }
    std::optional<PKey> key = key_lookup(kid);
    if (!key || !*key) {
        throw Error(ErrorCode::JwsUnknownKid, "JWS: unknown or revoked signing kid");
    }
    if (!es256_verify(*key, t.input, t.sig)) {
        throw Error(ErrorCode::JwsBadSignature, "JWS: invalid ES256 signature");
    }
    auto claims = parse_strict_json(t.payload, kMaxJsonNestingDepth);
    if (!claims.has_value() || !claims->is_object()) {
        throw Error(ErrorCode::JwsMalformed, "JWS: payload must be a valid duplicate-free JSON object");
    }
    return VerifiedToken{std::move(t), std::move(*claims)};
}

}  // namespace datazoo::link::core::jws
