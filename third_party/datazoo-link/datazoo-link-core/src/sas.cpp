#include "datazoo/link/core/sas.hpp"

#include <cstdio>
#include <set>

#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::core {

namespace {

void validate_sas_field(std::string_view v, const char* name, bool allow_empty = false) {
    if (!allow_empty && v.empty()) {
        throw Error(ErrorCode::InvalidArgument, std::string("sas: empty required field ") + name);
    }
    if (v.find('|') != std::string_view::npos) {
        throw Error(ErrorCode::InvalidArgument, std::string("sas: delimiter '|' forbidden in ") + name);
    }
}

bool is_loopback_host_local(std::string_view host) noexcept {
    std::string h = lower(std::string(host));
    return h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]";
}

std::string normalize_pair_origin(std::string_view raw, bool allow_insecure_transport) {
    Url u = parse_url(raw);
    if (u.scheme != "https") {
        if (!(allow_insecure_transport && u.scheme == "http" && is_loopback_host_local(u.host))) {
            throw Error(ErrorCode::InvalidArgument,
                        "pairing string: gateway origin must use https://");
        }
    }
    if (!u.target.empty() && u.target != "/") {
        throw Error(ErrorCode::InvalidArgument,
                    "pairing string: gateway origin must not include path or query");
    }
    std::string out = u.scheme + "://" + lower(u.host);
    bool default_port = (u.scheme == "https" && u.port == "443") ||
                        (u.scheme == "http" && u.port == "80");
    if (!u.port.empty() && !default_port) {
        out += ":" + u.port;
    }
    return out;
}

std::string truncate_sas6(std::string_view digest) {
    uint32_t val = (static_cast<uint32_t>(static_cast<uint8_t>(digest[0])) << 24) |
                   (static_cast<uint32_t>(static_cast<uint8_t>(digest[1])) << 16) |
                   (static_cast<uint32_t>(static_cast<uint8_t>(digest[2])) << 8) |
                   static_cast<uint32_t>(static_cast<uint8_t>(digest[3]));
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%06u", val % 1000000U);
    return std::string(buf, 6);
}

bool is_valid_root_thumbprint(std::string_view tp) noexcept {
    if (tp.size() != 43) return false;
    try {
        return b64url_decode(tp).size() == 32;
    } catch (const Error&) {
        return false;
    }
}

}  // namespace

std::string format_pairing_string(std::string_view gateway_origin,
                                  std::string_view code,
                                  std::string_view pair_secret_raw,
                                  std::string_view trust_root_thumbprint) {
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(code, "code");
    if (pair_secret_raw.size() < kMinPairingSecretBytes) {
        throw Error(ErrorCode::InvalidArgument,
                    "pairing string: secret must be at least 128 bits (16 bytes)");
    }
    if (!is_valid_root_thumbprint(trust_root_thumbprint)) {
        throw Error(ErrorCode::InvalidArgument,
                    "pairing string: trust_root_thumbprint must be a valid base64url SHA-256 thumbprint");
    }
    return "epl-pair://v2?origin=" + url_encode(gateway_origin) +
           "&code=" + url_encode(code) +
           "&secret=" + b64url_encode(pair_secret_raw) +
           "&root=" + std::string(trust_root_thumbprint);
}

PairingString parse_pairing_string(std::string_view uri, bool allow_insecure_transport) {
    constexpr std::string_view kPrefix = "epl-pair://v2?";
    if (uri.size() <= kPrefix.size() || uri.substr(0, kPrefix.size()) != kPrefix) {
        throw Error(ErrorCode::InvalidArgument,
                    "Invalid pairing link: expected epl-pair://v2 format");
    }
    if (uri.find('#') != std::string_view::npos) {
        throw Error(ErrorCode::InvalidArgument,
                    "Invalid pairing link: URL fragments are forbidden");
    }
    std::string_view query = uri.substr(kPrefix.size());
    // Reject duplicate query parameter keys (never silently accept first match).
    {
        std::set<std::string> seen_keys;
        size_t pos = 0;
        while (pos <= query.size()) {
            size_t amp = query.find('&', pos);
            std::string_view part = (amp == std::string_view::npos)
                                        ? query.substr(pos)
                                        : query.substr(pos, amp - pos);
            if (!part.empty()) {
                size_t eq = part.find('=');
                std::string k = url_decode(eq == std::string_view::npos ? part : part.substr(0, eq));
                if (!seen_keys.insert(k).second) {
                    throw Error(ErrorCode::InvalidArgument,
                                "Invalid pairing link: duplicate parameter " + k);
                }
            }
            if (amp == std::string_view::npos) break;
            pos = amp + 1;
        }
    }
    std::string raw_origin = query_get(query, "origin");
    std::string code = query_get(query, "code");
    std::string secret_b64 = query_get(query, "secret");
    std::string root_tp = query_get(query, "root");
    if (raw_origin.empty() || code.empty() || secret_b64.empty() || root_tp.empty()) {
        throw Error(ErrorCode::InvalidArgument,
                    "Invalid pairing link: missing required origin, code, secret, or root field");
    }
    std::string secret_raw;
    try {
        secret_raw = b64url_decode(secret_b64);
    } catch (const Error&) {
        throw Error(ErrorCode::InvalidArgument, "Invalid pairing link: malformed secret encoding");
    }
    if (secret_raw.size() < kMinPairingSecretBytes) {
        cleanse(secret_raw);
        throw Error(ErrorCode::InvalidArgument,
                    "Invalid pairing link: secret must be at least 128 bits");
    }
    if (!is_valid_root_thumbprint(root_tp)) {
        cleanse(secret_raw);
        throw Error(ErrorCode::InvalidArgument,
                    "Invalid pairing link: invalid trust root thumbprint");
    }
    PairingString out;
    try {
        out.gateway_origin = normalize_pair_origin(raw_origin, allow_insecure_transport);
    } catch (...) {
        cleanse(secret_raw);
        throw;
    }
    out.code = std::move(code);
    out.pair_secret_raw = std::move(secret_raw);
    out.trust_root_thumbprint = std::move(root_tp);
    return out;
}

std::string compute_pairing_sas(std::string_view gateway_origin,
                                std::string_view tenant_id,
                                std::string_view code,
                                const Jwk& outpost_pubkey,
                                std::string_view nonce_g,
                                std::string_view nonce_c) {
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(tenant_id, "tenant_id");
    validate_sas_field(code, "code");
    validate_sas_field(nonce_g, "nonce_g");
    validate_sas_field(nonce_c, "nonce_c");

    std::string tp = jwk_thumbprint(outpost_pubkey);
    std::string input;
    input.reserve(gateway_origin.size() + tenant_id.size() + code.size() + tp.size() +
                  nonce_g.size() + nonce_c.size() + 32);
    input.append("epl-pair-v1||");
    input.append(gateway_origin);
    input.append("||");
    input.append(tenant_id);
    input.append("||");
    input.append(code);
    input.append("||");
    input.append(tp);
    input.append("||");
    input.append(nonce_g);
    input.append("||");
    input.append(nonce_c);

    return truncate_sas6(sha256(input));
}

std::string compute_pairing_sas_v2(std::string_view gateway_origin,
                                   std::string_view tenant_id,
                                   std::string_view code,
                                   const Jwk& outpost_pubkey,
                                   std::string_view trust_root_thumbprint,
                                   std::string_view nonce_g,
                                   std::string_view nonce_c) {
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(tenant_id, "tenant_id");
    validate_sas_field(code, "code");
    validate_sas_field(trust_root_thumbprint, "trust_root_thumbprint");
    validate_sas_field(nonce_g, "nonce_g");
    validate_sas_field(nonce_c, "nonce_c");

    std::string tp = jwk_thumbprint(outpost_pubkey);
    std::string input;
    input.reserve(gateway_origin.size() + tenant_id.size() + code.size() + tp.size() +
                  trust_root_thumbprint.size() + nonce_g.size() + nonce_c.size() + 40);
    input.append("epl-pair-v2||");
    input.append(gateway_origin);
    input.append("||");
    input.append(tenant_id);
    input.append("||");
    input.append(code);
    input.append("||");
    input.append(tp);
    input.append("||");
    input.append(trust_root_thumbprint);
    input.append("||");
    input.append(nonce_g);
    input.append("||");
    input.append(nonce_c);

    return truncate_sas6(sha256(input));
}

bool verify_pairing_sas(std::string_view expected_sas, std::string_view provided_sas) noexcept {
    if (expected_sas.size() != 6 || provided_sas.size() != 6) return false;
    return ct_equals(expected_sas, provided_sas);
}

std::string compute_pairing_transcript_mac(std::string_view pair_secret_raw,
                                         std::string_view gateway_origin,
                                         std::string_view tenant_id,
                                         std::string_view pairing_id,
                                         std::string_view trust_root_thumbprint,
                                         std::string_view outpost_pubkey_thumbprint,
                                         std::string_view nonce_g,
                                         std::string_view nonce_c,
                                         std::string_view role_label) {
    if (pair_secret_raw.size() < kMinPairingSecretBytes) {
        throw Error(ErrorCode::InvalidArgument,
                    "pairing mac: secret must be at least 128 bits");
    }
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(tenant_id, "tenant_id");
    validate_sas_field(pairing_id, "pairing_id");
    validate_sas_field(trust_root_thumbprint, "trust_root_thumbprint");
    validate_sas_field(outpost_pubkey_thumbprint, "outpost_pubkey_thumbprint");
    validate_sas_field(nonce_g, "nonce_g");
    validate_sas_field(nonce_c, "nonce_c");
    validate_sas_field(role_label, "role_label");

    std::string transcript;
    transcript.reserve(gateway_origin.size() + tenant_id.size() + pairing_id.size() +
                       trust_root_thumbprint.size() + outpost_pubkey_thumbprint.size() +
                       nonce_g.size() + nonce_c.size() + role_label.size() + 64);
    transcript.append("epl-pair-mac-v2||");
    transcript.append(role_label);
    transcript.append("||");
    transcript.append(gateway_origin);
    transcript.append("||");
    transcript.append(tenant_id);
    transcript.append("||");
    transcript.append(pairing_id);
    transcript.append("||");
    transcript.append(trust_root_thumbprint);
    transcript.append("||");
    transcript.append(outpost_pubkey_thumbprint);
    transcript.append("||");
    transcript.append(nonce_g);
    transcript.append("||");
    transcript.append(nonce_c);
    return b64url_encode(hmac_sha256(pair_secret_raw, transcript));
}

bool verify_pairing_transcript_mac(std::string_view expected_b64url,
                                   std::string_view provided_b64url) noexcept {
    if (expected_b64url.empty() || expected_b64url.size() != provided_b64url.size()) {
        return false;
    }
    return ct_equals(expected_b64url, provided_b64url);
}

std::string compute_collect_response_mac(std::string_view pair_secret_raw,
                                         std::string_view gateway_origin,
                                         std::string_view tenant_id,
                                         std::string_view pairing_id,
                                         std::string_view trust_root_thumbprint,
                                         std::string_view outpost_pubkey_thumbprint,
                                         std::string_view nonce_g,
                                         std::string_view nonce_c,
                                         std::string_view trust_bundle_jwt_sha256,
                                         std::string_view enrollment_jwt_sha256) {
    if (pair_secret_raw.size() < kMinPairingSecretBytes) {
        throw Error(ErrorCode::InvalidArgument,
                    "pairing collect mac: secret must be at least 128 bits");
    }
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(tenant_id, "tenant_id");
    validate_sas_field(pairing_id, "pairing_id");
    validate_sas_field(trust_root_thumbprint, "trust_root_thumbprint");
    validate_sas_field(outpost_pubkey_thumbprint, "outpost_pubkey_thumbprint");
    validate_sas_field(nonce_g, "nonce_g");
    validate_sas_field(nonce_c, "nonce_c");
    validate_sas_field(trust_bundle_jwt_sha256, "trust_bundle_jwt_sha256");
    validate_sas_field(enrollment_jwt_sha256, "enrollment_jwt_sha256");

    std::string transcript;
    transcript.append("epl-pair-collect-mac-v2||gateway-collect-v2||");
    transcript.append(gateway_origin);
    transcript.append("||");
    transcript.append(tenant_id);
    transcript.append("||");
    transcript.append(pairing_id);
    transcript.append("||");
    transcript.append(trust_root_thumbprint);
    transcript.append("||");
    transcript.append(outpost_pubkey_thumbprint);
    transcript.append("||");
    transcript.append(nonce_g);
    transcript.append("||");
    transcript.append(nonce_c);
    transcript.append("||");
    transcript.append(trust_bundle_jwt_sha256);
    transcript.append("||");
    transcript.append(enrollment_jwt_sha256);
    return b64url_encode(hmac_sha256(pair_secret_raw, transcript));
}

std::string build_collect_proof_message(std::string_view gateway_origin,
                                        std::string_view tenant_id,
                                        std::string_view pairing_id,
                                        std::string_view outpost_pubkey_thumbprint,
                                        std::string_view nonce_g,
                                        std::string_view nonce_c) {
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(tenant_id, "tenant_id");
    validate_sas_field(pairing_id, "pairing_id");
    validate_sas_field(outpost_pubkey_thumbprint, "outpost_pubkey_thumbprint");
    validate_sas_field(nonce_g, "nonce_g");
    validate_sas_field(nonce_c, "nonce_c");

    std::string msg;
    msg.append("epl-collect-v1||");
    msg.append(gateway_origin);
    msg.append("||");
    msg.append(tenant_id);
    msg.append("||");
    msg.append(pairing_id);
    msg.append("||");
    msg.append(outpost_pubkey_thumbprint);
    msg.append("||");
    msg.append(nonce_g);
    msg.append("||");
    msg.append(nonce_c);
    return msg;
}

std::string build_link_proof_message(std::string_view gateway_origin,
                                     std::string_view tenant_id,
                                     std::string_view outpost_id,
                                     uint64_t enrollment_gen,
                                     std::string_view nonce_g,
                                     std::string_view nonce_c) {
    validate_sas_field(gateway_origin, "gateway_origin");
    validate_sas_field(tenant_id, "tenant_id");
    validate_sas_field(outpost_id, "outpost_id");
    validate_sas_field(nonce_g, "nonce_g");
    validate_sas_field(nonce_c, "nonce_c");

    std::string msg;
    msg.append("epl-link-proof-v1||");
    msg.append(gateway_origin);
    msg.append("||");
    msg.append(tenant_id);
    msg.append("||");
    msg.append(outpost_id);
    msg.append("||");
    msg.append(std::to_string(enrollment_gen));
    msg.append("||");
    msg.append(nonce_g);
    msg.append("||");
    msg.append(nonce_c);
    return msg;
}

}  // namespace datazoo::link::core
