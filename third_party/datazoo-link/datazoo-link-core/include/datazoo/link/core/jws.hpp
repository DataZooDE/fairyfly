#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "datazoo/link/core/crypto.hpp"

namespace datazoo::link::core::jws {

struct Token {
    nlohmann::json header;
    std::string payload;  // decoded payload bytes
    std::string input;    // "<b64url(header)>.<b64url(payload)>"
    std::string sig;      // decoded signature bytes

    std::string str(const char* header_key) const;
};

struct VerifiedToken {
    Token token;
    nlohmann::json claims;  // parsed JSON object payload
};

// Parses a compact JWS without verifying signature. Throws Error(JwsMalformed).
Token parse(std::string_view compact);

// Encodes a compact JWS using caller-supplied signing callback over signing input.
std::string encode(const nlohmann::json& header,
                   const nlohmann::json& claims,
                   const std::function<std::string(std::string_view)>& sign);

// Convenience helper for ES256 tokens with explicit typ and kid.
std::string encode_es256(std::string_view typ,
                         std::string_view kid,
                         const nlohmann::json& claims,
                         const std::function<std::string(std::string_view)>& sign);

// Strictly verifies an ES256 JWS:
// - Enforces alg == "ES256" (rejects none/HS256/RS256/etc.)
// - Enforces typ == expected_typ (exact match)
// - Resolves kid through caller's pinned key_lookup (never trusts unpinned keys)
// - Verifies 64-byte raw r||s ES256 signature
// - Parses payload as JSON object
VerifiedToken verify_es256(
    std::string_view compact,
    std::string_view expected_typ,
    const std::function<std::optional<PKey>(std::string_view kid)>& key_lookup);

}  // namespace datazoo::link::core::jws
