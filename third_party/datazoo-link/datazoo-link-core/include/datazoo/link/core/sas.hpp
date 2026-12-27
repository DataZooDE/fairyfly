#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "datazoo/link/core/crypto.hpp"

namespace datazoo::link::core {

// Minimum raw byte length for single-use out-of-band pairing secret (128 bits).
inline constexpr size_t kMinPairingSecretBytes = 16;

// Parsed out-of-band pairing link/QR payload:
//   epl-pair://v2?origin=<https-url>&code=<EPL-XXXX-XXXX>&secret=<b64url-128bit>&root=<root-jwk-tp>
struct PairingString {
    std::string gateway_origin;
    std::string code;
    std::string pair_secret_raw;        // >= 16 raw bytes (128-bit single-use secret)
    std::string trust_root_thumbprint;  // RFC 7638 thumbprint of offline trust root
};

// Formats an out-of-band v2 pairing string suitable for QR code or copy-paste.
std::string format_pairing_string(std::string_view gateway_origin,
                                  std::string_view code,
                                  std::string_view pair_secret_raw,
                                  std::string_view trust_root_thumbprint);

// Strictly parses an epl-pair://v2 pairing string.
// Enforces https:// origin (http:// only on loopback when allow_insecure_transport=true),
// >= 128-bit secret, and non-empty base64url root thumbprint.
PairingString parse_pairing_string(std::string_view uri,
                                   bool allow_insecure_transport = false);

// Computes the deterministic, pubkey-bound 6-digit Short Authentication String (SAS).
// Legacy v1 helper (omits trust_root_thumbprint; retained for low-level tests only).
std::string compute_pairing_sas(std::string_view gateway_origin,
                                std::string_view tenant_id,
                                std::string_view code,
                                const Jwk& outpost_pubkey,
                                std::string_view nonce_g,
                                std::string_view nonce_c);

// Computes the v2 6-digit SAS binding the gateway's offline trust root thumbprint
// alongside origin, tenant, code, outpost pubkey thumbprint, and both nonces.
// Bare typed codes alone are rejected during pairing; a pinned root anchor or
// out-of-band pairing link/QR is always required.
std::string compute_pairing_sas_v2(std::string_view gateway_origin,
                                   std::string_view tenant_id,
                                   std::string_view code,
                                   const Jwk& outpost_pubkey,
                                   std::string_view trust_root_thumbprint,
                                   std::string_view nonce_g,
                                   std::string_view nonce_c);

// Constant-time comparison of 6-digit pairing SAS strings.
bool verify_pairing_sas(std::string_view expected_sas, std::string_view provided_sas) noexcept;

// Computes base64url(HMAC-SHA256(pair_secret_raw, domain || full transcript)).
// role_label MUST be distinct per direction (e.g. "gateway-v2" vs "outpost-v2").
std::string compute_pairing_transcript_mac(std::string_view pair_secret_raw,
                                         std::string_view gateway_origin,
                                         std::string_view tenant_id,
                                         std::string_view pairing_id,
                                         std::string_view trust_root_thumbprint,
                                         std::string_view outpost_pubkey_thumbprint,
                                         std::string_view nonce_g,
                                         std::string_view nonce_c,
                                         std::string_view role_label);

// Constant-time comparison of base64url-encoded HMAC transcript tags.
bool verify_pairing_transcript_mac(std::string_view expected_b64url,
                                   std::string_view provided_b64url) noexcept;

// Computes base64url(HMAC-SHA256(pair_secret_raw, "gateway-collect-v2" || transcript ||
// sha256(trust_bundle_jwt) || sha256(enrollment_jwt))) proving the live gateway endorsed
// the exact trust bundle and enrollment JWT returned on /pair/collect (prevents replay of
// old unexpired root-signed bundles carrying a revoked online key).
std::string compute_collect_response_mac(std::string_view pair_secret_raw,
                                         std::string_view gateway_origin,
                                         std::string_view tenant_id,
                                         std::string_view pairing_id,
                                         std::string_view trust_root_thumbprint,
                                         std::string_view outpost_pubkey_thumbprint,
                                         std::string_view nonce_g,
                                         std::string_view nonce_c,
                                         std::string_view trust_bundle_jwt_sha256,
                                         std::string_view enrollment_jwt_sha256);

// Canonical signed proof message for POST /pair/collect.
std::string build_collect_proof_message(std::string_view gateway_origin,
                                        std::string_view tenant_id,
                                        std::string_view pairing_id,
                                        std::string_view outpost_pubkey_thumbprint,
                                        std::string_view nonce_g,
                                        std::string_view nonce_c);

// Canonical signed proof message for WSS datazoo-link/1 link handshake (proof frame).
std::string build_link_proof_message(std::string_view gateway_origin,
                                     std::string_view tenant_id,
                                     std::string_view outpost_id,
                                     uint64_t enrollment_gen,
                                     std::string_view nonce_g,
                                     std::string_view nonce_c);

}  // namespace datazoo::link::core
