#pragma once

#include <cstddef>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace datazoo::link::core {

inline constexpr size_t kMaxJsonNestingDepth = 64;

// Iterative pre-parse JSON nesting depth check on raw wire text (prevents stack overflow in parse()).
// Tracks strings/escapes so '{'/'[' inside string literals are ignored.
bool json_within_depth(std::string_view raw, size_t max_depth = kMaxJsonNestingDepth) noexcept;

// Iterative nesting depth check on an already-parsed nlohmann::json value.
bool json_value_within_depth(const nlohmann::json& value, size_t max_depth = kMaxJsonNestingDepth);

// Strict single-pass SAX JSON parser for security boundaries:
// - Rejects raw NUL bytes (while preserving valid escaped \u0000 inside strings)
// - Enforces max_depth iteratively (prevents stack overflow on deeply nested input)
// - Rejects duplicate object keys at ANY nesting level
// - Returns std::nullopt on syntax error, excessive depth, raw NUL, or duplicate key
std::optional<nlohmann::json> parse_strict_json(std::string_view raw,
                                                size_t max_depth = kMaxJsonNestingDepth);

// Safely reads an integer JSON field into int64_t (rejecting floats, strings, and overflow).
bool read_checked_i64(const nlohmann::json& obj, const char* key, int64_t& out) noexcept;

// Returns true if an unrecognized JSON field name is security-relevant (ASCII case-insensitive)
// and must fail closed rather than being ignored as an optional N/N-1 forward-compat extension.
bool is_security_relevant_unknown_field(std::string_view key) noexcept;

// RFC 8785 JSON Canonicalization Scheme (JCS).
// - Object keys sorted by UTF-16 code unit order
// - Minimal string escaping per RFC 8785 §3.2.2.2
// - Strict RFC 3629 UTF-8 validation on keys and string values
// - ECMAScript shortest round-trip IEEE-754 binary64 number formatting (-0 normalized to 0;
//   exact binary64 integers such as +-2^53 allowed, inexact integers rejected)
// - Throws Error(InvalidArgument) on NaN/Infinity, invalid UTF-8, or depth > 64
std::string canonicalize_json(const nlohmann::json& value);

// Lower-case hex SHA-256 digest of canonicalize_json(value).
std::string jcs_sha256_hex(const nlohmann::json& value);

}  // namespace datazoo::link::core
