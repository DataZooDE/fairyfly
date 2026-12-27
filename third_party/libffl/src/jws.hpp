// Compact JWS helpers, strict duplicate-key-rejecting JSON parsing, and RFC 8785 JCS canonicalization.
#pragma once
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace ffy::jws {

struct Token {
    nlohmann::json header;
    std::string payload;  // decoded bytes
    std::string input;    // "b64(header).b64(payload)" - the signed bytes
    std::string sig;      // decoded
    std::string str(const char* header_key) const;
};

// Strict JSON parser that rejects duplicate object keys at every nesting level and enforces max_depth.
// Throws ffy::Error on malformed JSON, duplicate keys, or excessive depth.
nlohmann::json parse_strict(std::string_view text, size_t max_depth = 64);
std::optional<nlohmann::json> parse_strict_nothrow(std::string_view text, size_t max_depth = 64);

// RFC 8785 JSON Canonicalization Scheme (JCS): UTF-16 key ordering, minimal escaping, normalized numbers.
std::string jcs_canonical(const nlohmann::json& value);
// Base64url-encoded SHA-256 of the JCS-canonicalized JSON value.
std::string args_sha256(const nlohmann::json& args);

Token parse(const std::string& compact);  // throws ffy::Error; does NOT verify
// sign receives the signing input and returns a raw (r||s) signature.
std::string encode(const nlohmann::json& header, const nlohmann::json& claims, const std::function<std::string(const std::string&)>& sign);

}  // namespace ffy::jws
